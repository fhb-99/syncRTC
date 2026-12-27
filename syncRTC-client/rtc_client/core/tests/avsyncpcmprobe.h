#pragma once

#include <QByteArray>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>

// 受控声卡只接受 60ms 数据。PCM 每个样本写入其采集序号的低 16 位，
// 结合已接收上界还原原始序号，不把被丢弃或尚未播放的数据计入消费位置。
struct TestPcmDevice {
    using Us = qint64;
    struct Block { Us first, end; };
    std::deque<Block> fifo;
    Us received=0, consumed=0, queued=0, playedTo=-1, underrun=0, skipped=0;
    Us written=0, lastArrival=-1, largestGap=0, refused=0, shortWrites=0;
    bool valid=true;
    const int ppm;
    const Us delay;
    const bool partial;
    const Us duration;
    Us startupBlock=0;
    explicit TestPcmDevice(int speed, Us extra, bool shortWrite)
        : ppm(speed), delay(extra), partial(shortWrite), duration(speed ? 7200000000LL : 14000000LL) {}

    Us bytesFree() const { return 2*(2880-queued); }
    Us write(const char *data,Us bytes,Us now) {
        if (partial && now>=3000000 && now<3100000) {++refused;return 0;}
        if (partial && bytes>720) {bytes=720;++shortWrites;}
        valid &= bytes<=bytesFree() && bytes>=0 && bytes%2==0;
        for (Us offset=0;offset<bytes;) {
            quint16 sample=0;
            std::memcpy(&sample,data+offset,sizeof(sample));
            const auto upper=received*960-1;
            const Us first=upper-quint16(upper-sample);
            const Us count=std::min((bytes-offset)/2,960-first%960);
            quint16 last=0;
            std::memcpy(&last,data+offset+2*(count-1),sizeof(last));
            valid &= first>=0 && first+count<=received*960 && last==quint16(first+count-1);
            fifo.push_back({first,first+count});
            queued+=count;
            written+=count;
            offset+=count*2;
        }
        return bytes;
    }
    template<typename Deliver>
    void advance(Us now,Deliver deliver) {
        // 每个时间片先消费以前已写入的样本，再发到达包，禁止消费未来样本。
        auto samples=[&](Us time){ return (time/1000)*48*(1000000+ppm)/1000000; };
        Us elapsed=now-startupBlock;
        Us demand=elapsed>60000 ? samples(elapsed-60000)-samples(elapsed-65000) : 0;
        while (demand && !fifo.empty()) {
            auto &f=fifo.front();
            const Us count=std::min(demand,f.end-f.first);
            valid &= f.first>=playedTo;
            if (playedTo>=0 && f.first>playedTo) {
                skipped+=f.first-playedTo;
                largestGap=std::max(largestGap,f.first-playedTo);
            }
            playedTo=f.first+=count;
            demand-=count;
            consumed+=count;
            queued-=count;
            if (f.first==f.end) fifo.pop_front();
        }
        underrun+=demand;
        static const auto pattern=[] {
            std::array<quint16,65536+960> data{};
            for (size_t i=0;i<data.size();++i) data[i]=quint16(i);
            return data;
        }();
        while (true) {
            const Us cap=received*20000;
            const Us at=cap+40000+((cap>=2000000 && cap<7000000) ? delay : 0);
            if (at>now) break;
            const auto first=received++*960;
            lastArrival=now;
            deliver(QByteArray(reinterpret_cast<const char *>(pattern.data()+quint16(first)),1920),quint32(first));
        }
        valid &= queued>=0 && queued<=2880 && consumed+queued==written;
    }
};
