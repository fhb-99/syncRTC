#include "../mediadiagnostics.h"
#include "avsyncscheduler.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QDebug>
#include <QIODevice>
#include <QMediaDevices>

#include <algorithm>
#include <array>
#include <utility>

namespace {
constexpr int AudioSampleRate = 48000;
constexpr int AudioBytesPerSecond = AudioSampleRate * int(sizeof(qint16));
constexpr int AudioPrebufferBytes = AudioBytesPerSecond * 40 / 1000;
constexpr int AudioDeviceBufferBytes = AudioBytesPerSecond * 60 / 1000;
constexpr int MaxPendingAudioBytes = AudioBytesPerSecond * 120 / 1000;
constexpr qint64 AudioMissingUs = 200000;
constexpr qint64 EarlyUs = 10000, LateUs = 100000;
constexpr qint64 CooldownUs = 1000000, MaxCorrectionUs = 2000000;
constexpr std::size_t MaxVideoFrames = 3, HistorySize = 16;

qint64 mediaDurationUs(qint64 ticks)
{
    // 先做整除，避免长会话中直接乘以一百万导致溢出。
    return (ticks / 9) * 100 + (ticks % 9) * 100 / 9;
}

qint64 timestampDelta(quint32 current, quint32 previous)
{
    const quint32 delta = current - previous;
    return delta <= 0x7fffffffU ? qint64(delta) : qint64(delta) - (1LL << 32);
}
}

AvSyncScheduler::AvSyncScheduler(QObject *parent)
    : AvSyncScheduler({}, {}, parent)
{
    m_updateTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_updateTimer, &QTimer::timeout, this, &AvSyncScheduler::tick);
    m_updateTimer.start(5);
}

AvSyncScheduler::AvSyncScheduler(std::function<qint64()> now,
                                 std::function<AudioSample()> audio, QObject *parent)
    : QObject(parent), m_nowUs(std::move(now)), m_audio(std::move(audio))
{
    m_localClock.start();
}

AvSyncScheduler::~AvSyncScheduler()
{
    if (m_audioSink) m_audioSink->reset();
}

qint64 AvSyncScheduler::nowUs() const
{
    return m_nowUs ? m_nowUs() : m_localClock.nsecsElapsed() / 1000;
}

AvSyncScheduler::Snapshot AvSyncScheduler::snapshot() const
{
    Snapshot result = m_stats;
    result.queueDepth = qint64(m_pendingVideoFrames.size());
    result.historyDepth = qint64(m_offsets.size());
    result.pendingAudioBytes = m_pendingAudio.size();
    return result;
}

void AvSyncScheduler::setAudioWriter(std::function<qint64()> bytesFree,
                                      std::function<qint64(const char *, qint64)> write)
{
    m_bytesFree = std::move(bytesFree);
    m_write = std::move(write);
}

void AvSyncScheduler::discardAudio(qint64 bytes, bool trim)
{
    // 音频只按完整 S16 采样点回收，不因视频恢复操作丢音频。
    // 短写可能停在采样点中间，此时下一个字节必须保留以补完该采样。
    const qint64 prefix = (m_stats.audioWrittenBytes - m_writtenBaseBytes) % 2;
    bytes = std::min<qint64>(bytes, m_pendingAudio.size() - prefix);
    if (bytes <= 0) return;
    bytes -= bytes % 2;
    m_pendingAudio.remove(prefix, bytes);
    m_stats.audioDroppedBytes += bytes;
    if (trim) m_stats.audioTrimmedBytes += bytes;
    mediaCount("sync", objectName(), trim ? "pcm_trimmed_bytes" : "pcm_dropped_bytes", bytes);
}

void AvSyncScheduler::resetAudioOrigin()
{
    m_dropBaseBytes = m_stats.audioDroppedBytes;
    m_writtenBaseBytes = m_stats.audioWrittenBytes;
    m_audioGaps.clear();
    m_writtenGapUs = m_playedGapUs = m_startupGapUs = 0;
    m_device.firstPcmUs = m_device.lastPcmUs = -1;
    m_audioPressureUs = m_audioTrimUs = -1;
}

void AvSyncScheduler::resetAudio()
{
    // 仅在音轨关闭或换代时清理旧语音，视频恢复绝不清空 PCM。
    if (m_audioSink) m_audioSink->reset();
    m_audioOutput = nullptr;
    m_audioSink.reset();
    m_stats.audioDroppedBytes += m_pendingAudio.size();
    m_pendingAudio.clear();
    resetAudioOrigin();
    m_device = {};
    m_retryDeviceUs = 0;
    updateClock(nowUs(), m_device);
}

void AvSyncScheduler::queueAudioPcm(const QByteArray &pcmData, quint32 rtpTimestamp)
{
    if (pcmData.isEmpty()) return;
    const qint64 now = nowUs();
    if (m_device.firstPcmUs < 0) {
        m_device.firstPcmUs = now;
        m_device.firstRtp = rtpTimestamp;
    }
    if (m_device.lastPcmUs >= 0 && now - m_device.lastPcmUs >= AudioMissingUs) {
        discardAudio(m_pendingAudio.size());
        m_audioPressureUs = -1;
    }
    m_device.lastPcmUs = now;
    mediaCount("sync", objectName(), "audio_pcm");
    // 48kHz 单声道 S16，保持 40ms 预缓冲、60ms 设备缓冲、120ms 待写上限。
    const qint64 kept = std::min<qint64>(pcmData.size(), MaxPendingAudioBytes);
    m_stats.audioDroppedBytes += pcmData.size() - kept;
    m_pendingAudio.append(pcmData.last(kept));
    if (m_pendingAudio.size() > MaxPendingAudioBytes)
        discardAudio(m_pendingAudio.size() - MaxPendingAudioBytes);

    if (!m_device.prebuffered && now >= m_retryDeviceUs
        && m_pendingAudio.size() >= AudioPrebufferBytes) {
        if (m_write && m_bytesFree) {
            m_device.prebuffered = true;
            m_device.error = false;
        } else if (!m_audio && !m_audioSink) {
            startAudioPlayback();
            if (!m_audioOutput) {
                m_retryDeviceUs = now + CooldownUs;
                discardAudio(m_pendingAudio.size());
            }
        }
    }
    writePendingAudio();
}

void AvSyncScheduler::startAudioPlayback()
{
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    QAudioFormat format;
    format.setSampleRate(AudioSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    if (!device.isNull() && device.isFormatSupported(format)) {
        m_audioSink = std::make_unique<QAudioSink>(device, format);
        m_audioSink->setBufferSize(AudioDeviceBufferBytes);
        m_audioOutput = m_audioSink->start();
    }
    m_device.error = !m_audioOutput;
    m_device.prebuffered = bool(m_audioOutput);
    if (!m_audioOutput) {
        mediaCount("sync", objectName(), "audio_start_failed");
        m_audioSink.reset();
    }
}

void AvSyncScheduler::writePendingAudio()
{
    if (!m_device.prebuffered || m_pendingAudio.isEmpty()) return;
    const bool external = m_write && m_bytesFree;
    if (!external && (!m_audioSink || !m_audioOutput || m_audioSink->state() == QAudio::StoppedState
        || m_audioSink->state() == QAudio::SuspendedState)) return;
    constexpr qint64 bytesPerMs = AudioBytesPerSecond / 1000;
    // QAudioSink 实际容量可能不同于 setBufferSize 的请求值。只对尚未写入的 PCM 操作。
    const qint64 capacity = external ? AudioDeviceBufferBytes : m_audioSink->bufferSize();
    const qint64 free = external ? m_bytesFree() : m_audioSink->bytesFree();
    const qint64 occupied = std::max<qint64>(0, capacity - free);
    const qint64 total = occupied + m_pendingAudio.size();
    const qint64 now = nowUs();
    if (total > 80 * bytesPerMs) {
        // 断流后集中补包：保留最新可播放片段，不再把整个 120ms 硬上限当作目标缓冲。
        const qint64 keep = std::max<qint64>(15 * bytesPerMs, 55 * bytesPerMs - occupied);
        discardAudio(m_pendingAudio.size() - keep, true);
        m_audioPressureUs = -1;
    } else if (total > 55 * bytesPerMs) {
        if (m_audioPressureUs < 0) m_audioPressureUs = now;
        // 仅在持续积压时缓慢追赶。短时抖动以及正常 40ms 前瞻不会触发裁剪。
        if (now - m_audioPressureUs >= 200000 && now - m_audioTrimUs >= 20000) {
            discardAudio(std::min<qint64>(bytesPerMs, total - 55 * bytesPerMs), true);
            m_audioTrimUs = now;
        }
    } else if (total <= 40 * bytesPerMs) {
        m_audioPressureUs = -1;
    }
    // 实际设备给出超大缓冲时也只预写约 60ms，保留调整积压的余地。
    const qint64 count = std::min<qint64>({free, AudioDeviceBufferBytes - occupied,
                                           m_pendingAudio.size()});
    if (count <= 0) return;
    const qint64 written = external ? m_write(m_pendingAudio.constData(), count)
                                    : m_audioOutput->write(m_pendingAudio.constData(), count);
    if (written < 0 || written > count) {
        // 设备错误时保留未写数据，等待 tick 在所属线程释放设备并限频重开。
        mediaCount("sync", objectName(), "pcm_write_error");
        m_device.error = true;
        m_device.prebuffered = false;
        m_retryDeviceUs = now + CooldownUs;
    } else if (written > 0) {
        if (written < count) mediaCount("sync", objectName(), "pcm_short_write");
        m_pendingAudio.remove(0, written);
        // 缺口后的首个写入字节对应声卡内容分段起点。等待实际播放越过此处再补偿，
        // 避免把仅进入设备缓冲的未来样本当作已经消费。
        const qint64 gap = (m_stats.audioDroppedBytes - m_dropBaseBytes) * 1000000 / AudioBytesPerSecond;
        if (gap != m_writtenGapUs) {
            m_writtenGapUs = gap;
            if (m_audioGaps.size() >= 64) m_audioGaps.pop_front();
            m_audioGaps.push_back({m_stats.audioWrittenBytes - m_writtenBaseBytes, gap});
        }
        m_stats.audioWrittenBytes += written;
    }
}

AvSyncScheduler::AudioSample AvSyncScheduler::audioSample() const
{
    if (m_audio) {
        auto sample = m_audio();
        if (m_write && m_device.error) sample.error = true;
        return sample;
    }
    AudioSample sample = m_device;
    if (m_audioSink) {
        sample.processedUs = m_audioSink->processedUSecs();
        sample.active = m_audioSink->state() == QAudio::ActiveState;
        sample.error = sample.error || m_audioSink->error() != QAudio::NoError;
    }
    return sample;
}

void AvSyncScheduler::updateClock(qint64 now, const AudioSample &audio)
{
    if (!m_audioGaps.empty() && audio.processedUs > 0) {
        const qint64 playedBytes = audio.processedUs * AudioBytesPerSecond / 1000000;
        while (!m_audioGaps.empty() && playedBytes > m_audioGaps.front().startBytes) {
            m_playedGapUs = m_audioGaps.front().gapUs;
            m_audioGaps.pop_front();
        }
    }
    const qint64 elapsed = m_lastTickUs < 0 ? 0 : now - m_lastTickUs;
    const qint64 predicted = m_lastTickUs < 0 ? now : m_stats.masterUs + elapsed;
    m_lastTickUs = now;
    const bool recent = audio.lastPcmUs >= 0 && now - audio.lastPcmUs < AudioMissingUs;
    const bool playable = audio.active && !audio.error && audio.prebuffered && recent
                          && audio.processedUs >= 0;
    const qint64 progress = m_previousProcessedUs < 0 ? 0 : audio.processedUs - m_previousProcessedUs;
    const char *failure = nullptr;
    if (!playable) {
        failure = audio.error ? "device_error" : !recent ? "pcm_missing" : "inactive";
    } else if (progress < 0 || progress > elapsed + 100000) {
        failure = progress < 0 ? "clock_backwards" : "clock_jump";
    } else {
        if (progress > 0) m_stats.lastAudioProgressUs = now;
        if (m_rateStartUs < 0) {
            m_rateStartUs = now;
            m_rateStartProcessedUs = audio.processedUs;
        }
        const qint64 period = now - m_rateStartUs;
        const qint64 processed = audio.processedUs - m_rateStartProcessedUs;
        if (m_stats.usingAudio && now - m_stats.lastAudioProgressUs >= AudioMissingUs) {
            failure = "clock_stalled";
        } else if (period >= (m_stats.usingAudio ? 200000 : 80000)) {
            // 按窗口检查速率，避免把声卡分块更新误判为停顿。
            if (processed < period * 3 / 4 || processed > period * 5 / 4)
                failure = "clock_rate";
            else if (!m_stats.usingAudio) {
                m_stats.usingAudio = true;
                m_audioOffsetUs = predicted - audio.processedUs;
                // 只有首次稳定启播且有可信首段 PCM 时，逐步对齐已实际发生的预缓冲。
                // 恢复或重开设备使用连续原点，不重复叠加启动相位。
                if (!m_stats.clockSwitches && audio.firstPcmUs >= 0
                    && now - audio.firstPcmUs < 500000 && m_video.firstArrivalUs >= 0) {
                    // 声卡的 processedUSecs 不含被跳过的样本。以实际已消费片段
                    // 外推启播相位，避免把设备打开时积压后已裁掉的 PCM 变成视频等待。
                    m_startupGapUs = m_playedGapUs;
                    const qint64 buffered = now - audio.firstPcmUs - audio.processedUs
                                            - m_startupGapUs;
                    if (buffered > 0 && buffered <= 60000) {
                        m_startupPhaseUs = buffered;
                        m_audioOffsetUs -= buffered;
                    }
                }
                m_stats.clockReason = QStringLiteral("audio_stable");
                ++m_stats.clockSwitches;
                mediaCount("sync", objectName(), "to_audio");
            }
            m_rateStartUs = now;
            m_rateStartProcessedUs = audio.processedUs;
        }
    }
    m_previousProcessedUs = playable ? audio.processedUs : -1;
    if (failure) {
        m_rateStartUs = -1;
        if (m_stats.usingAudio) {
            m_stats.usingAudio = false;
            m_stats.clockReason = QString::fromLatin1(failure);
            ++m_stats.clockSwitches;
            mediaCount("sync", objectName(), failure);
        }
    }
    if (m_stats.usingAudio && m_stats.clockSwitches == 1 && m_startupPhaseUs > 0
        && audio.firstPcmUs >= 0 && now - audio.firstPcmUs < 500000
        && m_playedGapUs > m_startupGapUs) {
        const qint64 refund = std::min(m_startupPhaseUs, m_playedGapUs - m_startupGapUs);
        m_audioOffsetUs += refund;
        m_startupPhaseUs -= refund;
        m_startupGapUs = m_playedGapUs;
    }
    // 时钟切换只补偿原点。声卡按块上报时限制单次校时幅度，短暂停顿不累积到视频映射。
    qint64 adjustment = 0;
    if (m_stats.usingAudio) {
        const qint64 error = audio.processedUs + m_audioOffsetUs - predicted;
        const qint64 limit = std::min<qint64>(elapsed / 4, 5000);
        adjustment = std::clamp(error, -limit, limit);
    }
    m_stats.masterUs = predicted + adjustment;
}

void AvSyncScheduler::resetVideo(quint64 generation)
{
    if (generation <= m_stats.generation) return;
    m_pendingVideoFrames.clear();
    m_offsets.clear();
    m_video = {};
    m_stats.generation = generation;
    m_rateBuckets = {};
    m_startupPhaseUs = m_driftUs = m_unsubmitted = 0;
    m_windowUs = m_previousWindowUs = m_firstUnsubmittedUs = -1;
    m_stats.ratePpm = m_stats.rateOffsetUs = m_rateAnchorUs = m_rateAnchorOffsetUs = 0;
    m_stats.lastArrivalUs = m_stats.lastSubmitUs = -1;
    m_stats.lastFrameId = m_stats.lastMediaUs = m_stats.lastRecoveryUs = -1;
    m_stats.lastRtp = 0;
    m_stats.degraded = m_stats.recovering = false;
    m_stats.earlyFrames = m_stats.lateFrames = 0;
    m_stats.rawDifferenceUs = m_stats.differenceUs = m_stats.correctionUs = 0;
    m_stats.latestRawDifferenceUs = m_stats.latestDifferenceUs = 0;
    m_stats.state = QStringLiteral("Initializing");
    m_stats.reason = QStringLiteral("new_track");
    m_lastCorrectionUs = m_observationStartUs = m_lastCheckedId = m_lastFaultUs = -1;
    m_goodOutputs = m_failedRecoveries = 0;
    mediaCount("sync", objectName(), "track_reset");
}

bool AvSyncScheduler::advanceVideo(quint32 rtp, qint64 now)
{
    if (m_video.firstArrivalUs < 0) {
        m_video.firstArrivalUs = now;
        m_video.firstRtp = m_video.lastRtp = rtp;
        m_video.originUs = m_stats.masterUs;
        return true;
    }
    const qint64 elapsed = now - m_stats.lastArrivalUs;
    qint64 delta = timestampDelta(rtp, m_video.lastRtp);
    // 逐帧累加有符号的相邻增量。极长静默超过半周期时，按真实经过时间解开整周歧义。
    constexpr qint64 cycle = 1LL << 32;
    if (elapsed >= mediaDurationUs(cycle / 2)) {
        const qint64 expected = elapsed / 100 * 9;
        delta += (expected - delta + cycle / 2) / cycle * cycle;
    }
    if (delta == 0) {
        mediaCount("sync", objectName(), "duplicate");
        return false;
    }
    const qint64 interval = mediaDurationUs(delta);
    if (delta < 0 || interval > elapsed + MaxCorrectionUs) {
        // 单次逆序、大跳均先隔离。只有另一条时间线连续推进，才允许接管原来的映射。
        const qint64 candidateStep = timestampDelta(rtp, m_video.candidateRtp);
        const qint64 gap = now - m_video.candidateUs;
        if (m_video.candidates && candidateStep == 0) return false;
        if (m_video.candidates && candidateStep > 0 && gap > 0
            && qAbs(mediaDurationUs(candidateStep) - gap) <= std::max<qint64>(50000, gap / 2))
            ++m_video.candidates;
        else {
            m_video.candidates = 1;
            m_video.candidateAtZero = rtp == 0;
        }
        m_video.candidateRtp = rtp;
        m_video.candidateUs = now;
        // 连续的旧包也可能保持正常帧距。命中近期时间线时不能仅凭三帧接管，
        // 需要回零、新轨、明显断流或足够长的独立推进证据。
        const bool replay = std::find(m_video.recentRtp.begin(), m_video.recentRtp.end(), rtp)
                            != m_video.recentRtp.end();
        // 距上次合法到达较久并不能证明重启。正在追近旧高水位的短批次继续隔离。
        const bool uncertain = delta < 0 && (replay || !m_video.candidateAtZero);
        if (m_video.candidates < 3 || (uncertain && (m_video.candidates < 8
            || (replay && elapsed < 500000) || interval > -100000))) {
            mediaCount("sync", objectName(), delta < 0 ? "out_of_order" : "forward_jump");
            return false;
        }
        const qint64 next = m_video.baseMediaUs + mediaDurationUs(m_video.ticks)
                            + std::max<qint64>(1, elapsed);
        m_stats.queueDropped += qint64(m_pendingVideoFrames.size());
        m_pendingVideoFrames.clear();
        m_video = {};
        m_video.baseMediaUs = next;
        m_rateBuckets = {};
        m_startupPhaseUs = m_driftUs = m_unsubmitted = 0;
        m_windowUs = m_previousWindowUs = m_firstUnsubmittedUs = -1;
        m_stats.ratePpm = m_stats.rateOffsetUs = m_rateAnchorUs = m_rateAnchorOffsetUs = 0;
        m_video.originUs = m_stats.masterUs;
        m_video.firstArrivalUs = now;
        m_video.firstRtp = rtp;
        m_offsets.clear();
        m_stats.correctionUs = 0;
        m_stats.degraded = false;
        m_stats.earlyFrames = m_stats.lateFrames = 0;
        m_stats.reason = delta < 0 ? QStringLiteral("rtp_restart") : QStringLiteral("rtp_jump");
        m_stats.recovering = true;
        m_stats.lastRecoveryUs = now;
        m_recoveryFrameId = m_stats.queued + 1;
        m_lastCorrectionUs = -1;
        m_goodOutputs = m_failedRecoveries = 0;
        ++m_stats.timestampResets;
        mediaCount("sync", objectName(), delta < 0 ? "rtp_restart" : "rtp_jump");
    } else {
        m_video.ticks += delta;
        m_video.candidates = 0;
        m_video.intervalUs = std::clamp<qint64>(interval, 1000, 1000000);
    }
    m_video.lastRtp = rtp;
    return true;
}

void AvSyncScheduler::queueVideoFrame(const QVideoFrame &frame, quint32 rtp)
{
    queueVideoFrameForGeneration(frame, rtp, m_stats.generation);
}

void AvSyncScheduler::queueVideoFrameForGeneration(const QVideoFrame &frame, quint32 rtp,
                                                   quint64 generation)
{
    if (generation != m_stats.generation || !frame.isValid()) {
        ++m_stats.rejected;
        return;
    }
    const qint64 now = nowUs();
    updateClock(now, audioSample());
    if (!advanceVideo(rtp, now)) {
        ++m_stats.rejected;
        return;
    }
    mediaCount("sync", objectName(), "queued");
    mediaValue("sync", objectName(), "last_rtp", rtp);
    if (m_video.recentRtp.size() >= 256) m_video.recentRtp.pop_front();
    m_video.recentRtp.push_back(rtp);
    m_stats.lastArrivalUs = now;
    const qint64 elapsed = mediaDurationUs(m_video.ticks);
    const qint64 presentation = m_video.originUs + elapsed;
    m_stats.latestRawDifferenceUs = presentation - m_stats.masterUs;
    trackDrift(now, m_stats.latestRawDifferenceUs, elapsed);
    m_stats.latestDifferenceUs = m_stats.latestRawDifferenceUs + m_stats.rateOffsetUs
                                 + m_stats.correctionUs;
    // 独立活性证据不会因趋势窗口跳变或清空而消失，只有提交或换代才重置。
    if (m_unsubmitted++ == 0) {
        m_firstUnsubmittedUs = now;
        m_maxInputOffsetUs = m_minInputOffsetUs = m_stats.latestDifferenceUs;
    } else {
        m_maxInputOffsetUs = std::max(m_maxInputOffsetUs, m_stats.latestDifferenceUs);
        m_minInputOffsetUs = std::min(m_minInputOffsetUs, m_stats.latestDifferenceUs);
    }
    observe(now, m_stats.latestDifferenceUs);

    // 如果队列中仅剩一张可提交帧且其他全在未来，保留它并淘汰一张未来帧。
    if (m_pendingVideoFrames.size() >= MaxVideoFrames) {
        const auto first = m_pendingVideoFrames.begin();
        const qint64 due = m_stats.masterUs + EarlyUs - m_stats.correctionUs;
        const bool keepFirst = first->presentationUs <= due
            && first->presentationUs >= due - LateUs - EarlyUs
            && (first + 1)->presentationUs > due;
        m_pendingVideoFrames.erase(first + (keepFirst ? 1 : 0));
        ++m_stats.queueDropped;
        mediaCount("sync", objectName(), "queue_dropped");
    }
    m_pendingVideoFrames.push_back({frame, rtp, ++m_stats.queued, m_video.baseMediaUs + elapsed,
                                    now, presentation + m_stats.rateOffsetUs, m_stats.rateOffsetUs});
}

void AvSyncScheduler::trackDrift(qint64 now, qint64 raw, qint64 mediaUs)
{
    // 速率映射与相位独立。按上一个窗口估计的 ppm 换算 RTP 增量，
    // 切换斜率时保留当前映射位置，不把长时间晶振频差累加到相位补偿预算。
    const qint64 distance = mediaUs - m_rateAnchorUs;
    m_stats.rateOffsetUs = m_rateAnchorOffsetUs
        - (distance / 1000000) * m_stats.ratePpm
        - (distance % 1000000) * m_stats.ratePpm / 1000000;
    if (m_windowUs < 0) m_windowUs = now;
    // 先比较窗内各秒的均值。随机抖动可被平均，跨多个延迟平台的窗口不能提供
    // 频差依据，即便相邻两个混合窗口整体均值偶然十分接近。
    const qint64 age = now - m_windowUs;
    auto &bucket = m_rateBuckets[std::min<qint64>(age / 1000000, 4)];
    bucket.sum += raw;
    ++bucket.count;
    if (age < 5000000) return;
    qint64 sum = 0, samples = 0, low = 0, high = 0;
    // 原始入队偏移不受视频修正量影响。即使正在保活，也必须允许重新判断频率。
    bool trusted = true;
    for (const auto &part : m_rateBuckets) {
        if (!part.count) {
            trusted = false;
            continue;
        }
        const qint64 average = part.sum / part.count;
        low = samples ? std::min(low, average) : average;
        high = samples ? std::max(high, average) : average;
        sum += part.sum;
        samples += part.count;
    }
    m_rateBuckets = {};
    m_windowUs = now;
    if (!trusted || samples < 10 || high - low > 30000) {
        // 不跨越被拒绝的窗口比较。失去持续证据时逐步回到标称速率，保持当前位置连续。
        m_rateAnchorUs = mediaUs;
        m_rateAnchorOffsetUs = m_stats.rateOffsetUs;
        m_stats.ratePpm /= 2;
        m_previousWindowUs = -1;
        mediaCount("sync", objectName(), "rate_window_rejected");
        return;
    }
    const qint64 mean = sum / samples;
    if (m_previousWindowUs >= 0) {
        const qint64 period = now - m_previousWindowUs;
        const qint64 limit = std::min<qint64>(period / 2000, 3000);
        const qint64 slope = mean - m_previousMeanUs;
        if (qAbs(slope) <= limit) {
            // 双窗均值估计相对频差，四分之一权重低通。阶跃与大抖动不用于调频。
            const qint64 measured = slope * 1000000 / period;
            m_rateAnchorUs = mediaUs;
            m_rateAnchorOffsetUs = m_stats.rateOffsetUs;
            m_stats.ratePpm = std::clamp<qint64>((3 * m_stats.ratePpm + measured) / 4, -500, 500);
            // 连续两个可信窗都已回到原始时间轴，而累计频差却超过迟到容限：
            // 旧斜率在错误平台上积分过久。清除错误的频率原点及抵消它的相位，
            // 保留实际 RTP 顺序和主时钟，不让相位上限把后续视频锁在保活状态。
            if (qAbs(mean - m_startupPhaseUs) <= 30000
                && qAbs(m_previousMeanUs - m_startupPhaseUs) <= 30000
                && qAbs(m_stats.rateOffsetUs) > LateUs) {
                m_rateAnchorOffsetUs = m_stats.rateOffsetUs = 0;
                m_stats.correctionUs = m_driftUs = 0;
                m_stats.queueDropped += qint64(m_pendingVideoFrames.size());
                m_pendingVideoFrames.clear();
                m_offsets.clear();
                m_stats.lateFrames = m_stats.earlyFrames = 0;
                m_unsubmitted = 0;
                m_stats.reason = QStringLiteral("rate_origin_restored");
                m_stats.state = QStringLiteral("Recovering");
                m_stats.recovering = true;
                m_stats.degraded = false;
                m_stats.lastRecoveryUs = now;
                m_recoveryFrameId = m_stats.queued + 1;
                m_goodOutputs = 0;
                ++m_stats.resyncs;
                mediaCount("sync", objectName(), "rate_origin_restored");
            }
            // 只修正滤波过程留下的小相位误差，累计预算 30ms，每窗至多 3ms。
            const qint64 error = mean + m_stats.rateOffsetUs + m_stats.correctionUs - m_startupPhaseUs;
            if (qAbs(error) > 1000 && qAbs(error) <= 30000) {
                const qint64 step = std::clamp(-error, -limit, limit);
                const qint64 next = std::clamp<qint64>(m_driftUs + step, -30000, 30000);
                m_stats.correctionUs = std::clamp(m_stats.correctionUs + next - m_driftUs,
                                                   -MaxCorrectionUs, MaxCorrectionUs);
                m_driftUs = next;
            }
        }
    }
    m_previousWindowUs = now;
    m_previousMeanUs = mean;
}

void AvSyncScheduler::observe(qint64 now, qint64 offset)
{
    // 每个通过时间戳校验的帧只记一次入队偏移，定时器反复等待不会改变趋势。
    // 新的持续偏移不能与上一个稳定平台混算。小幅跨阈值仍保留窗口。
    if (!m_offsets.empty() && qAbs(offset - m_offsets.back().offsetUs) > 80000)
        m_offsets.clear();
    const bool late = offset < -LateUs;
    const bool early = offset > EarlyUs;
    if ((!late && !early) || (late && !m_stats.lateFrames) || (early && !m_stats.earlyFrames)) {
        // 连续越界数与活性窗口分开。入队时正常的帧可能在下个 tick 才过期。
        m_observationStartUs = now;
    }
    m_stats.lateFrames = late ? m_stats.lateFrames + 1 : 0;
    m_stats.earlyFrames = early ? m_stats.earlyFrames + 1 : 0;
    if (m_offsets.size() == HistorySize) m_offsets.pop_front();
    m_offsets.push_back({now, offset});
    if (!m_stats.recovering && (m_stats.lateFrames >= 3 || m_stats.earlyFrames >= 3))
        m_stats.state = QStringLiteral("Observing");
}

bool AvSyncScheduler::recover(qint64 now, const PendingVideoFrame &latest)
{
    if (m_lastCheckedId == latest.id) return false;
    m_lastCheckedId = latest.id;
    const auto n = m_offsets.size();
    const qint64 sinceOutput = now - (m_stats.lastSubmitUs < 0 ? m_video.firstArrivalUs
                                                               : m_stats.lastSubmitUs);
    const bool frozen = sinceOutput >= std::max<qint64>(500000, m_video.intervalUs * 3)
        && m_unsubmitted >= 3 && now - m_firstUnsubmittedUs >= 100000;
    const qint64 span = m_offsets.back().atUs - m_offsets.front().atUs;
    const qint64 raw = latest.presentationUs - m_stats.masterUs;
    const qint64 difference = raw + m_stats.correctionUs;
    if ((!frozen && (n < 3 || span < 50000)) || now - latest.arrivalUs > LateUs
        || (difference <= EarlyUs && difference >= -LateUs)) return false;

    // 比较前后半窗的中位数，剔除少量离群点。真正正在追赶的帧不改时间轴。
    std::array<qint64, HistorySize> offsets{};
    for (std::size_t i = 0; i < n; ++i) offsets[i] = m_offsets[i].offsetUs;
    const auto mid = offsets.begin() + n / 2;
    const auto end = offsets.begin() + n;
    std::sort(offsets.begin(), mid);
    std::sort(mid, end);
    const qint64 trend = mid[(n - n / 2) / 2] - offsets[n / 4];
    std::sort(offsets.begin(), end);
    const qint64 median = offsets[n / 2];
    const bool stable = n >= 3 && span >= 50000 && offsets[n - 1 - n / 5] - offsets[n / 5] <= 40000 && qAbs(trend) <= 20000;
    const bool catchingUp = difference < 0 ? trend > 20000 : trend < -20000;
    const bool early = difference > EarlyUs;
    const qint64 observed = now - m_observationStartUs;
    const bool reverting = qAbs(m_stats.correctionUs - m_driftUs) >= 30000
        && (m_stats.earlyFrames >= 3 || m_stats.lateFrames >= 3)
        && qAbs(m_stats.latestRawDifferenceUs + m_stats.rateOffsetUs + m_driftUs - m_startupPhaseUs) <= 30000
        && qAbs(median) >= 30000;
    const bool cooled = m_lastCorrectionUs < 0 || now - m_lastCorrectionUs >= CooldownUs;
    const bool due = observed >= (early ? 230000 : 150000)
                     && (early ? m_stats.earlyFrames : m_stats.lateFrames) >= 3;
    if (catchingUp && sinceOutput < 1000000) return false;
    if (!reverting && !frozen && (!stable || !due || (early && median < 60000))) return false;
    if (!frozen && qAbs(difference - median) > 40000) return false;

    if (m_stats.recovering && now - m_stats.lastRecoveryUs >= 500000) {
        ++m_stats.recoveryFailures;
        ++m_failedRecoveries;
        m_stats.recovering = false;
        mediaCount("sync", objectName(), "recovery_failed");
    }
    // 有稳定音频也无法用独立的 RTP 起点证明采集同步，只能显式降级恢复画面。
    // 普通恢复使用绝对、有界的修正量。冷却中仅允许撤回旧补偿或保活提交最新帧。
    qint64 target = m_stats.correctionUs - median;
    if (reverting) {
        target = m_driftUs;
    } else if (frozen && (!stable || qAbs(difference - median) > 40000)) {
        // 交替抖动时如存在可同时满足提前和迟到门限的映射，选择容许范围中点。
        const qint64 lower = -LateUs - m_minInputOffsetUs;
        const qint64 upper = EarlyUs - m_maxInputOffsetUs;
        target = lower <= upper ? m_stats.correctionUs + (lower + upper) / 2 : -raw;
    }
    const bool bounded = qAbs(target) <= MaxCorrectionUs;
    const bool retry = m_failedRecoveries < 3
        || (stable && observed >= 300000 && now - m_lastCorrectionUs >= 2 * CooldownUs);
    if (reverting || (cooled && bounded && (stable || frozen) && retry)) {
        m_stats.correctionUs = target;
        if (!reverting) m_lastCorrectionUs = now;
        m_stats.reason = reverting ? QStringLiteral("delay_cleared")
            : !stable ? QStringLiteral("unstable_freeze")
            : early ? QStringLiteral("persistent_early") : QStringLiteral("persistent_late");
        m_stats.degraded = (m_stats.usingAudio && !reverting) || !stable;
        ++m_stats.resyncs;
        mediaCount("sync", objectName(), "resync");
    } else if (frozen) {
        m_stats.degraded = true;
        m_stats.reason = QStringLiteral("bounded_fallback");
        if (m_lastFaultUs < 0 || now - m_lastFaultUs >= CooldownUs) {
            m_lastFaultUs = now;
            mediaCount("sync", objectName(), "sync_fault");
        }
    } else {
        return false;
    }
    if (frozen) {
        ++m_stats.freezeRecoveries;
        mediaCount("sync", objectName(), "freeze_recovery");
    }
    m_stats.state = QStringLiteral("Recovering");
    m_stats.recovering = true;
    m_stats.lastRecoveryUs = now;
    m_recoveryFrameId = latest.id;
    m_goodOutputs = 0;
    m_offsets.clear();
    m_stats.lateFrames = m_stats.earlyFrames = 0;
    mediaValue("sync", objectName(), "recovery_raw_us", raw - latest.rateOffsetUs);
    mediaValue("sync", objectName(), "recovery_offset_us", m_stats.correctionUs);
    mediaValue("sync", objectName(), "recovery_difference_us", raw + m_stats.correctionUs);
    mediaCount("sync", objectName(), qPrintable(m_stats.reason));
    return true;
}

void AvSyncScheduler::tick()
{
    const qint64 now = nowUs();
    writePendingAudio();
    const auto audio = audioSample();
    updateClock(now, audio);
    if (m_audioSink && (m_audioSink->state() == QAudio::StoppedState || m_device.error
        || m_audioSink->error() == QAudio::FatalError || m_audioSink->error() == QAudio::IOError)) {
        // 设备移除后旧的 QIODevice 不再可用。后续 PCM 到达时有间隔地重新打开。
        m_audioOutput = nullptr;
        m_audioSink->reset();
        m_audioSink.reset();
        // 重开设备的 processedUSecs 重新从零计数，旧缓冲与缺口不能借用新设备原点。
        m_stats.audioDroppedBytes += m_pendingAudio.size();
        m_pendingAudio.clear();
        resetAudioOrigin();
        m_device.prebuffered = false;
        m_device.error = true;
        m_retryDeviceUs = now + CooldownUs;
    }
    report(now, audio);
    if (m_pendingVideoFrames.empty()) return;

    // 先扫描整个队列。优先最新可提交帧，未来帧保留；一次 tick 最多发一个信号。
    const auto difference = [this](const PendingVideoFrame &frame) {
        return frame.presentationUs + m_stats.correctionUs - m_stats.masterUs;
    };
    int chosen = -1;
    const int count = int(m_pendingVideoFrames.size());
    for (int i = 0; i < count; ++i) {
        const qint64 offset = difference(m_pendingVideoFrames[i]);
        if (offset >= -LateUs && offset <= EarlyUs) chosen = i;
    }
    // 在丢掉最后一帧或等待前都检查活性；同一帧不会触发多次恢复。
    if (chosen < 0 && recover(now, m_pendingVideoFrames.back())) chosen = count - 1;
    const auto &candidate = m_pendingVideoFrames[chosen < 0 ? count - 1 : chosen];
    m_stats.rawDifferenceUs = candidate.presentationUs - candidate.rateOffsetUs - m_stats.masterUs;
    m_stats.differenceUs = difference(candidate);
    int late = 0, skipped = 0;
    while (!m_pendingVideoFrames.empty()) {
        const bool expired = difference(m_pendingVideoFrames.front()) < -LateUs;
        if (chosen == 0 || (chosen < 0 && !expired)) break;
        if (expired) ++late;
        else ++skipped;
        m_pendingVideoFrames.pop_front();
        --chosen;
    }
    if (late) {
        m_stats.lateDropped += late;
        mediaCount("sync", objectName(), "late_dropped", late);
    }
    if (skipped) {
        m_stats.catchUpDropped += skipped;
        mediaCount("sync", objectName(), "catch_up_dropped", skipped);
    }
    if (m_pendingVideoFrames.empty()) return;
    if (chosen < 0) {
        ++m_stats.waitTicks;
        mediaCount("sync", objectName(), "early_wait_ticks");
        return;
    }
    auto frame = std::move(m_pendingVideoFrames.front());
    m_pendingVideoFrames.pop_front();
    m_unsubmitted = 0;
    m_stats.lastSubmitUs = now;
    m_stats.lastRtp = frame.rtp;
    m_stats.lastMediaUs = frame.mediaUs;
    m_stats.lastFrameId = frame.id;
    ++m_stats.submitted;
    if (m_stats.recovering && frame.id > m_recoveryFrameId && ++m_goodOutputs >= 3) {
        m_stats.recovering = false;
        ++m_stats.recoverySuccesses;
        m_failedRecoveries = 0;
        mediaCount("sync", objectName(), "recovery_success");
    }
    if (!m_stats.recovering) m_stats.state = QStringLiteral("Normal");
    mediaCount("sync", objectName(), "rendered");
    // 先出队并更新快照。下游可能同步关闭接收对象，发信号后不能再访问成员。
    emit videoFrameReady(frame.frame);
}

void AvSyncScheduler::report(qint64 now, const AudioSample &audio)
{
    if (m_lastReportUs >= 0 && now - m_lastReportUs < 250000) return;
    m_lastReportUs = now;
    const auto stream = objectName();
    mediaValue("sync", stream, "difference_us", m_stats.differenceUs);
    mediaValue("sync", stream, "raw_difference_us", m_stats.rawDifferenceUs);
    mediaValue("sync", stream, "latest_raw_us", m_stats.latestRawDifferenceUs);
    mediaValue("sync", stream, "latest_difference_us", m_stats.latestDifferenceUs);
    mediaValue("sync", stream, "correction_us", m_stats.correctionUs);
    mediaValue("sync", stream, "drift_us", m_driftUs);
    mediaValue("sync", stream, "rate_ppm", m_stats.ratePpm);
    mediaValue("sync", stream, "rate_offset_us", m_stats.rateOffsetUs);
    mediaValue("sync", stream, "video_time_us", m_stats.masterUs + m_stats.differenceUs);
    mediaValue("sync", stream, "master_clock_us", m_stats.masterUs);
    mediaValue("sync", stream, "uses_audio_clock", m_stats.usingAudio);
    mediaValue("sync", stream, "audio_processed_us", audio.processedUs);
    mediaValue("sync", stream, "pcm_pending_bytes", m_pendingAudio.size());
    mediaValue("sync", stream, "pcm_written_gap_us", m_writtenGapUs);
    mediaValue("sync", stream, "pcm_played_gap_us", m_playedGapUs);
    mediaValue("sync", stream, "startup_phase_us", m_startupPhaseUs);
    mediaValue("sync", stream, "pcm_written_bytes", m_stats.audioWrittenBytes);
    mediaValue("sync", stream, "pcm_dropped_total_bytes", m_stats.audioDroppedBytes);
    mediaValue("sync", stream, "pcm_trimmed_total_bytes", m_stats.audioTrimmedBytes);
    mediaValue("sync", stream, "audio_state", m_audioSink ? int(m_audioSink->state()) : -1);
    mediaValue("sync", stream, "audio_first_rtp", audio.firstRtp);
    mediaValue("sync", stream, "audio_first_pcm_us", audio.firstPcmUs);
    mediaValue("sync", stream, "audio_last_progress_us", m_stats.lastAudioProgressUs);
    mediaValue("sync", stream, "first_rtp", m_video.firstRtp);
    mediaValue("sync", stream, "generation", m_stats.generation);
    mediaValue("sync", stream, "queue_depth", m_pendingVideoFrames.size());
    mediaValue("sync", stream, "late_frames", m_stats.lateFrames);
    mediaValue("sync", stream, "early_frames", m_stats.earlyFrames);
    mediaValue("sync", stream, "anomaly_us", m_stats.lateFrames || m_stats.earlyFrames
               ? now - m_observationStartUs : 0);
    mediaValue("sync", stream, "last_submit_age_us",
               m_stats.lastSubmitUs < 0 ? -1 : now - m_stats.lastSubmitUs);
    mediaValue("sync", stream, "degraded", m_stats.degraded);
    mediaValue("sync", stream, "capture_sync_known", 0);
    mediaValue("sync", stream, "recovering", m_stats.recovering);
    mediaValue("sync", stream, "observing", m_stats.state == QStringLiteral("Observing"));
}
