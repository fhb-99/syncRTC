#pragma once

#include <rtc/rtc.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace syncrtc {

// 保存本连接已经发出的 SR。RR 只能消费同一 Track 实例中的记录，
// 因此连接重建后旧报告不会被误算到新会话。
class MediaRttState
{
public:
    using Clock = std::chrono::steady_clock;

    void RecordSenderReport(std::uint32_t lsr, Clock::time_point sent_at);
    std::optional<double> ConsumeReceiverReport(std::uint32_t lsr,
                                                std::uint32_t dlsr,
                                                Clock::time_point received_at);

private:
    struct SenderReportRecord
    {
        std::uint32_t lsr;
        Clock::time_point sent_at;
    };

    static constexpr std::size_t MaxSenderReportRecords = 8;
    static constexpr std::chrono::seconds MaxReportAge{10};

    std::deque<SenderReportRecord> m_records;
};

// 为一条媒体 Track 补充最小的 SR/RR 往返测量。
// RTP 仍由既有处理链传递，本类只周期发送 SR、回复 RR 并产出 RTT 样本。
class MediaRttHandler final : public rtc::MediaHandler
{
public:
    using SampleCallback = std::function<void(double rtt_ms)>;

    MediaRttHandler(std::string cname,
                    SampleCallback sample_callback = {});

    void incoming(rtc::message_vector& messages,
                  const rtc::message_callback& send) override;
    void outgoing(rtc::message_vector& messages,
                  const rtc::message_callback& send) override;

private:
    static std::uint64_t CurrentNtpTime();

    rtc::message_ptr BuildSenderReport(std::uint32_t rtp_timestamp,
                                       std::uint64_t ntp_timestamp) const;
    void HandleControlPacket(const rtc::message_ptr& message,
                             std::optional<double>& rtt_sample);

    std::string m_cname;
    SampleCallback m_sampleCallback;
    rtc::RtcpReceivingSession m_receivingSession;
    std::mutex m_mutex;
    MediaRttState m_rttState;
    std::uint32_t m_senderSsrc = 0;
    std::uint32_t m_packetCount = 0;
    std::uint32_t m_payloadOctets = 0;
    MediaRttState::Clock::time_point m_lastSenderReportAt{};
};

} // namespace syncrtc
