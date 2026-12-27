#pragma once

#include <cstdint>
#include <string>

// RealtimeServer 转给 MediaServer 的媒体信令上下文。
struct MediaSignalRequest
{
    // RealtimeServer 生成的协商关联标识，MediaServer 返回结果时必须原样带回。
    std::uint64_t signal_id = 0;
    std::uint64_t meeting_id = 0;
    int uid = 0;
    std::string signal_type;
    std::string sdp;
    std::string candidate;
    std::string mid;
};

// MediaServer 后续返回给 RealtimeServer 的媒体信令结果。
struct MediaSignalResponse
{
    std::uint64_t signal_id = 0;
    std::uint64_t meeting_id = 0;
    int uid = 0;
    std::string signal_type;
    std::string sdp;
    std::string candidate;
    std::string mid;
    // quality 只携带当前客户端与 MediaServer 连接上的一条 RTT 样本。
    double rtt_ms = -1.0;
    int publisher_uid = 0;
    // 仅供房间队列检查发布者是否已换代，不发送给客户端。
    std::uint64_t publisher_session_id = 0;
    std::string media_type;
    std::uint64_t sample_sequence = 0;
};
