#include "../mediadiagnostics.h"
#include "remotemediareceiver.h"
#include <QDebug>

RemoteMediaReceiver::RemoteMediaReceiver(int publisherUid, QObject *parent)
    : QObject(parent)
    , m_publisherUid(publisherUid)
    , m_videoPipeline()
    , m_audioPipeline()
    , m_syncScheduler()
{
    static int receiverSequence = 0; // 接收对象只由主线程建立。
    const QString stream = QString::number(publisherUid) + "/rx" + QString::number(++receiverSequence);
    setObjectName(stream);
    m_videoPipeline.setObjectName(stream);
    m_audioPipeline.setObjectName(stream);
    m_syncScheduler.setObjectName(stream);
    qInfo() << "[media-receiver-create] stream=" << stream;
    mediaCount("decode", stream, "input", 0);
    mediaCount("sync", stream, "queued", 0);
    // 有界解码结果队列在 Qt 主线程中交接，旧轨失效后其解码输出不会交给新轨。
    connect(&m_videoPipeline, &VideoReceivePipeline::frameDecoded,
            this, [this](const QVideoFrame &frame, quint32 rtp) {
        if (!m_videoTrack || m_videoTrack->active)
            m_syncScheduler.queueVideoFrameForGeneration(frame, rtp, m_videoGeneration);
    });
    connect(&m_audioPipeline, &AudioReceivePipeline::pcmDecoded,
            &m_syncScheduler, &AvSyncScheduler::queueAudioPcm);

    // Scheduler 只在视频到达显示时间后发出信号，这里补回发布者 UID，
    // 让 MediaController 能把画面交给对应成员的 QVideoSink。
    connect(&m_syncScheduler, &AvSyncScheduler::videoFrameReady,
            this, [this](const QVideoFrame &frame) {
        if (!m_videoTrack || m_videoTrack->active) emit videoFrameReady(m_publisherUid, frame);
    });
}

RemoteMediaReceiver::~RemoteMediaReceiver()
{
    if (m_videoTrack) m_videoTrack->deactivate();
    if (m_audioTrack) m_audioTrack->deactivate();
    qInfo() << "[media-receiver-destroy] stream=" << objectName();
}

bool RemoteMediaReceiver::receiveTrack(const RemoteTrackPtr &track)
{
    if (!track || track->uid != m_publisherUid || !track->active) return false;
    auto &current = track->video ? m_videoTrack : m_audioTrack;
    const bool changed = current != track;
    if (changed) {
        if (current && current->generation >= track->generation) return false;
        if (current) current->deactivate();
        current = track;
        if (track->video) m_syncScheduler.resetVideo(++m_videoGeneration);
        else m_syncScheduler.resetAudio();
    }
    for (const auto &packet : track->take()) {
        if (track->video) receiveVideoFrame(packet.data, packet.rtp);
        else receiveAudioFrame(packet.data, packet.rtp);
    }
    return changed;
}

bool RemoteMediaReceiver::closeTrack(const RemoteTrackPtr &track)
{
    if (!track || (track->video ? m_videoTrack : m_audioTrack) != track) return false;
    track->deactivate();
    if (track->video) m_syncScheduler.resetVideo(++m_videoGeneration);
    else m_syncScheduler.resetAudio();
    return true;
}

void RemoteMediaReceiver::receiveVideoFrame(const QByteArray &frame, quint32 rtpTimestamp)
{
    // 远端视频和音频在这里分流。视频数据保持 H.264 编码格式，交给视频接收管线。
    m_videoPipeline.receiveEncodedFrame(frame, rtpTimestamp, m_videoTrack);
}

void RemoteMediaReceiver::receiveAudioFrame(const QByteArray &frame, quint32 rtpTimestamp)
{
    // Opus 编码帧只进入音频接收管线，不在协调层修改内容或时间戳。
    m_audioPipeline.receiveEncodedFrame(frame, rtpTimestamp, m_audioTrack);
}
