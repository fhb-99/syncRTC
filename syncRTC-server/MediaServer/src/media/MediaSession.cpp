#include "media/MediaSession.h"
#include "config/ConfigMgr.h"
#include "MediaRttHandler.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <cmath>
#include <iostream>
#include <mutex>
#include <utility>

namespace {

// 不同 room worker 会并发创建会话。这里只需要唯一编号，不承担其他状态的同步。
std::atomic<std::uint64_t> next_session_id{1};

} // namespace

MediaSession::MediaSession(std::uint64_t meeting_id,
                           int uid,
                           std::uint64_t signal_id,
                           std::weak_ptr<Session> signal_session,
                           SignalCallback signal_callback,
                           TrackReadyCallback track_ready_callback,
                           MediaPacketCallback media_packet_callback)
    : m_meeting_id(meeting_id),
      m_uid(uid),
      m_instance_id(next_session_id.fetch_add(1, std::memory_order_relaxed)),
      m_signal_id(signal_id),
      m_signal_session(std::move(signal_session)),
      m_signal_callback(signal_callback),
      m_track_ready_callback(std::move(track_ready_callback)),
      m_media_packet_callback(std::move(media_packet_callback))
{
    // 线上运行配置将 STUN/TURN 放在 [WebRTC] 段。每个 MediaSession 都会创建一条
    // 独立 PeerConnection，因此必须在构造 PeerConnection 前把 ICE server 写入配置。
    // 本地源码模板尚未填写这些键时保持原有行为，避免本地测试因空端口转换而启动失败。
    SectionInfo webRtcConfig = ConfigMgr::Init()["WebRTC"];
    const std::string stunHost = webRtcConfig["StunHost"];
    const std::string stunPort = webRtcConfig["StunPort"];
    const std::string turnHost = webRtcConfig["TurnHost"];
    const std::string turnPort = webRtcConfig["TurnPort"];
    const std::string turnUsername = webRtcConfig["TurnUsername"];
    const std::string turnPassword = webRtcConfig["TurnPassword"];

    rtc::Configuration configuration;
    // 消费 Track 创建后需要通过后续的服务端 Offer 告知客户端。本阶段先关闭自动协商，
    // 避免 addTrack 立即生成一个 RealtimeServer 还不能转发的 Offer。
    configuration.disableAutoNegotiation = true;

    // coturn 的 3478 端口同时提供 STUN 服务。配置后 libdatachannel 会在候选收集阶段
    // 生成 srflx candidate，并沿现有 onLocalCandidate -> UDS -> RealtimeServer 链路发送。
    if (!stunHost.empty() && !stunPort.empty()) {
        configuration.iceServers.emplace_back(
            stunHost, static_cast<uint16_t>(std::stoul(stunPort)));
    }

    // 当前线上安全组已放通 TURN UDP 控制端口和 UDP relay 范围，因此仅声明 TurnUdp。
    // TURN 用户名和密码只从服务器运行配置读取，不进入 SDP、日志或客户端代码。
    if (!turnHost.empty() && !turnPort.empty()
        && !turnUsername.empty() && !turnPassword.empty()) {
        configuration.iceServers.emplace_back(
            turnHost,
            static_cast<uint16_t>(std::stoul(turnPort)),
            turnUsername,
            turnPassword,
            rtc::IceServer::RelayType::TurnUdp);
    }

    m_peer_connection = std::make_shared<rtc::PeerConnection>(configuration);

    // 本地信令由库异步通知。按值捕获不可变身份和投递函数，不读取 MediaSession，
    // 即使通知晚于会话销毁，也只会产生可被 RoomWorker 丢弃的旧事件。
    const std::uint64_t session_id = m_instance_id;
    m_peer_connection->onLocalDescription(
        [meeting_id, uid, signal_id, session_id, signal_callback](rtc::Description description) {
            MediaSignalResponse response;
            response.signal_id = signal_id;
            response.meeting_id = meeting_id;
            response.uid = uid;
            response.signal_type = description.typeString();
            response.sdp = std::string(description);
            signal_callback(session_id, std::move(response));
        });
    m_peer_connection->onLocalCandidate(
        [meeting_id, uid, signal_id, session_id, signal_callback](rtc::Candidate candidate) {
            MediaSignalResponse response;
            response.signal_id = signal_id;
            response.meeting_id = meeting_id;
            response.uid = uid;
            response.signal_type = "candidate";
            response.candidate = std::string(candidate);
            response.mid = candidate.mid();
            signal_callback(session_id, std::move(response));
        });
}

std::uint64_t MediaSession::GetMeetingId() const
{
    return m_meeting_id;
}

int MediaSession::GetUid() const
{
    return m_uid;
}

std::uint64_t MediaSession::GetInstanceId() const
{
    return m_instance_id;
}

std::uint64_t MediaSession::GetSignalId() const
{
    return m_signal_id;
}

std::shared_ptr<Session> MediaSession::GetSignalSession() const
{
    return m_signal_session.lock();
}

void MediaSession::SetRemoteOffer(std::string sdp)
{
    // 构造函数中尚未建立 shared_ptr 所有权，在应用首份 Offer 前注册弱引用回调。
    // onTrack 仍只保存接收 Track、安装收包回调，不在库内部锁中登记房间或发起协商。
    m_peer_connection->onTrack([weak_session = weak_from_this()](std::shared_ptr<rtc::Track> track) {
        const auto session = weak_session.lock();
        if (!session) {
            return;
        }

        const std::string media_type = track->description().type();
        if (media_type != "video" && media_type != "audio") {
            return;
        }

        // 判断 客户端和服务器的 Track 是否正常建立
        std::cout << "[track-in-ready]"
                  << " meeting=" << session->m_meeting_id
                  << " publisher=" << session->m_uid
                  << " media=" << media_type
                  << " mid=" << track->description().mid()
                  << std::endl;

        {
            std::lock_guard<std::mutex> lock(session->m_track_mutex);
            // 这里保存的是客户端发布给 MediaServer 的接收 Track。
            // 保存 shared_ptr 可以保证后续 RTP 到达时 Track 及其回调仍然有效。
            if (media_type == "video") {
                session->m_incoming_video_track = track;
            } else {
                session->m_incoming_audio_track = track;
            }
        }

        const std::uint64_t meeting_id = session->m_meeting_id;
        const int publisher_uid = session->m_uid;
        // 按值保留来源实例号，不在到包时根据 UID 查询并替换成当前会话身份。
        const std::uint64_t publisher_session_id = session->m_instance_id;
        // 上行 SR 在本段链路闭环，送入房间转发的仍只有 RTP。
        track->setMediaHandler(std::make_shared<syncrtc::MediaRttHandler>("syncRTC-media-server"));
        const MediaPacketCallback packet_callback = session->m_media_packet_callback;
        track->onMessage(
            [meeting_id, publisher_uid, publisher_session_id, media_type, packet_callback](rtc::binary packet) {
                // SR/RR 已由本 Track 处理，其余控制包同样不能作为媒体转发。
                if (rtc::IsRtcp(packet)) {
                    return;
                }

                // RTP 到包频率很高，只输出首包和每 300 包的采样日志，避免淹没转发异常。
                static std::atomic<std::uint64_t> received{0};
                const std::uint64_t count = ++received;
                if (count == 1 || count % 300 == 0) {
                    std::cout << "[rtp-in]"
                              << " meeting=" << meeting_id
                              << " publisher=" << publisher_uid
                              << " media=" << media_type
                              << " bytes=" << packet.size()
                              << " received=" << count
                              << std::endl;
                }

                // packet 仍是客户端完成编码、RTP 封装后的原始数据。
                // MediaServer 不解码、不转码，只把发布者身份和媒体类型交给房间完成选路。
                packet_callback(publisher_uid, publisher_session_id, media_type, std::move(packet));
            },
            nullptr);

        // libdatachannel 触发 onTrack 时仍持有内部 Track 锁，不能在这里通过房间回调
        // 反向调用同一个 PeerConnection::addTrack。等 setRemoteDescription 返回后再通知房间。
    });
    m_remote_offer = std::move(sdp);

    std::cout << "[remote-offer-check]"
          << " meeting=" << m_meeting_id
          << " uid=" << m_uid
          << " signal_id=" << m_signal_id
          << " sdp_bytes=" << m_remote_offer.size()
          << " has_audio=" << (m_remote_offer.find("m=audio") != std::string::npos)
          << " has_video=" << (m_remote_offer.find("m=video") != std::string::npos)
          << " has_ice_ufrag="
          << (m_remote_offer.find("a=ice-ufrag:") != std::string::npos)
          << " has_ice_pwd="
          << (m_remote_offer.find("a=ice-pwd:") != std::string::npos)
          << " has_fingerprint="
          << (m_remote_offer.find("a=fingerprint:") != std::string::npos)
          << std::endl;

    // 先设置客户端 Offer，让 libdatachannel 根据其中的 audio/video m-line 创建接收 Track。
    m_peer_connection->setRemoteDescription(rtc::Description(m_remote_offer, "offer"));

    bool video_track_ready = false;
    bool audio_track_ready = false;
    {
        std::lock_guard<std::mutex> lock(m_track_mutex);
        video_track_ready = static_cast<bool>(m_incoming_video_track);
        audio_track_ready = static_cast<bool>(m_incoming_audio_track);
    }

    // 离开 libdatachannel 和本地 Track 锁后投递就绪通知，避免 addTrack 重入内部锁。
    // 回调只入队；所属 worker 在本次 Offer 处理结束、初始 Answer 创建后再登记发布者。
    if (video_track_ready) {
        m_track_ready_callback(m_uid, m_instance_id, "video");
    }
    if (audio_track_ready) {
        m_track_ready_callback(m_uid, m_instance_id, "audio");
    }

    // 关闭自动协商后，需要显式生成本地 Answer。当前 Answer 只回应客户端原有的发布 Track；
    // MediaServer 新增的消费 Track 会保留在 PeerConnection 中，等待后续服务端 Offer 再协商。
    m_peer_connection->setLocalDescription();

    bool create_offer = false;
    {
        std::lock_guard<std::mutex> lock(m_negotiation_mutex);
        m_initial_answer_created = true;
        if (m_negotiation_pending) {
            m_negotiation_pending = false;
            m_waiting_remote_answer = true;
            create_offer = true;
        }
    }

    if (create_offer) {
        // 消费 Track 可能在处理客户端初始 Offer 时已经准备完成。
        // 必须先生成并发送初始 Answer，再在稳定状态下生成包含消费 Track 的新 Offer。
        m_peer_connection->setLocalDescription();
    }
}

void MediaSession::SetRemoteAnswer(std::string sdp)
{
    std::cout << "[remote-answer-received]"
              << " meeting=" << m_meeting_id
              << " uid=" << m_uid
              << " signal_id=" << m_signal_id
              << " sdp_bytes=" << sdp.size()
              << " signaling_state=" << m_peer_connection->signalingState()
              << std::endl;

    // 该 Answer 对应 MediaServer 主动发出的 Offer。设置后，新消费 Track 才真正完成协商，
    // DTLS/SRTP 连接建立后 Track 会进入 Open，已有 RTP 转发代码即可开始写包。
    m_peer_connection->setRemoteDescription(rtc::Description(std::move(sdp), "answer"));

    std::cout << "[remote-answer-applied]"
              << " meeting=" << m_meeting_id
              << " uid=" << m_uid
              << " signal_id=" << m_signal_id
              << " signaling_state=" << m_peer_connection->signalingState()
              << std::endl;

    bool create_next_offer = false;
    {
        std::lock_guard<std::mutex> lock(m_negotiation_mutex);
        m_waiting_remote_answer = false;
        if (m_negotiation_pending) {
            // 等待 Answer 期间如果又有成员加入，只合并成下一轮协商，不制造并行 Offer。
            m_negotiation_pending = false;
            m_waiting_remote_answer = true;
            create_next_offer = true;
        }
    }

    if (create_next_offer) {
        m_peer_connection->setLocalDescription();
    }
}

void MediaSession::AddRemoteCandidate(std::string candidate, std::string mid)
{
    m_peer_connection->addRemoteCandidate(rtc::Candidate(candidate, mid));
}

void MediaSession::AddOutgoingTrack(int publisher_uid,
                                    std::uint64_t publisher_session_id,
                                    const std::string& media_type,
                                    std::uint32_t ssrc)
{
    std::lock_guard<std::mutex> lock(m_track_mutex);
    auto& outgoing_tracks = media_type == "video"
                                ? m_outgoing_video_tracks
                                : m_outgoing_audio_tracks;
    if (outgoing_tracks.find(publisher_uid) != outgoing_tracks.end()) {
        return;
    }

    // 同一用户重新入会时会创建新的 Track；SSRC 让 MID 保持唯一，末尾 uid 仍供客户端识别发布者。
    const std::string mid = media_type + "-" + std::to_string(ssrc) + "-" +
                            std::to_string(publisher_uid);
    std::shared_ptr<rtc::Track> track;
    if (media_type == "video") {
        rtc::Description::Video video(mid, rtc::Description::Direction::SendOnly);
        video.addH264Codec(96);
        video.addSSRC(ssrc, mid, "syncRTC", mid);
        track = m_peer_connection->addTrack(video);
    } else {
        rtc::Description::Audio audio(mid, rtc::Description::Direction::SendOnly);
        audio.addOpusCodec(111);
        audio.addSSRC(ssrc, mid, "syncRTC", mid);
        track = m_peer_connection->addTrack(audio);
    }

    // RR 可能晚于退会，回调不能延长会话寿命，也不能借用同 UID 的新发布者。
    track->setMediaHandler(std::make_shared<syncrtc::MediaRttHandler>(
        "syncRTC-media-server",
        [weak_session = weak_from_this(), publisher_uid, publisher_session_id, media_type](double rtt_ms) {
            if (const auto session = weak_session.lock()) {
                session->ReportMediaRtt(publisher_uid, publisher_session_id, media_type, rtt_ms);
            }
        }));

    // publisher_uid 表示这条消费 Track 属于哪位发布者；同一接收者会为每位其他成员
    // 分别保存一对 audio/video Track，后续客户端才能按 MID 区分不同参会者。
    outgoing_tracks.emplace(publisher_uid, OutgoingTrack{std::move(track), ssrc, publisher_session_id});
}

void MediaSession::ReportMediaRtt(int publisher_uid, std::uint64_t publisher_session_id,
                                  const std::string& media_type, double rtt_ms)
{
    if (!std::isfinite(rtt_ms) || rtt_ms < 0) return;

    MediaSignalResponse response;
    {
        // 各下行 Track 共用这一条连接，最多每秒上报一次，不累加不同流的 RTT。
        std::lock_guard<std::mutex> lock(m_quality_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (m_quality_sequence != 0 && now - m_last_quality_at < std::chrono::seconds(1)) {
            return;
        }
        m_last_quality_at = now;
        response.sample_sequence = ++m_quality_sequence;
    }
    response.signal_id = m_signal_id;
    response.meeting_id = m_meeting_id;
    response.uid = m_uid;
    response.signal_type = "quality";
    response.rtt_ms = rtt_ms;
    response.publisher_uid = publisher_uid;
    response.publisher_session_id = publisher_session_id;
    response.media_type = media_type;
    m_signal_callback(m_instance_id, std::move(response));
}

void MediaSession::RemoveOutgoingTracks(int publisher_uid)
{
    std::lock_guard<std::mutex> lock(m_track_mutex);
    m_outgoing_video_tracks.erase(publisher_uid);
    m_outgoing_audio_tracks.erase(publisher_uid);
}

void MediaSession::RequestRenegotiation()
{
    {
        std::lock_guard<std::mutex> lock(m_negotiation_mutex);
        // 记录重新协商入口状态，确认请求是否到达以及被哪个条件拦截。
        std::cout << "[renegotiation-request]"
                  << " meeting=" << m_meeting_id
                  << " uid=" << m_uid
                  << " initial_answer_created=" << m_initial_answer_created
                  << " waiting_remote_answer=" << m_waiting_remote_answer
                  << " negotiation_pending=" << m_negotiation_pending
                  << " signaling_state=" << m_peer_connection->signalingState()
                  << std::endl;

        if (!m_initial_answer_created || m_waiting_remote_answer) {
            // 初次 Answer 尚未生成，或者上一份服务端 Offer 仍在等待客户端 Answer 时，
            // 只记录“还需要再协商”。这样连续入会不会让同一 PeerConnection 同时存在多个 Offer。
            m_negotiation_pending = true;
            return;
        }
        m_waiting_remote_answer = true;
    }

    // PeerConnection 当前处于 Stable 状态，setLocalDescription() 会创建新的本地 Offer。
    // onLocalDescription 回调会沿用初次协商的 signal_id，经 UDS 交给 RealtimeServer 转发。
    m_peer_connection->setLocalDescription();
}

void MediaSession::ForwardRtp(int publisher_uid,
                              std::uint64_t publisher_session_id,
                              const std::string& media_type,
                              const rtc::binary& packet)
{
    OutgoingTrack outgoing_track;
    {
        std::lock_guard<std::mutex> lock(m_track_mutex);
        const auto& outgoing_tracks = media_type == "video"
                                          ? m_outgoing_video_tracks
                                          : m_outgoing_audio_tracks;
        const auto track_it = outgoing_tracks.find(publisher_uid);
        if (track_it == outgoing_tracks.end()) {
            static std::atomic<std::uint64_t> dropped{0};
            const std::uint64_t count = ++dropped;
            if (count == 1 || count % 300 == 0) {
                std::cout << "[rtp-forward-skip]"
                          << " reason=no-outgoing-track"
                          << " meeting=" << m_meeting_id
                          << " publisher=" << publisher_uid
                          << " subscriber=" << m_uid
                          << " media=" << media_type
                          << " dropped=" << count
                          << std::endl;
            }
            return;
        }
        // 房间校验后到达这里之前，发布者可能已离会重入，UID 对应的 Track 也可能已替换。
        // 必须在同一把锁内核对来源身份并取得 Track/SSRC 快照，旧包不能借用新会话的发送路径。
        if (track_it->second.publisher_session_id != publisher_session_id) {
            return;
        }
        outgoing_track = track_it->second;
    }

    // 快照取得后只使用这条旧或当前 Track，不再按 UID 查找；离会不能撤回已开始的发送，
    // 但即使随后发生重入，也不会把这个包改写成新会话的 SSRC 或送入它的 Track。
    // 新增消费 Track 在完成后续 Offer/Answer 前不会 Open，此时跳过发送即可。
    // 协商完成后，相同的转发路径会直接开始写 RTP，无需再修改房间转发逻辑。
    if (!outgoing_track.track->isOpen()) {
        static std::atomic<std::uint64_t> dropped{0};
        const std::uint64_t count = ++dropped;
        if (count == 1 || count % 300 == 0) {
            std::cout << "[rtp-forward-skip]"
                      << " reason=outgoing-track-not-open"
                      << " meeting=" << m_meeting_id
                      << " publisher=" << publisher_uid
                      << " subscriber=" << m_uid
                      << " media=" << media_type
                      << " dropped=" << count
                      << std::endl;
        }
        return;
    }

    rtc::binary forwarded_packet = packet;
    auto* rtp_header = reinterpret_cast<rtc::RtpHeader*>(forwarded_packet.data());
    // 多个客户端目前使用相同的采集端 SSRC。转发前改成房间为发布者分配的 SSRC，
    // 使接收端 SDP 中声明的 SSRC 与实际收到的 RTP 保持一致；序列号、时间戳和负载原样保留。
    rtp_header->setSsrc(outgoing_track.ssrc);

    // 判断 数据是否正常转发至同一会议中的其他成员
    std::cout << "[rtp-out]"
          << " meeting=" << m_meeting_id
          << " publisher=" << publisher_uid
          << " subscriber=" << m_uid
          << " media=" << media_type
          << " out_ssrc=" << outgoing_track.ssrc
          << " bytes=" << forwarded_packet.size()
          << std::endl;

    outgoing_track.track->send(std::move(forwarded_packet));
}
