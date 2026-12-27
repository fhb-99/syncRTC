#include <QTest>
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QMediaDevices>
#include <QPointer>
#include <QSignalSpy>
#include <QVideoFrameFormat>
#include <atomic>
#include <cstring>
#include <rtc/rtc.hpp>
#include "../src/media/videoencodeworker.h"
#include "../src/media/rtctransportworker.h"
#include "../src/media/receive/remotemediareceiver.h"

// 在未联网的正式传输队列截取已打包的 H.264，保留实际 RTP 分片、序号和时间戳。
struct VideoTimingTestAccess {
    static QVector<QByteArray> encode(VideoEncodeWorker &encoder, RtcTransportWorker &transport,
                                      const QVideoFrame &frame, qint64 captureUs)
    {
        encoder.processVideoFrame(frame,captureUs);
        std::lock_guard<std::mutex> lock(transport.m_queueMutex);
        return transport.m_videoRtpFrames.isEmpty() ? QVector<QByteArray>{}
                                                   : transport.m_videoRtpFrames.dequeue();
    }
};

namespace {
QVideoFrame image(int shade)
{
    QVideoFrame frame(QVideoFrameFormat(QSize(64,64),QVideoFrameFormat::Format_YUV420P));
    if (!frame.map(QVideoFrame::WriteOnly)) return {};
    for (int plane=0;plane<3;++plane) std::memset(frame.bits(plane),plane ? 128 : shade,frame.mappedBytes(plane));
    frame.unmap();
    return frame;
}
int luma(QVideoFrame frame)
{
    if (!frame.map(QVideoFrame::ReadOnly)) return -1;
    const int shade=frame.bits(0)[0];
    frame.unmap();
    return shade;
}
struct Unit { QByteArray data; quint32 pts; int shade; };
QVector<Unit> makeUnits(int count)
{
    RtcTransportWorker transport;
    VideoEncodeWorker encoder;
    encoder.setTransportWorker(&transport);
    encoder.start();
    rtc::H264RtpDepacketizer depacketizer;
    QVector<Unit> frames;
    for (int i=0;i<count;++i) {
        const int shade=30+(i%20)*9;
        const auto packets=VideoTimingTestAccess::encode(encoder,transport,image(shade),1000000LL+i*1000000LL/15);
        if (packets.isEmpty()) return {};
        rtc::message_vector messages;
        for (const auto &packet:packets) {
            const auto *b=reinterpret_cast<const rtc::byte *>(packet.constData());
            messages.push_back(rtc::make_message(b,b+packet.size()));
        }
        depacketizer.incomingChain(messages,[](rtc::message_ptr){});
        for (const auto &message:messages) {
            if (!message->frameInfo) return {};
            frames.append({QByteArray(reinterpret_cast<const char *>(message->data()),int(message->size())),
                           message->frameInfo->timestamp,shade});
        }
    }
    return frames;
}

// 编码器输出按解码顺序而非显示顺序排列；第一批包不立即产出图像。
QVector<Unit> reordered()
{
    const auto *codec=avcodec_find_encoder_by_name("libx264");
    if (!codec) return {};
    auto *ctx=avcodec_alloc_context3(codec);
    ctx->width=ctx->height=64;
    ctx->time_base={1,90000};
    ctx->framerate={30,1};
    ctx->pix_fmt=AV_PIX_FMT_YUV420P;
    ctx->max_b_frames=2;
    ctx->gop_size=30;
    av_opt_set(ctx->priv_data,"x264-params","bframes=2:b-adapt=0:scenecut=0:keyint=30",0);
    if (avcodec_open2(ctx,codec,nullptr)<0) {avcodec_free_context(&ctx);return {};}
    auto *frame=av_frame_alloc();
    auto *packet=av_packet_alloc();
    frame->width=frame->height=64;
    frame->format=AV_PIX_FMT_YUV420P;
    QVector<Unit> packets;
    if (av_frame_get_buffer(frame,32)>=0) {
        for (int i=0;i<=18;++i) {
            if (av_frame_make_writable(frame)<0) break;
            frame->pts=i*3000;
            for (int p=0;p<3;++p)
                std::memset(frame->data[p],p ? 128 : 30+i*10,frame->linesize[p]*(p ? 32 : 64));
            if (avcodec_send_frame(ctx,i==18 ? nullptr : frame)<0) break;
            while (avcodec_receive_packet(ctx,packet)==0) {
                packets.append({QByteArray(reinterpret_cast<const char *>(packet->data),packet->size),
                                quint32(packet->pts),30+int(packet->pts/3000)*10});
                av_packet_unref(packet);
            }
        }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    return packets;
}
}

class AvSyncIntegrationTest : public QObject
{
    Q_OBJECT
    QVector<Unit> frames;
private slots:
    void initTestCase() {
        frames=makeUnits(48);
        QCOMPARE(frames.size(),48);
    }

    void J02_J04_J07_J10_pairedDecoders() {
        AvSyncScheduler scheduler;
        VideoReceivePipeline first,second;
        QElapsedTimer elapsed;
        elapsed.start();
        QVector<quint32> one,two;
        QVector<qint64> shown;
        bool content=true;
        int before=0;
        // 一条链路故意延后 250ms，另一条链路解码结果独立校验。
        QObject::connect(&first,&VideoReceivePipeline::frameDecoded,this,[&](QVideoFrame f,quint32 pts){
            const int index=int(pts/6000);
            if (index>=frames.size() || qAbs(luma(f)-frames[index].shade)>3) content=false;
            one<<pts;
            f.setStartTime(index);
            QTimer::singleShot(index==0 ? 0 : 250,&scheduler,[&scheduler,f,pts]{scheduler.queueVideoFrame(f,pts);});
        });
        QObject::connect(&second,&VideoReceivePipeline::frameDecoded,this,[&](QVideoFrame f,quint32 pts){
            const int index=int((pts-123456u)/6000u);
            if (index>=frames.size() || qAbs(luma(f)-frames[index].shade)>3) content=false;
            two<<pts;
        });
        QObject::connect(&scheduler,&AvSyncScheduler::videoFrameReady,this,[&](QVideoFrame f){
            if (!shown.empty() && f.startTime()<=shown.back()) content=false;
            shown<<f.startTime();
        });
        for (int i=0;i<frames.size();++i) {
            const auto &unit=frames[i];
            QCOMPARE(unit.pts,quint32(6000*i));
            const auto wait=i*1000LL/15-elapsed.elapsed();
            if (wait>0) QTest::qWait(int(wait));
            if (i==3) before=shown.size();
            first.receiveEncodedFrame(unit.data,unit.pts);
            second.receiveEncodedFrame(unit.data,unit.pts+123456);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!shown.empty() && shown.back()==47,1500);
        qInfo()<<"J02/J04/J07/J10 decoded"<<one.size()<<two.size()<<"shown"<<shown.size()<<"last"<<shown.back();
        QCOMPARE(one.size(),48);
        QCOMPARE(two.size(),48);
        QCOMPARE(before,1);
        QVERIFY(content);
        QVERIFY(shown.size()>=38);
        for (int i=0;i<48;++i) {
            QCOMPARE(one[i],quint32(i*6000));
            QCOMPARE(two[i],quint32(i*6000+123456));
        }
    }

    void J05_reorderedDisplayPts() {
        const auto units=reordered();
        QCOMPARE(units.size(),18);
        QVERIFY(units[1].pts>units[2].pts);
        VideoReceivePipeline decoder;
        QVector<QPair<int,quint32>> output;
        QObject::connect(&decoder,&VideoReceivePipeline::frameDecoded,this,[&](QVideoFrame f,quint32 pts){
            output.append({luma(f),pts});
        });
        for (const auto &u:units) {
            decoder.receiveEncodedFrame(u.data,u.pts);
            QTest::qWait(12);
        }
        QTRY_VERIFY_WITH_TIMEOUT(output.size()>=15,1000);
        qInfo()<<"J05 packets"<<units.size()<<"display frames"<<output.size()<<"first luma/pts"<<output.front();
        QVERIFY(output.size()<units.size());
        for (int i=0;i<output.size();++i) {
            QVERIFY(qAbs(output[i].first-(30+10*i))<=3);
            QCOMPARE(output[i].second,quint32(i*3000));
        }
    }


    void J06_G18_missingPts() {
        AVFrame frame{};
        frame.pts=frame.best_effort_timestamp=AV_NOPTS_VALUE;
        QVERIFY(!VideoReceivePipeline::decodedTimestamp(frame));
        frame.best_effort_timestamp=0;
        QCOMPARE(VideoReceivePipeline::decodedTimestamp(frame).value(),0u);
        frame.pts=0xffffffffLL;
        QCOMPARE(VideoReceivePipeline::decodedTimestamp(frame).value(),0xffffffffu);
    }

    void J08_J09_blockAndDecodeBacklog() {
        AvSyncScheduler scheduler;
        VideoReceivePipeline decoder;
        QSignalSpy decoded(&decoder,&VideoReceivePipeline::frameDecoded);
        QSignalSpy shown(&scheduler,&AvSyncScheduler::videoFrameReady);
        QObject::connect(&decoder,&VideoReceivePipeline::frameDecoded,&scheduler,&AvSyncScheduler::queueVideoFrame);
        // 真实主线程阻塞时另一路使用生产交接队列，直接测量解码完成到 Qt 消费的间隔。
        DecodedQueue<int> queue;
        QVector<qint64> delay;
        std::thread worker([&]{
            for (int i=0;i<8;++i)
                queue.post(this,i,i,{},[&](const auto &item) {
                    delay<<std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now()-item.decoded).count();
                });
        });
        worker.join();
        for (int i=0;i<8;++i) {
            decoder.receiveEncodedFrame(frames[i].data,frames[i].pts);
            QTest::qSleep(65);
        }
        QVERIFY(decoded.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(delay.size(),3,1000);
        QVERIFY(delay.front()>=250000);
        QTRY_VERIFY_WITH_TIMEOUT(!decoded.isEmpty() && !shown.isEmpty(),1000);
        QVERIFY(decoded.size()<=3 && scheduler.snapshot().queueDepth<=3);
        const auto previous=decoded.size();
        // 以高于解码能力的速度持续投递完整 IDR，不依赖丢失 P 帧后的参考链状态。
        for (int i=0;i<300;++i) decoder.receiveEncodedFrame(frames[0].data,48000u+i*30);
        QTest::qWait(350);
        const auto during=decoded.size()-previous;
        QVERIFY(during>0 && during<300);
        const auto before=shown.size();
        for (int i=0;i<18;++i) {
            decoder.receiveEncodedFrame(frames[i].data,quint32(90000+i*6000));
            QTest::qWait(66);
        }
        qInfo()<<"J08 Qt handoff us"<<delay.front()<<"J09 delivered during backlog"<<during
               <<"after IDR"<<shown.size()-before;
        QVERIFY(shown.size()-before>=10);
    }

    void G12_G13_G14_H07_H08_generation() {
        RemoteMediaReceiver receiver(63);
        QSignalSpy shown(&receiver,&RemoteMediaReceiver::videoFrameReady);
        RemoteTrackPtr previous;
        for (int j=1;j<=5;++j) {
            auto track=std::make_shared<RemoteTrack>();
            track->uid=63;
            track->generation=j;
            track->video=true;
            QVERIFY(track->push({frames[0].data,0})==RemoteTrack::PushResult::Wake);
            QVERIFY(receiver.receiveTrack(track));
            if (previous) {
                QVERIFY(!receiver.receiveTrack(previous));
                QVERIFY(!receiver.closeTrack(previous));
            }
            QTRY_COMPARE_WITH_TIMEOUT(shown.size(),j,1000);
            QCOMPARE(shown.back()[0].toInt(),63);
            receiver.receiveVideoFrame(frames[1].data,6000);
            QTest::qSleep(25);
            QVERIFY(receiver.closeTrack(track));
            QTest::qWait(45);
            QCOMPARE(shown.size(),j);
            previous=track;
        }
    }

    void J09_G14_trackOverflowAndRetirement() {
        using Result=RemoteTrack::PushResult;
        RemoteMediaReceiver receiver(9);
        QSignalSpy shown(&receiver,&RemoteMediaReceiver::videoFrameReady);
        auto track=std::make_shared<RemoteTrack>();
        track->video=true;
        track->generation=4;
        track->uid=9;
        // 交接层保留能解码的前缀，不能仅留下三张失去参考链的 P 帧。
        for (int i=0;i<12;++i) {
            auto result=track->push({frames[i].data,frames[i].pts});
            QVERIFY(result==(i==0 ? Result::Wake : i<3 ? Result::Queued : Result::Dropped));
        }
        QVERIFY(receiver.receiveTrack(track));
        QTRY_VERIFY_WITH_TIMEOUT(!shown.isEmpty(),1000);
        QVERIFY(track->push({frames[12].data,frames[12].pts})==Result::Dropped);
        const auto count=shown.size();
        for (int i=0;i<12;++i) {
            QVERIFY(track->push({frames[i].data,quint32(60000+i*6000)})==Result::Wake);
            QVERIFY(!receiver.receiveTrack(track));
            QTest::qWait(66);
        }
        QVERIFY(shown.size()-count>=7);
        for (int i=0;i<100;++i) {
            auto old=std::make_shared<RemoteTrack>();
            old->video=true;
            std::atomic<bool> started{false};
            std::thread sender([&]{
                old->push({frames[0].data,0});
                started=true;
                for (int j=0;j<40;++j) old->push({frames[j].data,frames[j].pts});
            });
            while (!started) std::this_thread::yield();
            old->deactivate();
            sender.join();
            QVERIFY(old->take().empty());
            QVERIFY(old->push({frames[0].data,0})==Result::Inactive);
        }
    }

    void H09_H10_H11_H12_destroy() {
        int callbacks=0;
        for (int j=0;j<100;++j) {
            QPointer<RemoteMediaReceiver> receiver=new RemoteMediaReceiver(7);
            QObject::connect(receiver,&RemoteMediaReceiver::videoFrameReady,this,[&]{++callbacks;});
            receiver->receiveVideoFrame(frames[0].data,0);
            if (j%10==0) QTest::qSleep(15);
            delete receiver.data();
            QVERIFY(receiver.isNull());
        }
        QTest::qWait(100);
        QCOMPARE(callbacks,0);
        for (bool future:{false,true}) {
            qint64 now=0;
            auto *s=new AvSyncScheduler([&]{return now;},[]{return AvSyncScheduler::AudioSample{};});
            s->queueVideoFrame(image(30),0);
            s->tick();
            if (future) {
                s->queueVideoFrame(image(40),9000);
                s->tick();
                QCOMPARE(s->snapshot().queueDepth,1);
            } else {
                for (int i=1;i<30 && !s->snapshot().recovering;++i) {
                    now=250000+i*33333;
                    s->queueVideoFrame(image(50),i*3000);
                    s->tick();
                }
                QVERIFY(s->snapshot().recovering);
            }
            QPointer<AvSyncScheduler> alive=s;
            QMetaObject::invokeMethod(s,[s]{s->tick();},Qt::QueuedConnection);
            delete s;
            QCoreApplication::processEvents();
            QVERIFY(!alive);
        }
    }

    void C01_realTimer() {
        AvSyncScheduler s;
        QElapsedTimer timer;
        timer.start();
        QVector<qint64> ids,times;
        QObject::connect(&s,&AvSyncScheduler::videoFrameReady,this,[&](const QVideoFrame &frame){
            ids<<frame.startTime();
            times<<timer.elapsed();
        });
        auto frame=image(40);
        frame.setStartTime(0);
        s.queueVideoFrame(frame,0);
        QTest::qWait(20);
        QCOMPARE(ids.size(),1);
        const auto onset=timer.elapsed();
        QTest::qWait(250);
        const auto arrival=timer.elapsed();
        for (int i=1;i<=205;++i) {
            const auto due=arrival+(i-1)*1000LL/30;
            if (timer.elapsed()<due) QTest::qWait(int(due-timer.elapsed()));
            auto f=image(30+i%160);
            f.setStartTime(i);
            s.queueVideoFrame(f,quint32((timer.elapsed()-250)*90));
            if (i==41) qInfo()<<"C01 first 40 shown"<<ids.size()-1;
        }
        QTest::qWait(100);
        QVERIFY(ids.size()>150);
        QVERIFY(times[1]-onset<=800 && times[1]-arrival<=800);
        QVERIFY(times.back()-times[1]>=5000);
        const double rate=(ids.size()-2)*1000./(times.back()-times[1]);
        qInfo()<<"C01 onset/arrival ms"<<times[1]-onset<<times[1]-arrival<<"effective fps"<<rate;
        QVERIFY(rate>=27.);
        for (int i=1;i<ids.size();++i) {
            QVERIFY(ids[i]>ids[i-1]);
            if (i>1) QVERIFY(times[i]-times[i-1]<=500);
        }
    }

    void F03_F05_F07_F09_realDevice() {
        const auto device=QMediaDevices::defaultAudioOutput();
        QAudioFormat format;
        format.setSampleRate(48000);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        if (device.isNull() || !device.isFormatSupported(format)) QSKIP("No 48 kHz mono Int16 device");
        QAudioSink sink(device,format);
        sink.setBufferSize(5760);
        auto *out=sink.start();
        QVERIFY(out);
        QVERIFY(out->write(QByteArray(3840,0))>0);
        QTRY_VERIFY_WITH_TIMEOUT(sink.processedUSecs()>0,1500);
        const auto played=sink.processedUSecs();
        QTRY_COMPARE_WITH_TIMEOUT(sink.state(),QAudio::IdleState,1500);
        QVERIFY(out->write(QByteArray(3840,0))>0);
        QTRY_VERIFY_WITH_TIMEOUT(sink.processedUSecs()>played,1500);
        qInfo()<<"QAudioSink consumed us"<<played<<sink.processedUSecs();
        sink.stop();
        QCOMPARE(sink.state(),QAudio::StoppedState);
        AvSyncScheduler s;
        int pcm=0;
        auto feed=[&] {
            for (int j=0;j<50;++j) {
                s.queueAudioPcm(QByteArray(1920,0),pcm++*960);
                QTest::qWait(20);
            }
        };
        s.queueAudioPcm(QByteArray(1920,0),pcm++*960);
        QVERIFY(!s.snapshot().usingAudio);
        feed();
        QVERIFY(s.snapshot().usingAudio);
        QTest::qWait(500);
        QVERIFY(!s.snapshot().usingAudio);
        feed();
        QVERIFY(s.snapshot().usingAudio);
        s.resetAudio();
        QVERIFY(!s.snapshot().usingAudio);
    }
};
QTEST_GUILESS_MAIN(AvSyncIntegrationTest)
#include "avsyncintegration_test.moc"
