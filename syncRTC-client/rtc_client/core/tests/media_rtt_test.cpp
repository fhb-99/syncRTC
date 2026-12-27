#include "MediaRttHandler.h"

#include <QtTest>

#include <chrono>
#include <cmath>

class MediaRttTest : public QObject
{
    Q_OBJECT

private slots:
    void receiverDelayIsSubtracted()
    {
        using namespace std::chrono_literals;

        syncrtc::MediaRttState state;
        const auto sentAt = syncrtc::MediaRttState::Clock::time_point{} + 1s;
        state.RecordSenderReport(0x12345678, sentAt);

        const auto sample = state.ConsumeReceiverReport(
            0x12345678, static_cast<std::uint32_t>(0.2 * 65536.0), sentAt + 270ms);
        QVERIFY(sample.has_value());
        QVERIFY(std::abs(*sample - 70.0) < 0.1);
    }

    void reportWaitDoesNotChangeRtt()
    {
        using namespace std::chrono_literals;

        syncrtc::MediaRttState state;
        const auto sentAt = syncrtc::MediaRttState::Clock::time_point{} + 1s;
        state.RecordSenderReport(0x22345678, sentAt);

        const auto sample = state.ConsumeReceiverReport(
            0x22345678, static_cast<std::uint32_t>(0.3 * 65536.0), sentAt + 370ms);
        QVERIFY(sample.has_value());
        QVERIFY(std::abs(*sample - 70.0) < 0.1);
    }

    void unknownDuplicateAndExpiredReportsAreRejected()
    {
        using namespace std::chrono_literals;

        syncrtc::MediaRttState state;
        const auto sentAt = syncrtc::MediaRttState::Clock::time_point{} + 1s;
        QVERIFY(!state.ConsumeReceiverReport(0x33333333, 0, sentAt + 50ms).has_value());

        state.RecordSenderReport(0, sentAt);
        QVERIFY(!state.ConsumeReceiverReport(0, 0, sentAt + 50ms).has_value());

        state.RecordSenderReport(0x11111111, sentAt);
        QVERIFY(!state.ConsumeReceiverReport(0x11111111, 65536, sentAt + 50ms).has_value());

        state.RecordSenderReport(0x44444444, sentAt);
        QVERIFY(state.ConsumeReceiverReport(0x44444444, 0, sentAt + 50ms).has_value());
        QVERIFY(!state.ConsumeReceiverReport(0x44444444, 0, sentAt + 60ms).has_value());

        state.RecordSenderReport(0x55555555, sentAt);
        QVERIFY(!state.ConsumeReceiverReport(0x55555555, 0, sentAt + 11s).has_value());
    }

    void senderReportAndReceiverReportProduceSample()
    {
        std::optional<double> result;
        syncrtc::MediaRttHandler sender("sender",
            [&result](double rttMs) { result = rttMs; });
        syncrtc::MediaRttHandler receiver("receiver");

        auto rtp = rtc::make_message(sizeof(rtc::RtpHeader) + 4, rtc::Message::Binary);
        auto *header = reinterpret_cast<rtc::RtpHeader *>(rtp->data());
        header->preparePacket();
        header->setPayloadType(96);
        header->setSeqNumber(1);
        header->setTimestamp(9000);
        header->setSsrc(123456);

        rtc::message_ptr senderReport;
        rtc::message_vector outgoing{rtp};
        sender.outgoing(outgoing, [&senderReport](rtc::message_ptr message) {
            senderReport = std::move(message);
        });
        QVERIFY(senderReport);

        rtc::message_ptr receiverReport;
        rtc::message_vector incomingSr{senderReport};
        receiver.incoming(incomingSr, [&receiverReport](rtc::message_ptr message) {
            receiverReport = std::move(message);
        });
        QVERIFY(receiverReport);

        auto *rr = reinterpret_cast<rtc::RtcpRr *>(receiverReport->data());
        auto *block = rr->getReportBlock(0);
        QVERIFY(block);
        block->setSSRC(123457);
        rtc::message_vector foreignRr{receiverReport};
        sender.incoming(foreignRr, [](rtc::message_ptr) {});
        QVERIFY(!result.has_value());

        block->setSSRC(123456);
        rtc::message_vector incomingRr{receiverReport};
        sender.incoming(incomingRr, [](rtc::message_ptr) {});
        QVERIFY(result.has_value());
        QVERIFY(*result >= 0.0);
        QVERIFY(*result < 100.0);

        result.reset();
        rtc::message_vector duplicateRr{receiverReport};
        sender.incoming(duplicateRr, [](rtc::message_ptr) {});
        QVERIFY(!result.has_value());
    }
};

QTEST_APPLESS_MAIN(MediaRttTest)

#include "media_rtt_test.moc"
