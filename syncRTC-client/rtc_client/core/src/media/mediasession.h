#ifndef MEDIASESSION_H
#define MEDIASESSION_H

#include <QByteArray>
#include "receive/remotetrack.h"
#include <QObject>
#include <QString>

#include <memory>
#include <mutex>
#include <map>

namespace rtc {
class PeerConnection;
class Track;
}

class MediaSession : public QObject
{
    Q_OBJECT
public:
    explicit MediaSession(QObject *parent = nullptr);
    ~MediaSession() override;

    // 创建客户端到MediaServer的PeerConnection和音视频发送Track，并生成本地offer。
    void startMediaSession(const QString &meetingId);
    void stopMediaSession();
    void setRemoteDescription(const QString &sdp, const QString &type);
    void setRemoteOffer(const QString &sdp);
    void addRemoteCandidate(const QString &candidate, const QString &mid);
    void sendVideoRtp(const QByteArray &packet);
    void sendAudioRtp(const QByteArray &packet);

signals:
    // offer/candidate 仍走现有 RealtimeServer 控制链路，不由传输类直接发送。
    void localOfferReady(const QString &meetingId, const QString &sdp, quint64 generation);
    void localAnswerReady(const QString &meetingId, const QString &sdp, quint64 generation);
    void localCandidateReady(const QString &meetingId, const QString &candidate,
                             const QString &mid, quint64 generation);
    // 这里交出的仍是编码数据：视频为 H.264 Annex-B 帧，音频为单个 Opus 帧。
    // 解码、音画同步和播放由后续 receive 目录中的接收链路负责。
    void remoteTrackReady(const RemoteTrackPtr &track);

private:
    quint64 m_diagnosticGeneration = 0;
    struct Callbacks;
    std::shared_ptr<Callbacks> m_callbacks;
    std::shared_ptr<rtc::PeerConnection> m_peerConnection;
    std::shared_ptr<rtc::Track> m_videoTrack;
    std::shared_ptr<rtc::Track> m_audioTrack;
    std::map<std::pair<int, bool>, std::shared_ptr<rtc::Track>> m_remoteTracks;
};

#endif // MEDIASESSION_H
