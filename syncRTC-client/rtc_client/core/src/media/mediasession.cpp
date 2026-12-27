#include "mediadiagnostics.h"
#include "mediasession.h"
#include "../models/global.h"

#include <qdebug.h>
#include <map>

#if __has_include(<rtc/rtc.hpp>)
#include <rtc/rtc.hpp>
#else
#include <rtc/rtc.h>
#endif

namespace {
// 放在解包器前只读计数，不消费或改写 RTP；用于区分未收包与收包后未组出完整帧。
class RtpDiagnosticHandler : public rtc::MediaHandler
{
public:
    explicit RtpDiagnosticHandler(QString stream) : m_stream(std::move(stream))
    {
        mediaCount("rtp-receive", m_stream, "packets", 0);
    }
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override
    {
        for (const auto &message : messages) {
            if (message->type == rtc::Message::Control) {
                mediaCount("rtp-receive", m_stream, "rtcp");
                continue;
            }
            if (message->type != rtc::Message::Binary || message->size() < sizeof(rtc::RtpHeader)) continue;
            const auto *header = reinterpret_cast<const rtc::RtpHeader *>(message->data());
            mediaCount("rtp-receive", m_stream, "packets");
            mediaValue("rtp-receive", m_stream, "last_sequence", header->seqNumber());
            mediaValue("rtp-receive", m_stream, "last_timestamp", header->timestamp());
            mediaValue("rtp-receive", m_stream, "ssrc", header->ssrc());
        }
    }
private:
    QString m_stream;
};
}

// 库线程只在短临界区内投递信号。停止时先撤销 owner，释放库对象时不持锁，
// 避免等待在途回调和释放 PeerConnection 互相阻塞。
struct MediaSession::Callbacks {
    std::mutex mutex;
    MediaSession *owner = nullptr;
    std::map<std::pair<int, bool>, RemoteTrackPtr> tracks;
};

MediaSession::MediaSession(QObject *parent)
    : QObject(parent)
{
}

MediaSession::~MediaSession()
{
    if (m_callbacks) stopMediaSession();
}

void MediaSession::startMediaSession(const QString &meetingId)
{
    if (m_callbacks) stopMediaSession();
    auto callbacks = m_callbacks = std::make_shared<Callbacks>();
    callbacks->owner = this;
    const quint64 generation = ++m_diagnosticGeneration;
    qInfo() << "[media-session-start] meeting=" << meetingId << "generation=" << generation;

    rtc::Configuration config;
    config.disableAutoNegotiation = true;

    // STUN 用于让客户端在 NAT 后收集 srflx candidate。candidate 仍通过现有
    // localCandidateReady -> TcpMgr -> RealtimeServer 控制链路发送给 MediaServer。
    const quint16 stunPort = WebRtcStunPort.toUShort();
    if (!WebRtcStunHost.isEmpty() && stunPort != 0) {
        config.iceServers.emplace_back(WebRtcStunHost.toStdString(), stunPort);
    }

    // 当前云端 coturn 已开放 UDP 3478 与 UDP relay 端口范围。仅在运行配置提供完整
    // TURN 凭据时才加入 TurnUdp，避免把空密码配置成无效 relay server。
    const quint16 turnPort = WebRtcTurnPort.toUShort();
    if (!WebRtcTurnHost.isEmpty() && turnPort != 0
        && !WebRtcTurnUsername.isEmpty() && !WebRtcTurnPassword.isEmpty()) {
        config.iceServers.emplace_back(
            WebRtcTurnHost.toStdString(),
            turnPort,
            WebRtcTurnUsername.toStdString(),
            WebRtcTurnPassword.toStdString(),
            rtc::IceServer::RelayType::TurnUdp);
    }

    m_peerConnection = std::make_shared<rtc::PeerConnection>(config);
    m_peerConnection->onStateChange([generation](rtc::PeerConnection::State state) {
        qInfo() << "[media-pc-state] generation=" << generation << "state=" << int(state);
    });
    m_peerConnection->onIceStateChange([generation](rtc::PeerConnection::IceState state) {
        qInfo() << "[media-ice-state] generation=" << generation << "state=" << int(state);
    });

    m_peerConnection->onLocalDescription([callbacks, generation, meetingId](rtc::Description description) {
        const QString sdp = QString::fromStdString(std::string(description));
        qInfo() << "[media-local-description] generation=" << generation
                << "type=" << int(description.type()) << "bytes=" << sdp.toUtf8().size();
        std::lock_guard<std::mutex> lock(callbacks->mutex);
        if (!callbacks->owner) return;
        if (description.type() == rtc::Description::Type::Answer)
            emit callbacks->owner->localAnswerReady(meetingId, sdp, generation);
        else
            emit callbacks->owner->localOfferReady(meetingId, sdp, generation);
    });

    m_peerConnection->onLocalCandidate([callbacks, generation, meetingId](rtc::Candidate candidate) {
        std::lock_guard<std::mutex> lock(callbacks->mutex);
        if (callbacks->owner)
            emit callbacks->owner->localCandidateReady(meetingId,
                QString::fromStdString(std::string(candidate)),
                QString::fromStdString(candidate.mid()), generation);
    });

    m_peerConnection->onTrack([callbacks, generation](std::shared_ptr<rtc::Track> track) {
        const QString mid = QString::fromStdString(track->mid());
        // MediaRoom 按房间递增分配 SSRC，服务端 MID 为 type-ssrc-uid。
        const auto parts = mid.split('-');
        const auto type = QString::fromStdString(track->description().type());
        if (parts.size() != 3 || parts[0] != type || (type != "video" && type != "audio")) return;
        auto inbox = std::make_shared<RemoteTrack>();
        inbox->uid = parts[2].toInt();
        inbox->video = type == "video";
        inbox->generation = parts[1].toUInt();
        if (inbox->uid <= 0 || !inbox->generation) return;
        const QString stream = QString::number(inbox->uid) + "/g" + QString::number(generation) + "/" + mid;
        qInfo() << "[media-remote-track] generation=" << generation << "uid=" << inbox->uid
                << "mid=" << mid << "type=" << type;
        mediaCount("receive", stream, inbox->video ? "video_frames" : "audio_frames", 0);
        auto handler = std::make_shared<RtpDiagnosticHandler>(stream);
        if (inbox->video)
            handler->addToChain(std::make_shared<rtc::H264RtpDepacketizer>());
        else
            handler->addToChain(std::make_shared<rtc::OpusRtpDepacketizer>());
        track->setMediaHandler(handler);
        track->onOpen([stream] { qInfo() << "[media-remote-track-open] stream=" << stream; });

        // 同一用户同类轨只保留当前对象。旧轨的析构可能触发库回调，必须在锁外释放。
        std::shared_ptr<rtc::Track> retired;
        {
            std::lock_guard<std::mutex> lock(callbacks->mutex);
            if (!callbacks->owner) return;
            auto &current = callbacks->tracks[{inbox->uid, inbox->video}];
            if (current && current->generation >= inbox->generation) return;
            if (current) current->deactivate();
            current = inbox;
            auto &slot = callbacks->owner->m_remoteTracks[{inbox->uid, inbox->video}];
            retired = std::exchange(slot, track);
            emit callbacks->owner->remoteTrackReady(inbox);
        }
        const std::weak_ptr<RemoteTrack> weakInbox = inbox;
        track->onClosed([callbacks, weakInbox] {
            const auto inbox = weakInbox.lock();
            if (!inbox) return;
            std::lock_guard<std::mutex> lock(callbacks->mutex);
            if (inbox->deactivate() && callbacks->owner)
                emit callbacks->owner->remoteTrackReady(inbox);
        });
        track->onFrame([callbacks, weakInbox, stream](rtc::binary frame, rtc::FrameInfo info) {
            const auto inbox = weakInbox.lock();
            if (!inbox || !inbox->active || frame.empty()) return;
            mediaCount("receive", stream, inbox->video ? "video_frames" : "audio_frames");
            if (inbox->video) mediaCount("receive", stream, "video_bytes", frame.size());
            mediaValue("receive", stream, "rtp_timestamp", info.timestamp);
            // 一个批次只投递一次唤醒。入队和失效共用同一把锁，旧回调不能回填。
            QByteArray data(reinterpret_cast<const char *>(frame.data()), qsizetype(frame.size()));
            const auto result = inbox->push({std::move(data), info.timestamp});
            if (result == RemoteTrack::PushResult::Dropped)
                mediaCount("receive", stream, "handoff_overflow");
            if (result != RemoteTrack::PushResult::Wake) return;
            std::lock_guard<std::mutex> lock(callbacks->mutex);
            if (callbacks->owner && inbox->active)
                emit callbacks->owner->remoteTrackReady(inbox);
        });
    });

    rtc::Description::Video video("video");
    video.addH264Codec(96);
    video.addSSRC(123456, "video", "syncRTC", "video");

    rtc::Description::Audio audio("audio");
    audio.addOpusCodec(111);
    audio.addSSRC(654321, "audio", "syncRTC", "audio");

    // 这两个Track属于客户端与MediaServer之间的PeerConnection。
    // addTrack把固定的编解码器、Payload Type和SSRC写入本地offer；MediaServer返回answer并完成ICE后，
    // Track会进入Open状态。之后写入Track的RTP包会由libdatachannel完成DTLS/SRTP保护并发送给MediaServer。
    // offer/candidate仍由上层通过TcpMgr发给RealtimeServer，它们只是协商信令，不承载音视频数据。
    m_videoTrack = m_peerConnection->addTrack(video);
    m_audioTrack = m_peerConnection->addTrack(audio);
    m_videoTrack->onOpen([generation] { qInfo() << "[media-publish-open] type=video generation=" << generation; });
    m_audioTrack->onOpen([generation] { qInfo() << "[media-publish-open] type=audio generation=" << generation; });
    m_peerConnection->setLocalDescription();
}

void MediaSession::stopMediaSession()
{
    qInfo() << "[media-session-stop] generation=" << m_diagnosticGeneration;
    if (m_callbacks) {
        std::lock_guard<std::mutex> lock(m_callbacks->mutex);
        m_callbacks->owner = nullptr;
        for (const auto &entry : m_callbacks->tracks) entry.second->deactivate();
        m_callbacks->tracks.clear();
    }
    m_callbacks.reset();
    m_videoTrack.reset();
    m_audioTrack.reset();
    m_peerConnection.reset();
    m_remoteTracks.clear();
}

void MediaSession::setRemoteDescription(const QString &sdp, const QString &type)
{
    // SDP 是整场 WebRTC 协商的说明书：包含编解码器、媒体方向、DTLS 指纹等信息。
    qInfo() << "[media-answer-apply] generation=" << m_diagnosticGeneration
            << "type=" << type << "sdp_bytes=" << sdp.toUtf8().size();
    m_peerConnection->setRemoteDescription(
        rtc::Description(sdp.toStdString(), type.toStdString()));
}

void MediaSession::setRemoteOffer(const QString &sdp)
{
    // 先应用 MediaServer 的 Offer，使 libdatachannel 创建新增的接收 Track；
    // 再显式生成 Answer。客户端关闭了自动协商，所以这一步不能省略。
    qInfo() << "[media-offer-apply] generation=" << m_diagnosticGeneration << "sdp_bytes=" << sdp.toUtf8().size();
    m_peerConnection->setRemoteDescription(rtc::Description(sdp.toStdString(), "offer"));
    qInfo() << "[media-offer-applied] generation=" << m_diagnosticGeneration;
    m_peerConnection->setLocalDescription();
}

void MediaSession::addRemoteCandidate(const QString &candidate, const QString &mid)
{
    // ICE candidate 是对端的可连接地址；设置后 PeerConnection 会尝试打通网络路径。
    m_peerConnection->addRemoteCandidate(
        rtc::Candidate(candidate.toStdString(), mid.toStdString()));
}

void MediaSession::sendVideoRtp(const QByteArray &packet)
{
    if (packet.isEmpty() || !m_videoTrack || !m_videoTrack->isOpen()) {
        mediaCount("send", "local", "video_not_open");
        return;
    }

    const bool accepted = m_videoTrack->send(reinterpret_cast<const rtc::byte *>(packet.constData()),
                                            static_cast<size_t>(packet.size()));
    mediaCount("send", "local", accepted ? "video_accepted" : "video_not_accepted");
    mediaCount("send", "local", "video_bytes_attempted", packet.size());
}

void MediaSession::sendAudioRtp(const QByteArray &packet)
{
    if (packet.isEmpty() || !m_audioTrack || !m_audioTrack->isOpen()) {
        mediaCount("send", "local", "audio_not_open");
        return;
    }

    const bool accepted = m_audioTrack->send(reinterpret_cast<const rtc::byte *>(packet.constData()),
                                            static_cast<size_t>(packet.size()));
    mediaCount("send", "local", accepted ? "audio_accepted" : "audio_not_accepted");
}
