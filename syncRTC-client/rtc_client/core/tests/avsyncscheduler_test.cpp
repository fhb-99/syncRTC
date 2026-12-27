#include "../src/media/receive/avsyncscheduler.h"

#include "avsyncpcmprobe.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVideoFrameFormat>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <numeric>
#include <random>

namespace {
using Us = qint64;
using Scheduler = AvSyncScheduler;
constexpr Us second = 1000000;
static QString filter;
static int onlySeed = 0;
static int failures = 0;
static int runs = 0;
static QFile results;
static bool selected(QString id) { return filter.isEmpty() || id.startsWith(filter); }
static Us frameTime(Us i, int fps = 30) { return i * second / fps; }
static quint32 rtp(Us us) { return quint32((us * 9 + 50) / 100); }

struct Samples {
    QVector<Us> values;
    void add(Us value) { values.append(value); }
    QJsonValue stats() {
        if (values.isEmpty()) return QJsonValue::Null;
        std::sort(values.begin(), values.end());
        auto p = [this](int n) { return values[(values.size() * n + 99) / 100 - 1]; };
        return QJsonObject{{"mean", std::accumulate(values.begin(), values.end(), 0.) / values.size()},
                           {"p50", p(50)}, {"p95", p(95)}, {"p99", p(99)}, {"max", values.back()},
                           {"min", values.front()}, {"count", values.size()}};
    }
};

// 视频身份来自测试端的原始采集序号，永远不从业务时钟的校正结果反推。
struct Frame {
    Us id, capture, encoded, arrival, decoded, input;
    quint32 timestamp;
    quint64 generation;
};
struct Trial {
    QString id, parameters;
    int seed = 0;
    Us now = 0, audioCapture = -1, latest = -1, lastCapture = -1, last = -1, lastId = -1;
    Us input = 0, output = 0, duplicate = 0, backwards = 0, maxQueue = 0, maxHistory = 0;
    Us onset = -1, arrival = -1, recovered = -1, postCount = 0, postGap = 0, postStart = -1;
    Us over100 = -1, maxOver100 = 0, correctionTravel = 0, previousCorrection = 0;
    Us maxSilentInput = 0, firstSilentInput = -1, maxCorrection = 0, audioTicks = 0;
    quint64 generation = 0;
    Scheduler::AudioSample audio;
    Scheduler scheduler{[this]{ return now; }, [this]{ return audio; }};
    std::deque<Frame> pending;
    Samples added, content, skew, absolute, interval, lag, delivery, physical;
    QStringList errors;
    QJsonArray trace, failureTrace;
    QJsonObject extra;

    explicit Trial(QString name, QString params = {}, int randomSeed = 0)
        : id(name), parameters(params), seed(randomSeed)
    {
        QObject::connect(&scheduler, &Scheduler::videoFrameReady, [&](const QVideoFrame &video) {
            auto it = std::find_if(pending.begin(), pending.end(),
                                   [&](const Frame &f) { return f.id == video.startTime(); });
            check(it != pending.end(), "unknown or evicted frame");
            if (it == pending.end()) return;
            const auto &f = *it;
            check(f.generation == generation, "old generation submitted");
            if (lastCapture >= 0 && f.capture == lastCapture) ++duplicate;
            if (lastCapture >= 0 && f.capture < lastCapture) ++backwards;
            check(f.capture > lastCapture, "duplicate or reversed capture");
            check(now >= f.input && f.input >= f.decoded && f.decoded >= f.arrival
                  && f.arrival >= f.encoded && f.encoded >= f.capture, "non-causal event");
            if (last >= 0) interval.add(now - last);
            if (arrival >= 0 && now >= arrival && f.capture >= onset) {
                if (recovered < 0) recovered = postStart = now;
                else postGap = std::max(postGap, now - last);
                ++postCount;
            }
            last = now;
            lastId = f.id;
            lastCapture = f.capture;
            ++output;
            firstSilentInput = -1;
            added.add(now - f.input);
            content.add(now - f.capture);
            physical.add(f.input - f.capture);
            delivery.add(f.input - f.decoded);
            lag.add(latest - f.capture);
            if (audioCapture >= 0) {
                auto delta = f.capture - audioCapture;
                skew.add(delta);
                absolute.add(qAbs(delta));
                if (qAbs(delta) > 100000) {
                    if (over100 < 0) over100 = now;
                    maxOver100 = std::max(maxOver100, now - over100);
                } else over100 = -1;
            } else over100 = -1;
        });
    }
    void check(bool ok, const QString &reason) {
        if (ok || errors.contains(reason)) return;
        if (errors.isEmpty()) {
            failureTrace = trace;
            extra["firstFailureUs"] = now;
        }
        errors.append(reason);
    }
    void reset() {
        scheduler.resetVideo(++generation);
        lastCapture = latest = -1;
    }
    void put(Us capture, quint32 stamp, Us decoded = -1, int oldGeneration = -1) {
        if (decoded < 0) decoded = now;
        const quint64 gen = oldGeneration < 0 ? generation : quint64(oldGeneration);
        const Us network = std::max(capture, decoded - 1000);
        Frame f{++input, capture, std::min(network, capture + 1000), network, decoded, now, stamp, gen};
        pending.push_back(f);
        if (pending.size() > 16) pending.pop_front();
        if (gen == generation) latest = std::max(latest, capture);
        if (seed) {
            if (trace.size() >= 24) trace.removeFirst();
            trace.append(QJsonArray{now, capture, qint64(stamp), qint64(gen), audio.processedUs, audio.active});
        }
        QVideoFrame video(QVideoFrameFormat(QSize(8, 8), QVideoFrameFormat::Format_YUV420P));
        video.setStartTime(f.id);
        scheduler.queueVideoFrameForGeneration(video, stamp, gen);
        auto s = scheduler.snapshot();
        maxQueue = std::max(maxQueue, s.queueDepth);
        maxHistory = std::max(maxHistory, s.historyDepth);
        check(s.queueDepth >= 0 && s.queueDepth <= 3 && s.historyDepth <= 256, "unbounded queue/history");
        if (firstSilentInput < 0) firstSilentInput = now;
        maxSilentInput = std::max(maxSilentInput, now - firstSilentInput);
    }
    void tick() {
        scheduler.tick();
        const auto s = scheduler.snapshot();
        if (s.usingAudio) ++audioTicks;
        if (s.correctionUs != previousCorrection) {
            correctionTravel += qAbs(s.correctionUs - previousCorrection);
            previousCorrection = s.correctionUs;
            maxCorrection = std::max(maxCorrection, qAbs(s.correctionUs));
        }
        check(s.pendingAudioBytes <= 11520, "unbounded PCM");
    }
    void push(Us time, Us capture, quint32 timestamp) {
        now = time;
        put(capture, timestamp);
        tick();
    }
    void standard(Us time) { push(time, time, rtp(time)); }
    void consume(Us first, Us start, Us played, bool active = true, quint32 origin = 0) {
        audio.firstPcmUs = first;
        audio.firstRtp = origin;
        audio.lastPcmUs = now < first ? -1 : first + (now - first) / 20000 * 20000;
        audio.prebuffered = now >= start;
        audio.active = active && audio.prebuffered;
        audio.processedUs = std::max(0LL, played);
        audioCapture = audio.active ? now - start : -1;
    }
    void finish() {
        const auto s = scheduler.snapshot();
        const double fps = last > postStart && postStart >= 0 ? (postCount - 1) * 1e6 / (last - postStart) : 0.;
        QJsonObject row{{"id", id}, {"params", parameters}, {"seed", seed}, {"input", input}, {"output", output},
            {"lastUs", last}, {"duplicates", duplicate}, {"backwards", backwards}, {"maxQueue", maxQueue},
            {"maxHistory", maxHistory}, {"maxSilentInputUs", maxSilentInput}, {"onsetUs", onset},
            {"firstAffectedArrivalUs", arrival}, {"recoveredUs", recovered}, {"postCount", postCount},
            {"fromOnsetUs", recovered >= 0 ? recovered - onset : -1}, {"fromArrivalUs", recovered >= 0 ? recovered - arrival : -1},
            {"postFps", fps}, {"maxPostGapUs", postGap}, {"intervalUs", interval.stats()}, {"addedUs", added.stats()},
            {"contentUs", content.stats()}, {"deliveryUs", delivery.stats()}, {"inputLatencyUs", physical.stats()},
            {"latestLagUs", lag.stats()}, {"avUs", skew.stats()}, {"absAvUs", absolute.stats()}, {"over100msUs", maxOver100},
            {"ratePpm",s.ratePpm}, {"rateOffsetUs",s.rateOffsetUs}, {"correctionUs", s.correctionUs}, {"correctionTravelUs", correctionTravel}, {"maxCorrectionUs", maxCorrection},
            {"rawUs", s.latestRawDifferenceUs}, {"correctedUs", s.latestDifferenceUs}, {"resyncs", s.resyncs},
            {"recoverySuccesses", s.recoverySuccesses}, {"recoveryFailures", s.recoveryFailures},
            {"freezeRecoveries", s.freezeRecoveries}, {"resets", s.timestampResets}, {"clockSwitches", s.clockSwitches},
            {"audioTicks", audioTicks}, {"queueDropped", s.queueDropped}, {"catchUpDropped", s.catchUpDropped},
            {"lateDropped", s.lateDropped}, {"rejected", s.rejected}, {"ok", errors.isEmpty()}, {"extra", extra},
            {"errors", QJsonArray::fromStringList(errors)}, {"failureTrace", failureTrace}};
        if (results.isOpen()) {
            results.write(QJsonDocument(row).toJson(QJsonDocument::Compact) + '\n');
            results.flush();
        }
        ++runs;
        if (!errors.isEmpty()) {
            ++failures;
            fprintf(stderr, "%s %s seed=%d input=%lld output=%lld at=%lld: %s\n", qPrintable(id), qPrintable(parameters),
                    seed, input, output, now, qPrintable(errors.join(", ")));
        }
    }
};

static QString name(char group, int number) {
    return QStringLiteral("%1%2").arg(QChar::fromLatin1(group)).arg(number, 2, 10, QLatin1Char('0'));
}
static void basic() {
    for (int n = 1; n <= 12; ++n) {
        const auto id = name('A', n);
        if (!selected(id)) continue;
        if (n >= 10) {
            const QList<Us> edges = n == 10 ? QList<Us>{10000} : n == 11 ? QList<Us>{-100000}
                                                          : QList<Us>{9999, 10001, -99999, -100001};
            for (const auto offset : edges) {
                Trial t(id, QString::number(offset));
                // 固定 RTP 间隔为 200ms，调整本地时刻获得单微秒精度，采集始终早于到达。
                t.push(50000, 0, 0);
                t.push(250000 - offset, 200000, 18000);
                const bool due = offset <= 10000 && offset >= -100000;
                t.check(t.output == (due ? 2 : 1), "threshold");
                t.check(t.scheduler.snapshot().queueDepth == (offset > 10000 ? 1 : 0), "boundary queue");
                t.finish();
            }
            continue;
        }
        const int rates[]{30, 25, 15, 10, 5};
        Trial t(id);
        Us capture = 0;
        for (int i = 0; i < 240; ++i) {
            const int fps = n == 6 ? QList<int>{30,15,10,30}[i / 60] : rates[n <= 5 ? n - 1 : 0];
            t.now = capture;
            if (n == 8) t.consume(0, 20000, t.now - 20000);
            t.put(capture, rtp(capture));
            t.tick();
            const auto next = capture + frameTime(i + 1, fps) - frameTime(i, fps);
            for (t.now += 5000; t.now < next; t.now += 5000) {
                if (n == 8) t.consume(0, 20000, t.now - 20000);
                t.tick();
            }
            capture = next;
        }
        t.check(t.output == t.input && t.scheduler.snapshot().resyncs == 0, "normal continuity");
        t.check(t.last >= t.lastCapture && t.last - t.lastCapture <= 25000, "compressed or delayed playback");
        if (n == 8) t.check(t.audioTicks > 50 && t.maxOver100 == 0, "healthy audio unused");
        else t.check(t.audioTicks == 0, "phantom audio");
        t.finish();
    }
}

static void backlog() {
    for (int n = 1; n <= 12; ++n) {
        const auto id = name('B', n);
        if (!selected(id)) continue;
        for (int count : n == 10 ? QList<int>{10,30,100} : QList<int>{30}) {
            Trial t(id, QString::number(count));
            t.push(200000, 0, 0);
            t.now = 1200000;
            if (n <= 4 || n == 9) {
                Us delay = n == 1 ? 120000 : n == 2 ? 200000 : n == 3 ? 500000 : 250000;
                t.put(second - delay, rtp(second - delay));
                t.tick();
                if (n == 4) t.push(1233333, 783333, rtp(783333));
                t.check(t.output == 1, "isolated late frame replayed");
                t.push(1266666, 1066666, rtp(1066666));
                t.check(t.output == 2 && t.scheduler.snapshot().resyncs == 0, "isolated delay changed mapping");
            } else if (n <= 8) {
                const QList<QList<int>> offsets{{-200,-100,-10},{-180,-8,50},{20,50,100},{-240,-200,-150}};
                for (int ms : offsets[n-5]) t.put(second + ms*1000, rtp(second + ms*1000));
                t.tick();
                if (n == 5 || n == 6) t.check(t.lastCapture == (n == 5 ? 990000 : 992000), "wrong catch-up frame");
                else t.check(t.output == 1, "all stale or future");
                if (n == 6 || n == 7) {
                    t.check(t.scheduler.snapshot().queueDepth == (n == 6 ? 1 : 3), "future discarded");
                    t.now += 50000;
                    t.tick();
                    t.check(t.lastCapture == 1050000, "future frame missing");
                }
            } else if (n == 12) {
                t.put(second, 90000);
                t.tick();
                t.push(1201000, 950000, 85500);
                t.check(t.output == 2, "old frame accepted");
            } else {
                for (int i=1; i<=count; ++i) {
                    Us cap = second * i / count;
                    t.put(cap, rtp(cap), n == 11 ? cap + 10000 : t.now);
                }
                t.tick();
                t.check(t.lastCapture == second && t.output == 2, "backlog not discarded");
            }
            t.finish();
        }
    }
}

struct Event { Us capture, input, decoded; quint32 stamp; };
static void order(QVector<Event> &events) {
    std::stable_sort(events.begin(), events.end(), [](const auto &a, const auto &b) { return a.input < b.input; });
}
static void play(Trial &t, QVector<Event> &events) {
    order(events);
    Us nextTick = 0;
    for (const auto &e : events) {
        while (nextTick < e.input) {
            t.now = nextTick;
            t.tick();
            nextTick += 5000;
        }
        t.now = e.input;
        t.put(e.capture, e.stamp, e.decoded);
    }
    for (int i=0; i<8; ++i) { t.now = nextTick; t.tick(); nextTick += 5000; }
}
static void sustained() {
    for (int n = 1; n <= 15; ++n) {
        auto id = name('C', n);
        if (!selected(id)) continue;
        for (int before : n == 14 ? QList<int>{1,150,1800} : QList<int>{1}) {
            Trial t(id, QStringLiteral("before=%1").arg(before));
            QVector<Event> events;
            t.onset = frameTime(before);
            const Us fixed[]{0,250000,120000,150000,250000,500000,1000000};
            for (int i=0; i<before+450; ++i) {
                const int x = i-before;
                const Us cap = n == 1 && i ? 20000+(i-1)*33000LL : frameTime(i);
                Us d = n<=6 ? fixed[n] : 250000;
                if (n==7) d += (i%3-1)*10000;
                if (n==8) d = std::min(300000, x*2500);
                if (n==9) d = std::max(0, 300000-x*2500);
                if (n==10) d = std::min(1000000, 100000+x*5000);
                if (n==11) d = std::min(500000, (x/24+1)*50000);
                if (n==15) d = 100000 + x%3-1;
                if (x<0) d = 0;
                if (x==0) { t.onset = cap; t.arrival = cap+d; }
                events.append({cap,cap+d,cap+d,rtp(cap)});
            }
            if (n==12 || n==13) {
                for (auto e:events) {
                    t.push(e.input,e.capture,e.stamp);
                    if (n==13) { t.now+=5000; t.tick(); }
                    t.check(t.scheduler.snapshot().queueDepth == 0, "undrained singleton");
                }
            } else play(t,events);
            if (n <= 7 || n == 12 || n == 13 || n == 14) {
                t.check(t.recovered >= 0 && t.recovered - t.arrival <= 800000, "arrival recovery deadline");
                if (n != 6) t.check(t.recovered >= 0 && t.recovered - t.onset <= 800000, "onset recovery deadline");
                t.check(t.last-t.postStart >= 5*second && (t.postCount-1)*second >= 27*(t.last-t.postStart), "not sustained 27fps");
                t.check(t.postGap <= 500000 && t.scheduler.snapshot().resyncs <= 3, "refreeze or repeated corrections");
            }
            t.check(t.lastCapture >= events.back().capture - 100000 && t.maxSilentInput <= 800000, "persistent starvation");
            t.check(t.maxCorrection <= 2000000 && t.scheduler.snapshot().resyncs < 35, "unbounded adjustment");
            t.finish();
        }
    }
}
static void changes() {
    for (int n=1; n<=9; ++n) {
        auto id = name('D',n);
        if (!selected(id)) continue;
        Trial t(id);
        if (n==5 || n==6) {
            t.standard(0);
            for (int i=1; i<45 && t.scheduler.snapshot().resyncs==0; ++i)
                t.push(frameTime(i)+250000,frameTime(i),i*3000);
            t.check(t.scheduler.snapshot().resyncs > 0, "missing initial adjustment");
            const Us boundary = t.now + (n==5 ? 500000 : second);
            while (t.now + 30000 < boundary - 160000) {
                const Us next = t.now + 30000;
                t.push(next,next-250000,rtp(next-250000));
            }
            for (int i=0; i<240; ++i) {
                const Us now = boundary+frameTime(i);
                t.push(now,now-400000,rtp(now-400000));
            }
            t.check(t.last >= t.now-50000 && t.maxSilentInput <= 800000, "cooldown blocked recovery");
        } else {
            QList<int> delay{0,250,0};
            if (n==2) delay={0,250,0,250,0};
            if (n==3) delay={0,100,200,300,200,100,0};
            if (n==8) { delay={0}; for (int i=0;i<100;++i) delay<<250<<0; }
            QVector<Event> events;
            const int count = delay.size()*60 + (n==9 ? 1800 : 240);
            for (int i=0; i<count; ++i) {
                const auto cap=frameTime(i);
                Us d = i/60 < delay.size() ? delay[i/60]*1000 : 0;
                if (n==4) d = (i%30==29 && i<count-60) ? 180000 : 0;
                if (n==7 && i>=120 && i<130) d = frameTime(130)-cap;
                events.append({cap,cap+d,cap+d,rtp(cap)});
            }
            play(t,events);
            t.check(t.lastCapture >= events.back().capture-40000 && t.maxSilentInput <= 800000, "wave starvation");
            t.check(qAbs(t.scheduler.snapshot().correctionUs)<=50000 && t.added.values.size()>=60, "residual offset");
            if (t.added.values.size()>=60)
                t.check(*std::max_element(t.added.values.end()-60,t.added.values.end())<=15000, "residual waiting");
            t.check(t.scheduler.snapshot().resyncs <= delay.size()*2 && t.maxCorrection<=2000000, "oscillation");
            if (n==8) {
                // 输入两时钟完全同频。分开核对两项，避免长期异向补偿掩盖虚假频差。
                const auto s=t.scheduler.snapshot();
                t.check(qAbs(s.rateOffsetUs)<=10000 && qAbs(s.correctionUs)<=15000,
                        "network steps accumulated false clock drift");
            }
        }
        t.finish();
    }
}

static void timelines() {
    for (int n=1; n<=17; ++n) {
        const auto id = name('G',n);
        if (!selected(id)) continue;
        Trial t(id);
        quint32 base = n==2 || n==10 ? 0xc92f191au : n==3 || n==4 || n==17 ? 0xffffffffu-3001u : 0u;
        const int fps = n==5 || n==6 ? 5 : 30;
        const int count = n==5 ? 14*3600*fps : n==6 ? 28*3600*fps : 200;
        for (int i=0; i<count; ++i) {
            if ((n==15 && i>=30 && i<90) || (n==16 && i>=30 && i<37)) continue;
            if (i==60 && n==9) {
                for (int j=0;j<5;++j) t.push(frameTime(60+j),frameTime(12+j),quint32(12+j)*3000);
                t.check(t.output==60 && t.scheduler.snapshot().timestampResets==0, "delayed old batch became restart");
                i+=5;
            }
            if (i==60 && n>=12 && n<=14) {
                t.reset();
                base = quint32(-i*3000);
                if (n==14) t.scheduler.resetVideo(0);
            }
            if (i==60 && n==10) base=quint32(-i*3000);
            if (i==60 && n==11) base=0x4c8036fbu;
            const Us cap=frameTime(i,fps);
            const auto stamp=base+rtp(cap);
            t.push(cap,cap,stamp);
            if (n==7 && i==8) t.push(cap+1000,cap,stamp);
            if ((n==8 && i==8) || (n==17 && i==2)) t.push(cap+1000,frameTime(i-1),stamp-3000);
            if (n==14 && i==61) {
                t.now+=1000;
                t.put(frameTime(43),43*3000,t.now,0);
                t.tick();
            }
        }
        auto state=t.scheduler.snapshot();
        t.check(t.lastCapture==frameTime(count-1,fps) && t.output>=count-(n==15 ? 60 : n==16 ? 7 : n==9 ? 5 : 2), "RTP continuity");
        if (n<=6 || n==17) t.check(state.timestampResets==0 && state.resyncs==0
            && qAbs(state.lastMediaUs-t.lastCapture)<=12,"wrap or extension");
        if (n==10 || n==11) t.check(state.timestampResets==1,"restart not isolated");
        if (n==12 || n==13 || n==14) t.check(state.generation==1,"wrong generation");
        if (n==14) t.check(state.rejected>=1,"old callback accepted");
        t.finish();
    }
}

static void timingFaults() {
    for (int n=1; n<=12; ++n) {
        const auto id=name('E',n);
        if (!selected(id)) continue;
        Trial t(id);
        if (n<=4 || n==11) {
            const Us early=n==1 ? 20000 : n==2 ? 50000 : 100000;
            t.push(100000,0,0);
            t.now=300000-early;
            t.put(200000,18000);
            const Us due=290000;
            for (; t.now<due; t.now+=5000) {
                t.tick();
                t.check(t.output==1 && t.scheduler.snapshot().earlyFrames<=1,"early sample counted or submitted");
            }
            t.tick();
            t.check(t.output==2 && t.scheduler.snapshot().resyncs==0,"natural wait");
        } else {
            int video=0;
            bool fallback=false;
            for (t.now=0;t.now<=8*second;t.now+=5000) {
                const bool fault=t.now>=second && t.now<4*second;
                Us played=t.now-20000;
                if (fault && (n==5 || n==12)) played=980000;
                if (fault && n==6) played-=(t.now-second)/2;
                if (fault && n==7) played-=200000;
                if (fault && n==8) played+=500000;
                if (n!=9 && n!=10) {
                    t.consume(0,20000,played);
                    if (fault) t.audioCapture=-1;
                    if (fault && n==5) t.audio.lastPcmUs=second;
                }
                if (frameTime(video)<=t.now) {
                    const Us cap=frameTime(video++);
                    quint32 shift=cap>=second && n==9 ? 450000u : cap>=second && n==10 ? 3*3600*90000u : 0;
                    t.put(cap,rtp(cap)+shift);
                }
                t.tick();
                if (fault && t.now>2*second && !t.scheduler.snapshot().usingAudio) fallback=true;
            }
            t.check(t.output>200 && t.maxSilentInput<=800000 && t.last>7900000,"early or invalid clock starvation");
            if (n==5 || n==6 || n==12) t.check(fallback,"stuck audio still master");
            if (n!=9 && n!=10) t.check(t.scheduler.snapshot().usingAudio,"no master reacquisition");
        }
        t.finish();
    }
}

// 输入时间按原始采集时间计算。声卡消费进度和视频 RTP 可有不同频率，
// 以实际消费到的内容位置计算音画差，不能用内部 master 或 difference 代替。
static void paired(QString id, int n, bool devices, int param=0, int audioPpm=0) {
    const int fps=(!devices && n==3) ? 15 : 30;
    Us duration=12*second;
    if (devices && n==11) duration=55*second;
    if (!devices && n==13) duration=7200*second;
    if (!devices && n==14) duration=param*second;
    if (!devices && n==12) duration=70*second;
    Trial t(id,QStringLiteral("param=%1 audioPpm=%2").arg(param).arg(audioPpm));
    std::mt19937 rng(0x56a97u);
    const bool silent=(devices && n==1) || (!devices && n==1);
    const Us start=80000;
    const Us origin=devices && n==12 ? 3000000LL : devices && n==13 ? 360000000LL : 0;
    const bool longTest=!devices && (n==13 || n==14);
    QVector<Event> events;
    for (int i=0;frameTime(i,fps)<duration;++i) {
        const Us cap=frameTime(i,fps);
        Us d=60000;
        if (!devices && n==5) d+=param*1000;
        if (!devices && n==6) d+=20000;
        if (!devices && (n==7 || n==8)) d+=int(rng()%(n==7 ? 20001 : 60001))-(n==7 ? 10000 : 30000);
        if (devices && n==17) d+=int(rng()%40001)-20000;
        if (cap>=2*second && cap<7*second && (devices ? (n==14 || n==16) : (n==9 || n==11))) d+=250000;
        if (!devices && n==12 && cap<60*second && (cap/(2*second))%2) d+=250000;
        const Us media=cap+(!devices && n==13 ? cap*param/second : 0);
        events.append({cap,cap+d,cap+d,rtp(media)});
    }
    order(events);
    int index=0;
    bool fellBack=false,usedAudio=false;
    Us longestTailSkew=0, firstNormal=-1, previousOutput=0, master=-1;
    quint32 audioOrigin=quint32(origin*48/1000);
    for (Us elapsed=0;elapsed<duration+500000;elapsed+=5000) {
        t.now=origin+elapsed;
        const bool fault=elapsed>=2*second && elapsed<7*second;
        const bool unavailable=devices && (n==4 || (n==20 && elapsed<2*second));
        const bool disabled=devices && ((n==8 && elapsed>=2*second && elapsed<2100000)
            || (n==9 && elapsed>=2*second && elapsed<2500000)
            || ((n==5 || n==7 || n==10 || n==18) && fault)
            || (n==11 && elapsed<50*second && elapsed%second>=500000));
        const bool stall=devices && ((n==6 && fault) || (n==19 && elapsed%second>950000));
        const bool switchClock=!devices && n==15 && fault;
        Us audioDelay=0;
        if (fault && devices && n==15) audioDelay=200000;
        if (fault && ((devices && n==16) || (!devices && n==10))) audioDelay=250000;
        if (!silent && elapsed>=60000) {
            auto played=std::max(0LL,elapsed-start-audioDelay);
            if (n==13 && !devices) played+=played*audioPpm/second;
            if (devices && n==18 && elapsed>=7*second) played=elapsed-7*second;
            if (stall) played=n==6 ? 2*second-start : elapsed/second*second+950000-start;
            t.consume(origin+60000,origin+start,played,!disabled && !unavailable && !switchClock,audioOrigin);
            t.audioCapture=t.audio.active && !stall && elapsed>=start+audioDelay ? elapsed-start-audioDelay : -1;
            if (disabled || switchClock) t.audio.lastPcmUs=origin+2*second-20000;
            if (devices && n==17) t.audio.lastPcmUs-=rng()%15000;
            if (devices && n==2) {
                t.audio.lastPcmUs=origin+60000;
                t.audio.active=t.audio.prebuffered=false;
                t.audio.processedUs=0;
                t.audioCapture=-1;
            }
            t.audio.error=unavailable || (devices && n==7 && fault);
        }
        while (index<events.size() && events[index].input<=elapsed) {
            const auto &e=events[index++];
            t.put(e.capture,e.stamp,origin+e.decoded);
        }
        t.tick();
        const auto s=t.scheduler.snapshot();
        t.check(s.masterUs>=master,"master regressed");
        master=s.masterUs;
        usedAudio|=s.usingAudio;
        if (elapsed>3*second && fault && !s.usingAudio) fellBack=true;
        if (previousOutput!=t.output && t.audioCapture>=0) {
            const Us delta=qAbs(t.lastCapture-t.audioCapture);
            if (elapsed>=duration-2*second) longestTailSkew=std::max(longestTailSkew,delta);
            if (elapsed>=7100000 && firstNormal<0 && delta<=50000) firstNormal=elapsed-7*second;
        }
        previousOutput=t.output;
    }
    t.extra["tailAbsMaxUs"]=longestTailSkew;
    t.extra["firstNormalAfterFaultUs"]=firstNormal;
    t.check(t.output*10>=t.input*8 && t.maxSilentInput<=800000,"video liveness with audio");
    if (silent || (devices && (n==2 || n==4))) t.check(!usedAudio,"invalid audio master");
    else t.check(usedAudio && t.scheduler.snapshot().usingAudio,"healthy audio never selected or not restored");
    if (devices && (n==5 || n==6 || n==7 || n==10 || n==18)) t.check(fellBack,"failed device retained");
    if (devices && n==19) t.check(t.scheduler.snapshot().clockSwitches<=3,"clock oscillation");
    if (devices && n==14) t.check(!fellBack && qAbs(t.scheduler.snapshot().latestRawDifferenceUs)<50000,"video disrupted audio");
    if (!silent && !(devices && (n==2 || n==4))) {
        auto absStats=t.absolute.stats().toObject();
        const bool physical=(!devices && (n==9 || n==10 || n==11 || n==12 || (n==5 && param>50)))
                               || (devices && (n==14 || n==15 || n==16));
        if (!physical) t.check(absStats["p95"].toInteger()<=50000 && t.maxOver100<500000,"content skew or drift");
        if (!(!devices && n==5 && param>50)) t.check(longestTailSkew<=50000,"tail content offset");
    }
    if (!devices && (n==1 || n==2 || n==3 || n==4 || longTest)) {
        auto stats=t.added.stats().toObject();
        const double baseline=silent ? 0. : 10001.;
        t.check(stats["mean"].toDouble()<=baseline+5000 && stats["p95"].toInteger()<=baseline+10000,"normal waiting regression");
    }
    t.finish();
}
static void clocks() {
    for (int n=1;n<=20;++n) if (selected(name('F',n))) paired(name('F',n),n,true);
    for (int n=1;n<=15;++n) {
        const auto id=name('I',n);
        if (!selected(id)) continue;
        if (n==5) for (int d:{20,40,80}) paired(id,n,false,d);
        else if (n==13) for (int ppm:{-200,-100,-50,50,100,200}) {
            paired(id,n,false,ppm,0);
            paired(id,n,false,0,ppm);
        }
        else if (n==14) for (int seconds:{1800,3600,7200}) paired(id,n,false,seconds);
        else paired(id,n,false);
    }
}

static void repeated() {
    for (int n : {1,2,3,4,5,6,7,8,13,14}) {
        const auto id=name('H',n);
        if (!selected(id)) continue;
        Trial t(id);
        if (n==5) {
            for (int i=0;i<25;++i) { t.now=frameTime(i); t.put(t.now,3000*i); }
            t.tick();
            t.check(t.output==1 && t.lastCapture==frameTime(24),"first delivery after stall");
        } else {
            t.standard(0);
            for (int i=1;i<=450;++i) {
                const Us cap=frameTime(i);
                t.now=cap;
                if (n==3 || n==7 || (n==6 && i<=60)) {t.tick(); continue;}
                if (n==8 && (i%30)<15) {
                    if (i%30==0) t.reset();
                    t.tick();
                    continue;
                }
                if (n==4) t.put(0,0);
                else {
                    if (n==1) t.now+=500000;
                    if (n==13) t.now+=i<9 ? 250000 : 750000;
                    if (n==14) {
                        // 先反复触发超出预算的故障，再恢复到可修正、但非零的稳定延迟。
                        if (i>=121 && i<177) continue;
                        t.now+=i<=120 ? 2100000 : 250000;
                    }
                    t.put(cap,rtp(cap)+(n==2 ? 90000 : 0));
                }
                t.tick();
                if (n==14 && i==120) t.extra["failuresBeforeReturn"]=t.scheduler.snapshot().recoveryFailures;
            }
            if (n==3 || n==4 || n==7) t.check(t.output==1 && t.scheduler.snapshot().resyncs==0,"false recovery");
            else t.check(t.last>=t.now-50000 && t.output>=(n==8 || n==14 ? 190 : 350),"failed sustained output");
            if (n==14) t.check(t.extra["failuresBeforeReturn"].toInteger()>=3,"failure injection missing");
        }
        t.finish();
    }
}
static void isolation(QString id,int count) {
    Trial normal(id,"control"),late(id,"late"),early(id,"early"),audio(id,"audio");
    for (int i=0;i<count;++i) {
        Us now=frameTime(i);
        normal.standard(now);
        audio.now=now;
        audio.consume(0,20000,now-20000, (i/90)%2==0);
        audio.standard(now);
        early.push(now,now,rtp(now)+(i>15 ? 90000 : 0));
        late.now=now;
        if (i==80 || (i>0 && i%6000==0)) late.reset();
        if (i<=15 || i>23) late.push(now,i<=15 ? now : now-250000,rtp(i<=15 ? now : now-250000));
        else late.tick();
        normal.check(normal.output==i+1 && normal.scheduler.snapshot().generation==0
                     && !normal.scheduler.snapshot().usingAudio && normal.scheduler.snapshot().resyncs==0,"cross-user contamination");
    }
    for (auto *t : {&normal,&late,&early,&audio}) {
        t->check(t->output*10>count*8 && t->maxSilentInput<=800000, "isolated stream starvation");
        t->finish();
    }
}
static void randomized(int n, int seed) {
    Trial t(name('K',n),"adaptive network",seed);
    std::mt19937 rng(seed);
    QVector<Event> events;
    const int count=2400;
    quint32 shift=0;
    Us blockedUntil=-1;
    for (int i=0;i<count;++i) {
        Us cap=frameTime(i);
        Us delay=65000;
        if (n==1) delay+=int(rng()%46000+5000)*(rng()%2 ? 1 : -1);
        if (n==2 && rng()%20==0) delay+=100000+rng()%900001;
        if (n==3 && rng()%12==0) continue;
        if (n==3 && rng()%12==0) delay+=60000;
        if (n==7) {
            if ((i/120)%2) delay+=250000;
            if (rng()%190==0) shift+=0x43177215u;
        }
        Us decoded=cap+delay;
        Us input=decoded;
        if (n==6) {
            if (decoded>=blockedUntil && rng()%70==0)
                blockedUntil=decoded+Us(80000+rng()%320001);
            input=std::max(decoded,blockedUntil);
        }
        events.append({cap,input,decoded,rtp(cap)+shift});
        if (n==3 && rng()%12==0) events.append({cap,input+2000,decoded,rtp(cap)+shift});
    }
    order(events);
    int next=0;
    bool audio=true,video=true,stuck=false;
    Us stall=0;
    for (t.now=0;t.now<=82*second;t.now+=5000) {
        if (t.now%500000==0 && t.now<70*second) {
            if (n==4) {
                if (rng()%3==0) audio=!audio;
                if (rng()%4==0) {video=!video; if (video) t.reset();}
            }
            if (n==5) { stuck=rng()%4==0; if (stuck) stall=t.now; }
        }
        if (t.now==70*second) {stuck=false; audio=true; if (!video) t.reset(); video=true;}
        if (n==4 || n==5) {
            t.consume(0,20000,(stuck ? stall : t.now)-20000,audio);
            if (stuck) t.audioCapture=-1;
            else if (t.audioCapture>=0) t.audioCapture=std::max(0LL,t.audioCapture-65000);
        }
        while (next<events.size() && events[next].input<=t.now) {
            const auto &e=events[next++];
            if (video) t.put(e.capture,e.stamp,e.decoded);
        }
        t.tick();
        if (t.now%second==0 && t.now>=72*second && t.now<=80*second) {
            t.check(t.now-t.last<=800000,"no sustained input progress");
            t.check(t.lastCapture>=t.now-1200000,"stale output");
        }
    }
    t.check(t.lastCapture>=frameTime(count-12) && t.output>=count/(n==4 ? 5 : 2),"random liveness");
    t.check(t.maxCorrection<=2000000 && t.scheduler.snapshot().resyncs<160,"unbounded random correction");
    if (n!=4) t.check(t.maxSilentInput<=1000000,"random starvation");
    t.finish();
}
static void stress() {
    for (int n=1; n<=7; ++n) {
        if (!selected(name('K',n))) continue;
        for (int seed=1;seed<=20;++seed) if (!onlySeed || onlySeed==seed) randomized(n,seed);
    }
    if (selected("H15")) isolation("H15",500);
    if (selected("H16")) isolation("H16",600);
    if (selected("K09")) isolation("K09",108000);
    for (int n : {8,10}) {
        if (!selected(name('K',n))) continue;
        Trial t(name('K',n));
        const int count=n==8 ? 216000 : 500000;
        for (int i=0;i<count;++i) {
            t.now=frameTime(i);
            t.put(t.now,3000u*i);
            if (n==8 || i%10==9) t.tick();
        }
        t.check(t.output==(n==8 ? count : count/10) && t.lastCapture==frameTime(count-1),"stress continuity");
        t.check(t.scheduler.snapshot().resyncs==0 && t.maxHistory<=16 && t.maxQueue<=3,"stress resource bound");
        t.finish();
    }
}

static void whiteBox() {
    if (selected("C07")) {
        Trial t("C07","5fps/150-250ms");
        t.standard(0);
        for (int i=1;i<=150;++i) {
            const Us cap=frameTime(i,5);
            t.push(cap+(i<=100 && i%2 ? 150000 : 250000),cap,rtp(cap));
            if (i==100) {
                t.extra["duringAlternation"]=t.output-1;
                t.check(t.output>50 && t.maxSilentInput<=1000000,"alternating starvation");
            }
        }
        t.check(t.last==t.now,"no recovery after alternation");
        t.finish();
    }
    if (selected("G09")) {
        Trial t("G09","zero-based replay");
        for (int i=0;i<60;++i) t.standard(frameTime(i));
        for (int i=0;i<5;++i) t.push(frameTime(60+i),frameTime(i),quint32(i)*3000);
        t.check(t.output==60 && t.scheduler.snapshot().timestampResets==0,"replayed zero epoch");
        for (int i=65;i<90;++i) t.standard(frameTime(i));
        t.check(t.lastCapture==frameTime(89),"replay poisoning");
        t.finish();
    }
    if (selected("D01")) {
        for (int fps:{5,15,30}) for (int ms:{50,70,90}) {
            Trial t("D01",QStringLiteral("fps=%1 residual=%2").arg(fps).arg(ms));
            QVector<Event> events;
            for (int i=0;i<fps*16;++i) {
                Us cap=frameTime(i,fps);
                const Us d=cap<second ? 0 : cap<6*second ? 250000 : cap<11*second ? 250000-ms*1000 : 0;
                events.append({cap,cap+d,cap+d,rtp(cap)});
            }
            play(t,events);
            t.check(t.lastCapture>=events.back().capture-frameTime(1,fps) && t.maxSilentInput<=1000000,"low-rate reversion");
            t.check(qAbs(t.scheduler.snapshot().correctionUs)<15000 && t.added.values.last()<=15000,"stuck delay compensation");
            t.finish();
        }
    }
    if (selected("G10")) {
        Trial t("G10","zero-to-zero restart");
        for (int i=0;i<150;++i) t.push(frameTime(i),frameTime(i),quint32(i<90 ? i : i-90)*3000);
        t.check(t.lastCapture==frameTime(149) && t.maxSilentInput<=800000,"zero epoch restart starvation");
        t.finish();
    }
    if (selected("K01") && (!onlySeed || onlySeed==91)) {
        Trial t("K01","two hours zero drift jitter",91);
        std::mt19937 rng(91);
        for (int i=0;i<216000;++i) {
            const auto cap=frameTime(i);
            t.push(cap+50000+int(rng()%20001)-10000,cap,rtp(cap));
        }
        t.check(qAbs(t.scheduler.snapshot().rateOffsetUs+t.scheduler.snapshot().correctionUs)<=30000
                && t.output>=210000,"jitter induced drift");
        t.finish();
    }
    if (selected("I13")) for (int drift:{-200,200}) paired("I13",13,false,drift,-drift);
}


static void pcmModel(QString id,int ppm,Us delay,bool partial=false,Us startup=0) {
    Trial t(id,QStringLiteral("PCM 48kHz ppm=%1 delayUs=%2 partial=%3").arg(ppm).arg(delay).arg(partial));
    TestPcmDevice device(ppm,delay,partial);
    device.startupBlock=startup;
    if (startup) t.parameters+=QStringLiteral(" startupBlockUs=%1").arg(startup);
    t.scheduler.setAudioWriter([&]{return device.bytesFree();},
                               [&](const char *p,Us size){return device.write(p,size,t.now);});
    int video=0;
    Us tail=0,firstRecovered=-1;
    for (t.now=0;t.now<device.duration;t.now+=5000) {
        // 首次打开设备时 Qt 线程停顿，期间既无音频消费，也不调用调度器。
        if (t.now>60000 && t.now<60000+startup) continue;
        device.advance(t.now,[&](const QByteArray &data,quint32 stamp){t.scheduler.queueAudioPcm(data,stamp);});
        t.audio.active=t.audio.prebuffered=device.queued>0;
        t.audio.processedUs=device.consumed*second/48000;
        t.audio.firstPcmUs=40000;
        t.audio.lastPcmUs=device.lastArrival;
        t.audioCapture=t.audio.active && device.playedTo>=0 ? device.playedTo*second/48000 : -1;
        if (frameTime(video)+40000<=t.now) {
            const auto cap=frameTime(video++);
            t.put(cap,rtp(cap),cap+40000);
        }
        const auto before=t.output;
        t.tick();
        if (t.output!=before && t.audioCapture>=0) {
            const auto delta=qAbs(t.lastCapture-t.audioCapture);
            if (t.now>=device.duration-2*second) tail=std::max(tail,delta);
            if (t.now>=7250000 && firstRecovered<0 && delta<=50000) firstRecovered=t.now-7000000;
        }
    }
    const auto s=t.scheduler.snapshot();
    t.extra["consumedSamples"]=device.consumed;
    t.extra["lastPlayedSample"]=device.playedTo;
    t.extra["droppedBytes"]=s.audioDroppedBytes;
    t.extra["trimmedBytes"]=s.audioTrimmedBytes;
    t.extra["underrunSamples"]=device.underrun;
    t.extra["skippedSamples"]=device.skipped;
    t.extra["maxAudioGapSamples"]=device.largestGap;
    t.extra["tailAbsMaxUs"]=tail;
    t.extra["firstNormalAfterFaultUs"]=firstRecovered;
    t.extra["shortWrites"]=device.shortWrites;
    t.extra["refused"]=device.refused;
    t.check(device.valid && s.audioWrittenBytes==device.written*2 &&
            device.received*1920==s.audioWrittenBytes+s.audioDroppedBytes+s.pendingAudioBytes,"PCM sample accounting");
    t.check(t.output*10>=t.input*9 && t.maxSilentInput<=800000,"device drift starvation");
    t.check(tail<=50000 && firstRecovered>=0,"bounded audio content did not converge");
    if (delay) t.check(device.underrun>0 && s.audioDroppedBytes>0 && firstRecovered<=1500000,"audio outage not exercised");
    else t.check(t.maxOver100<500000 && t.absolute.stats().toObject()["p95"].toInteger()<=50000,"bounded consumption skew");
    if (partial) t.check(device.refused && device.shortWrites,"partial I/O not exercised");
    else if (startup) t.check(s.audioDroppedBytes>0 && device.consumed>0,"startup backlog not exercised");
    else if (!ppm && !delay) t.check(device.underrun==0 && s.audioDroppedBytes==0 && device.skipped==0,"normal PCM lost");
    t.finish();
}

} // namespace
int main(int argc, char **argv) {
    QCoreApplication app(argc,argv);
    filter=qEnvironmentVariable("AVSYNC_CASE");
    onlySeed=qEnvironmentVariableIntValue("AVSYNC_SEED");
    if (qEnvironmentVariableIsSet("AVSYNC_RESULTS")) {
        results.setFileName(qEnvironmentVariable("AVSYNC_RESULTS"));
        if (!results.open(QIODevice::WriteOnly|QIODevice::Truncate)) {
            fprintf(stderr,"Cannot open %s: %s\n",qPrintable(results.fileName()),qPrintable(results.errorString()));
            return 2;
        }
    }
    if (selected("F03")) {
        pcmModel("F03",0,0);
        for (Us stall : {50000,55000,60000,65000,180000}) pcmModel("F03",0,0,false,stall);
    }
    if (selected("F20")) pcmModel("F20",0,0,true);
    if (selected("F15")) pcmModel("F15",0,200000);
    if (selected("I10")) pcmModel("I10",0,250000);
    if (selected("I13")) for (int ppm:{-200,-100,-50,50,100,200}) pcmModel("I13",ppm,0);
    whiteBox();
    basic();
    backlog();
    sustained();
    changes();
    timelines();
    timingFaults();
    clocks();
    repeated();
    stress();
    fprintf(stdout,"virtual trials=%d failed=%d\n",runs,failures);
    return failures || !runs ? 1 : 0;
}
