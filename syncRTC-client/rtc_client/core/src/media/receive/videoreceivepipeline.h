#ifndef VIDEORECEIVEPIPELINE_H
#define VIDEORECEIVEPIPELINE_H

#include "remotetrack.h"
#include <QByteArray>
#include <QObject>
#include <QVideoFrame>
#include <QtGlobal>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

struct AVFrame;

// 每个远端成员各自持有一个 VideoReceivePipeline，因此每路 H.264 视频都有独立的
// FFmpeg 解码上下文，不会混用 SPS、PPS、分辨率和参考帧状态。
class VideoReceivePipeline : public QObject
{
    Q_OBJECT
public:
    explicit VideoReceivePipeline(QObject *parent = nullptr);
    ~VideoReceivePipeline() override;
    static std::optional<quint32> decodedTimestamp(const AVFrame &frame);

    void receiveEncodedFrame(const QByteArray &frame, quint32 rtpTimestamp,
                             const RemoteTrackPtr &track = {});

signals:
    // 解码线程交出 YUV420P 帧，由有界队列回到 Qt 所属线程后发出信号。
    void frameDecoded(const QVideoFrame &frame, quint32 rtpTimestamp);

private:
    struct EncodedFrame
    {
        QByteArray data;
        quint32 rtpTimestamp = 0;
        RemoteTrackPtr track;
    };

    void decodeLoop();
    void decodeFrame(const EncodedFrame &encodedFrame);

    struct AVCodecContext *m_codecContext = nullptr;
    struct AVPacket *m_packet = nullptr;
    struct AVFrame *m_decodedFrame = nullptr;

    RemoteTrackPtr m_decoderTrack;
    DecodedQueue<QVideoFrame> m_decoded;
    std::thread m_decodeThread;
    std::mutex m_queueMutex;
    std::condition_variable m_queueCondition;
    std::deque<EncodedFrame> m_encodedFrames;
    bool m_waitingForIdr = false;
    RemoteTrackPtr m_inputTrack;
    bool m_stopping = false;
};

#endif // VIDEORECEIVEPIPELINE_H
