#include "MediaRttHandler.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

#include <algorithm>
#include <limits>
#include <utility>

namespace syncrtc {
namespace {

constexpr std::uint64_t UnixToNtpSeconds = 2208988800ULL;
constexpr std::uint64_t FractionScale = 1ULL << 32U;
constexpr double DlsrScale = 65536.0;
constexpr auto SenderReportInterval = std::chrono::seconds(1);

} // namespace

void MediaRttState::RecordSenderReport(std::uint32_t lsr, Clock::time_point sent_at)
{
    // RR 中 LSR 为零表示接收方还没有收到 SR。
    if (lsr == 0) {
        return;
    }
    while (!m_records.empty() && sent_at - m_records.front().sent_at > MaxReportAge) {
        m_records.pop_front();
    }
    if (m_records.size() == MaxSenderReportRecords) {
        m_records.pop_front();
    }
    m_records.push_back(SenderReportRecord{lsr, sent_at});
}

std::optional<double> MediaRttState::ConsumeReceiverReport(
    std::uint32_t lsr,
    std::uint32_t dlsr,
    Clock::time_point received_at)
{
    while (!m_records.empty() && received_at - m_records.front().sent_at > MaxReportAge) {
        m_records.pop_front();
    }

    const auto record = std::find_if(m_records.begin(), m_records.end(),
        [lsr](const SenderReportRecord& item) { return item.lsr == lsr; });
    if (record == m_records.end()) {
        return std::nullopt;
    }

    const double elapsed_ms = std::chrono::duration<double, std::milli>(
                                  received_at - record->sent_at).count();
    const double receiver_delay_ms = static_cast<double>(dlsr) * 1000.0 / DlsrScale;
    m_records.erase(record);
    if (elapsed_ms < receiver_delay_ms) {
        return std::nullopt;
    }
    return elapsed_ms - receiver_delay_ms;
}

MediaRttHandler::MediaRttHandler(std::string cname,
                                 SampleCallback sample_callback)
    : m_cname(std::move(cname)),
      m_sampleCallback(std::move(sample_callback))
{
}

void MediaRttHandler::incoming(rtc::message_vector& messages,
                               const rtc::message_callback& send)
{
    std::optional<double> rtt_sample;
    for (const rtc::message_ptr& message : messages) {
        if (message && message->type == rtc::Message::Control) {
            HandleControlPacket(message, rtt_sample);
        }
    }

    // 复用 libdatachannel 已有的序号统计生成 RR。本类在它消费控制包前读取
    // LSR/DLSR 计算 RTT，但不把尚未实现的丢包统计伪造成零。
    m_receivingSession.incoming(messages, send);

    if (rtt_sample && m_sampleCallback) {
        m_sampleCallback(*rtt_sample);
    }
}

void MediaRttHandler::outgoing(rtc::message_vector& messages,
                               const rtc::message_callback& send)
{
    std::uint32_t latest_timestamp = 0;
    bool has_rtp = false;
    for (const rtc::message_ptr& message : messages) {
        if (!message || message->type == rtc::Message::Control ||
            message->size() < sizeof(rtc::RtpHeader)) {
            continue;
        }

        const auto* header = reinterpret_cast<const rtc::RtpHeader*>(message->data());
        if (header->version() != 2) {
            continue;
        }

        has_rtp = true;
        latest_timestamp = header->timestamp();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_senderSsrc = header->ssrc();
        ++m_packetCount;
        const std::size_t header_size = header->getSize();
        if (message->size() >= header_size) {
            m_payloadOctets += static_cast<std::uint32_t>(message->size() - header_size);
        }
    }

    const auto now = MediaRttState::Clock::now();
    rtc::message_ptr sender_report;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!has_rtp || (m_lastSenderReportAt != MediaRttState::Clock::time_point{} &&
                         now - m_lastSenderReportAt < SenderReportInterval)) {
            return;
        }

        const std::uint64_t ntp_timestamp = CurrentNtpTime();
        sender_report = BuildSenderReport(latest_timestamp, ntp_timestamp);
        m_rttState.RecordSenderReport(
            static_cast<std::uint32_t>(ntp_timestamp >> 16U), now);
        m_lastSenderReportAt = now;
    }
    send(std::move(sender_report));
}

std::uint64_t MediaRttHandler::CurrentNtpTime()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now);
    const auto remainder = now - seconds;
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(remainder);
    const std::uint64_t ntp_seconds = static_cast<std::uint64_t>(seconds.count()) +
                                      UnixToNtpSeconds;
    const std::uint64_t ntp_fraction =
        static_cast<std::uint64_t>(nanoseconds.count()) * FractionScale / 1000000000ULL;
    return (ntp_seconds << 32U) | ntp_fraction;
}

rtc::message_ptr MediaRttHandler::BuildSenderReport(std::uint32_t rtp_timestamp,
                                                    std::uint64_t ntp_timestamp) const
{
    const auto cname_length = static_cast<std::uint8_t>(
        std::min<std::size_t>(m_cname.size(), std::numeric_limits<std::uint8_t>::max()));
    const auto sr_size = rtc::RtcpSr::Size(0);
    auto message = rtc::make_message(
        sr_size + rtc::RtcpSdes::Size({{cname_length}}), rtc::Message::Control);

    auto* sender_report = reinterpret_cast<rtc::RtcpSr*>(message->data());
    sender_report->setNtpTimestamp(ntp_timestamp);
    sender_report->setRtpTimestamp(rtp_timestamp);
    sender_report->setPacketCount(m_packetCount);
    sender_report->setOctetCount(m_payloadOctets);
    sender_report->preparePacket(m_senderSsrc, 0);

    auto* sdes = reinterpret_cast<rtc::RtcpSdes*>(message->data() + sr_size);
    auto* chunk = sdes->getChunk(0);
    chunk->setSSRC(m_senderSsrc);
    auto* item = chunk->getItem(0);
    item->type = 1;
    item->setText(m_cname.substr(0, cname_length));
    sdes->preparePacket(1);
    return message;
}

void MediaRttHandler::HandleControlPacket(const rtc::message_ptr& message,
                                          std::optional<double>& rtt_sample)
{
    std::size_t offset = 0;
    while (offset + sizeof(rtc::RtcpHeader) <= message->size()) {
        const auto* header = reinterpret_cast<const rtc::RtcpHeader*>(message->data() + offset);
        const std::size_t packet_size = header->lengthInBytes();
        if (header->version() != 2 || packet_size < sizeof(rtc::RtcpHeader) ||
            offset + packet_size > message->size()) {
            return;
        }

        if (header->payloadType() == 201 &&
            packet_size >= rtc::RtcpRr::SizeWithReportBlocks(header->reportCount())) {
            const auto* receiver_report = reinterpret_cast<const rtc::RtcpRr*>(header);
            const auto received_at = MediaRttState::Clock::now();
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::uint8_t index = 0; index < header->reportCount(); ++index) {
                const rtc::RtcpReportBlock* block = receiver_report->getReportBlock(index);
                if (!block || block->getSSRC() != m_senderSsrc) {
                    continue;
                }
                // libdatachannel 0.24.5 的 getNTPOfSR() 在 32 位内左移会丢失高位。
                // 直接按网络字节序读取 RR 的 32 位 LSR，兼容不同平台的库版本。
                const auto sample = m_rttState.ConsumeReceiverReport(
                    ntohl(block->_lastReport), block->delaySinceSR(), received_at);
                if (sample) {
                    rtt_sample = sample;
                }
            }
        }
        offset += packet_size;
    }
}

} // namespace syncrtc
