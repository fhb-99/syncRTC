#ifndef AVSYNCSCHEDULER_H
#define AVSYNCSCHEDULER_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QVideoFrame>

#include <array>
#include <deque>
#include <functional>
#include <memory>

class QAudioSink;
class QIODevice;

// 每个远端用户独立调度，所有公开方法均在所属 Qt 线程调用，时间统一为单调微秒。
class AvSyncScheduler : public QObject
{
    Q_OBJECT
public:
    struct AudioSample {
        bool active = false, error = false, prebuffered = false;
        qint64 processedUs = 0, lastPcmUs = -1, firstPcmUs = -1;
        quint32 firstRtp = 0;
    };
    struct Snapshot {
        bool usingAudio = false, degraded = false, recovering = false;
        qint64 masterUs = 0, rawDifferenceUs = 0, differenceUs = 0, correctionUs = 0;
        qint64 latestRawDifferenceUs = 0, latestDifferenceUs = 0;
        qint64 ratePpm = 0, rateOffsetUs = 0;
        qint64 lastSubmitUs = -1, lastArrivalUs = -1, lastMediaUs = -1, lastFrameId = -1;
        quint64 generation = 0;
        qint64 queued = 0, submitted = 0, queueDropped = 0, lateDropped = 0;
        qint64 catchUpDropped = 0, rejected = 0, waitTicks = 0, lateFrames = 0, earlyFrames = 0;
        qint64 resyncs = 0, freezeRecoveries = 0, recoverySuccesses = 0, recoveryFailures = 0;
        qint64 clockSwitches = 0, timestampResets = 0, queueDepth = 0, historyDepth = 0;
        qint64 audioDroppedBytes = 0, audioWrittenBytes = 0, audioTrimmedBytes = 0;
        qint64 pendingAudioBytes = 0, lastRecoveryUs = -1, lastAudioProgressUs = -1;
        quint32 lastRtp = 0;
        QString reason, clockReason, state = QStringLiteral("Initializing");
    };

    explicit AvSyncScheduler(QObject *parent = nullptr);
    // 外部驱动时不启动定时器，仍走同一音频健康检查、入队和调度路径。
    AvSyncScheduler(std::function<qint64()> nowUs, std::function<AudioSample()> audio,
                    QObject *parent = nullptr);
    ~AvSyncScheduler() override;

    void queueVideoFrame(const QVideoFrame &frame, quint32 rtpTimestamp);
    void queueVideoFrameForGeneration(const QVideoFrame &frame, quint32 rtpTimestamp,
                                      quint64 generation);
    void queueAudioPcm(const QByteArray &pcmData, quint32 rtpTimestamp);
    // 可替换音频输出设备，仍由同一个 PCM 队列决定预缓冲、写入和积压处理。
    void setAudioWriter(std::function<qint64()> bytesFree,
                        std::function<qint64(const char *, qint64)> write);
    void resetVideo(quint64 generation);
    void resetAudio();
    void tick();
    Snapshot snapshot() const;

signals:
    // 已决定提交，不代表 QVideoSink 或屏幕已经呈现。
    void videoFrameReady(const QVideoFrame &frame);

private:
    struct PendingVideoFrame {
        QVideoFrame frame;
        quint32 rtp;
        qint64 id, mediaUs, arrivalUs, presentationUs, rateOffsetUs;
    };
    struct Observation { qint64 atUs, offsetUs; };
    struct Timeline {
        quint32 lastRtp = 0, firstRtp = 0, candidateRtp = 0;
        qint64 ticks = 0, originUs = 0, baseMediaUs = 0, candidateUs = -1;
        qint64 firstArrivalUs = -1, intervalUs = 33333;
        int candidates = 0;
        bool candidateAtZero = false;
        std::deque<quint32> recentRtp;
    };

    void startAudioPlayback();
    void writePendingAudio();
    void discardAudio(qint64 bytes, bool trim = false);
    qint64 nowUs() const;
    AudioSample audioSample() const;
    void updateClock(qint64 now, const AudioSample &audio);
    bool advanceVideo(quint32 rtp, qint64 now);
    void observe(qint64 now, qint64 offset);
    bool recover(qint64 now, const PendingVideoFrame &latest);
    void report(qint64 now, const AudioSample &audio);

    std::unique_ptr<QAudioSink> m_audioSink;
    QIODevice *m_audioOutput = nullptr;
    QByteArray m_pendingAudio;
    std::deque<PendingVideoFrame> m_pendingVideoFrames;
    std::deque<Observation> m_offsets;
    QElapsedTimer m_localClock;
    QTimer m_updateTimer;
    std::function<qint64()> m_nowUs;
    std::function<AudioSample()> m_audio;
    std::function<qint64()> m_bytesFree;
    std::function<qint64(const char *, qint64)> m_write;
    qint64 m_audioPressureUs = -1, m_audioTrimUs = -1;
    struct AudioGap { qint64 startBytes, gapUs; };
    std::deque<AudioGap> m_audioGaps;
    qint64 m_dropBaseBytes = 0, m_writtenBaseBytes = 0;
    qint64 m_writtenGapUs = 0, m_playedGapUs = 0, m_startupGapUs = 0;
    void resetAudioOrigin();
    AudioSample m_device;
    Snapshot m_stats;
    Timeline m_video;
    qint64 m_lastTickUs = -1, m_previousProcessedUs = -1, m_audioOffsetUs = 0;
    qint64 m_rateStartUs = -1, m_rateStartProcessedUs = 0, m_retryDeviceUs = 0;
    qint64 m_lastReportUs = -1, m_lastCheckedId = -1, m_observationStartUs = -1;
    qint64 m_lastCorrectionUs = -1, m_recoveryFrameId = -1, m_lastFaultUs = -1;
    int m_goodOutputs = 0, m_failedRecoveries = 0;
    qint64 m_firstUnsubmittedUs = -1, m_unsubmitted = 0;
    qint64 m_startupPhaseUs = 0, m_maxInputOffsetUs = 0, m_minInputOffsetUs = 0;
    // 漂移按时间窗估计，不因某一帧的抖动改变播放频率。
    struct OffsetBucket { qint64 sum = 0, count = 0; };
    std::array<OffsetBucket, 5> m_rateBuckets{};
    qint64 m_driftUs = 0, m_windowUs = -1;
    qint64 m_previousMeanUs = 0, m_previousWindowUs = -1;
    qint64 m_rateAnchorUs = 0, m_rateAnchorOffsetUs = 0;
    void trackDrift(qint64 now, qint64 raw, qint64 mediaUs);
};

#endif // AVSYNCSCHEDULER_H
