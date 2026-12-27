#ifndef REMOTETRACK_H
#define REMOTETRACK_H

#include <QByteArray>
#include <QMetaType>
#include <QObject>
#include <QPointer>
#include <chrono>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>

// 每条接收 Track 独占一个令牌。旧回调持有旧令牌，无法借用当前 UID 的新代次。
struct RemoteTrack
{
    struct Packet { QByteArray data; quint32 rtp; };
    int uid = 0;
    bool video = false;
    quint64 generation = 0;
    std::atomic_bool active{true};
    enum class PushResult { Inactive, Dropped, Queued, Wake };

    PushResult push(Packet packet)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!active) return PushResult::Inactive;
        const bool wake = packets.empty();
        if (video && (waitingForIdr || packets.size() >= 3)) {
            // 完整 P 帧也可能依赖之前的画面。保留连续前缀，发生缺口后只从 IDR 恢复。
            waitingForIdr = true;
            bool idr = false;
            for (qsizetype i = 0; i + 3 < packet.data.size(); ++i) {
                if (packet.data[i] == 0 && packet.data[i + 1] == 0 && packet.data[i + 2] == 1
                    && (quint8(packet.data[i + 3]) & 0x1f) == 5) {
                    idr = true;
                    break;
                }
            }
            if (!idr) return PushResult::Dropped;
            waitingForIdr = false;
            if (packets.size() >= 3) packets.clear();
        } else if (!video && packets.size() >= 3) {
            packets.pop_front();
        }
        packets.push_back(std::move(packet));
        return wake ? PushResult::Wake : PushResult::Queued;
    }

    std::deque<Packet> take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::deque<Packet> batch;
        batch.swap(packets);
        return batch;
    }

    bool deactivate()
    {
        std::lock_guard<std::mutex> lock(mutex);
        packets.clear();
        return active.exchange(false);
    }

private:
    std::mutex mutex;
    std::deque<Packet> packets;
    bool waitingForIdr = false;
};

using RemoteTrackPtr = std::shared_ptr<RemoteTrack>;
Q_DECLARE_METATYPE(RemoteTrackPtr)

// 解码完成到 Qt 主线程之间最多缓存三份结果，生产者只负责投递一次唤醒。
// context 即解码管线自身，析构会先停止并回收解码线程，Qt 随后撤销尚未执行的事件。
template<typename T>
class DecodedQueue
{
public:
    struct Item {
        T data;
        quint32 rtp;
        RemoteTrackPtr track;
        std::chrono::steady_clock::time_point decoded;
    };

    template<typename Deliver>
    bool post(QObject *context, T data, quint32 rtp, const RemoteTrackPtr &track, Deliver deliver)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool overflow = m_items.size() >= 3;
        if (overflow) m_items.pop_front();
        m_items.push_back({std::move(data), rtp, track, std::chrono::steady_clock::now()});
        if (m_items.size() == 1) {
            QMetaObject::invokeMethod(context, [this, deliver, context] {
                QPointer<QObject> alive(context);
                std::deque<Item> items;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    items.swap(m_items);
                }
                for (const auto &item : items) {
                    if (!alive) break;
                    if (!item.track || item.track->active) deliver(item);
                }
            }, Qt::QueuedConnection);
        }
        return overflow;
    }

private:
    std::mutex m_mutex;
    std::deque<Item> m_items;
};

#endif // REMOTETRACK_H
