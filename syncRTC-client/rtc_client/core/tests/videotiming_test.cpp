#include <QTest>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QVideoFrameFormat>
#include <cstring>
#include <rtc/rtc.hpp>
#include "../src/media/videoencodeworker.h"
#include "../src/media/rtctransportworker.h"
#include "../src/media/receive/videoreceivepipeline.h"
#include "../src/media/receive/avsyncscheduler.h"

// 使用真实编码器和 RTP 打包器，只从未联网的传输队列取包，不访问生产服务器或摄像头。
struct VideoTimingTestAccess {
    static QVector<QByteArray> encode(VideoEncodeWorker &encoder, RtcTransportWorker &transport,
                                      const QVideoFrame &frame)
    {
        encoder.enqueueVideoFrame(frame);
        encoder.processNextFrame();
        std::lock_guard<std::mutex> lock(transport.m_queueMutex);
        return transport.m_videoRtpFrames.isEmpty() ? QVector<QByteArray>{}
                                                   : transport.m_videoRtpFrames.dequeue();
    }
};

namespace {
QVideoFrame image(int shade)
{
    QVideoFrame frame(QVideoFrameFormat(QSize(64,64), QVideoFrameFormat::Format_YUV420P));
    if (!frame.map(QVideoFrame::WriteOnly)) return {};
    for (int plane=0; plane<3; ++plane)
        std::memset(frame.bits(plane), plane==0 ? shade : 128, frame.mappedBytes(plane));
    frame.unmap();
    return frame;
}
quint32 timestamp(const QVector<QByteArray> &packets)
{
    return reinterpret_cast<const rtc::RtpHeader *>(packets.front().constData())->timestamp();
}
}

class VideoTimingTest : public QObject
{
    Q_OBJECT
private slots:
    void lowFrameRatePreservesElapsedCaptureTime()
    {
        RtcTransportWorker transport;
        VideoEncodeWorker encoder;
        encoder.setTransportWorker(&transport);
        encoder.start();
        QElapsedTimer clock;
        clock.start();
        const auto first=VideoTimingTestAccess::encode(encoder,transport,image(30));
        QVERIFY(!first.isEmpty());
        quint32 lastTimestamp=timestamp(first);
        qint64 lastCaptureMs=0;
        for (int i=1; i<=8; ++i) {
            QTest::qWait(80); // 模拟不足 30fps 的真实摄像头或编码速度。
            const auto frame=image(30+i*15);
            lastCaptureMs=clock.elapsed();
            const auto packets=VideoTimingTestAccess::encode(encoder,transport,frame);
            QVERIFY(!packets.isEmpty());
            lastTimestamp=timestamp(packets);
        }
        const qint64 mediaMs=quint32(lastTimestamp-timestamp(first))/90;
        qInfo() << "capture_ms=" << lastCaptureMs << "rtp_elapsed_ms=" << mediaMs;
        QVERIFY2(qAbs(mediaMs-lastCaptureMs)<40, "RTP 必须跟随真实经过时间，不能固定按帧数/30 推进");
    }

    void replacedRawFramesDoNotCompressTime()
    {
        RtcTransportWorker transport;
        VideoEncodeWorker encoder;
        encoder.setTransportWorker(&transport);
        encoder.start();
        QElapsedTimer clock;
        clock.start();
        const auto first=VideoTimingTestAccess::encode(encoder,transport,image(40));
        QVERIFY(!first.isEmpty());
        encoder.enqueueVideoFrame(image(50));
        QTest::qSleep(180); // 不处理事件，模拟工作线程繁忙，旧采集帧被更新帧替换。
        const qint64 captureMs=clock.elapsed();
        const auto latest=VideoTimingTestAccess::encode(encoder,transport,image(80));
        QVERIFY(!latest.isEmpty());
        const qint64 mediaMs=quint32(timestamp(latest)-timestamp(first))/90;
        qInfo() << "replacement_capture_ms=" << captureMs << "rtp_elapsed_ms=" << mediaMs;
        QVERIFY2(qAbs(mediaMs-captureMs)<40, "丢原始帧后，剩余画面的时间间隔仍应保留");
    }

    void lowFrameRateContinuesThroughDecodeAndSync()
    {
        RtcTransportWorker transport;
        VideoEncodeWorker encoder;
        encoder.setTransportWorker(&transport);
        encoder.start();
        AvSyncScheduler scheduler;
        VideoReceivePipeline decoder;
        QObject::connect(&decoder,&VideoReceivePipeline::frameDecoded,
                         &scheduler,&AvSyncScheduler::queueVideoFrame);
        QSignalSpy decoded(&decoder,&VideoReceivePipeline::frameDecoded);
        QSignalSpy rendered(&scheduler,&AvSyncScheduler::videoFrameReady);
        rtc::H264RtpDepacketizer depacketizer;
        for (int i=0; i<12; ++i) {
            if (i) QTest::qWait(80);
            const auto packets=VideoTimingTestAccess::encode(encoder,transport,image(30+i*12));
            QVERIFY(!packets.isEmpty());
            rtc::message_vector messages;
            for (const auto &packet:packets) {
                const auto *begin=reinterpret_cast<const rtc::byte *>(packet.constData());
                messages.push_back(rtc::make_message(begin,begin+packet.size()));
            }
            depacketizer.incomingChain(messages,[](rtc::message_ptr) {});
            for (const auto &message:messages) {
                QVERIFY(message->frameInfo);
                decoder.receiveEncodedFrame(QByteArray(reinterpret_cast<const char *>(message->data()),
                                                        int(message->size())), message->frameInfo->timestamp);
            }
        }
        QTest::qWait(80);
        qInfo() << "decoded=" << decoded.count() << "rendered=" << rendered.count();
        QVERIFY2(decoded.count()>=10, "真实 H.264 链路应持续解码");
        QVERIFY2(rendered.count()>=10, "低帧率下也应持续输出画面，不能解码继续而同步永久丢弃");
    }
};
QTEST_GUILESS_MAIN(VideoTimingTest)
#include "videotiming_test.moc"
