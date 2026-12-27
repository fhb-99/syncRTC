#include "../mediadiagnostics.h"
#include "videoreceivepipeline.h"

#include "../../models/global.h"

#include <QSize>
#include <QVideoFrameFormat>

#include <algorithm>
#include <cstring>

namespace {

// 按完整访问单元限制积压，不能像已解码画面一样随意跳过中间参考帧。
constexpr std::size_t MaxEncodedVideoFrames = 3;

}

VideoReceivePipeline::VideoReceivePipeline(QObject *parent)
    : QObject(parent)
{
    // onFrame 交出的是已经完成 RTP 去头和分片重组的 H.264 Annex-B 数据，
    // 可以直接送给 FFmpeg 解码器，不需要再增加 av_parser_parse2() 解析步骤。
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    m_codecContext = avcodec_alloc_context3(codec);
    m_codecContext->pkt_timebase = AVRational{1, 90000};
    avcodec_open2(m_codecContext, codec, nullptr);

    m_packet = av_packet_alloc();
    m_decodedFrame = av_frame_alloc();

    // FFmpeg 解码不在 libdatachannel 收包线程或 Qt 主线程执行。输入函数只负责
    // 复制编码数据并唤醒本线程，避免解码耗时阻塞后续网络收包和界面事件。
    m_decodeThread = std::thread(&VideoReceivePipeline::decodeLoop, this);
}

VideoReceivePipeline::~VideoReceivePipeline()
{
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stopping = true;
    }
    m_queueCondition.notify_one();

    if (m_decodeThread.joinable()) {
        m_decodeThread.join();
    }

    av_frame_free(&m_decodedFrame);
    av_packet_free(&m_packet);
    avcodec_free_context(&m_codecContext);
}

void VideoReceivePipeline::receiveEncodedFrame(const QByteArray &frame, quint32 rtpTimestamp,
                                                const RemoteTrackPtr &track)
{
    mediaCount("decode", objectName(), "input");
    mediaValue("decode", objectName(), "input_rtp", rtpTimestamp);
    // 只检查 Annex-B 起始码与 NAL 类型，不输出媒体内容，用来判断重入会是否收到参数集和 IDR。
    bool idr = false;
    for (qsizetype i = 0; i + 3 < frame.size(); ++i) {
        if (frame[i] == 0 && frame[i+1] == 0 && frame[i+2] == 1) {
            const int nalType = static_cast<unsigned char>(frame[i+3]) & 0x1f;
            if (nalType == 5) {
                idr = true;
                mediaCount("decode", objectName(), "nal_idr");
            }
            if (nalType == 7) mediaCount("decode", objectName(), "nal_sps");
            if (nalType == 8) mediaCount("decode", objectName(), "nal_pps");
        }
    }
    // 到这里，SRTP 解密、RTP 去头以及 H.264 分片重组都已由 libdatachannel 完成。
    // 此处只把完整编码帧放入有限队列，真正的 FFmpeg 调用全部发生在解码线程。
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (track && !track->active) return;
        if (m_inputTrack != track) {
            m_encodedFrames.clear();
            m_inputTrack = track;
            m_waitingForIdr = false;
        }
        if (m_waitingForIdr || m_encodedFrames.size() >= MaxEncodedVideoFrames) {
            if (!idr) {
                mediaCount("decode", objectName(), "encoded_dropped");
                m_waitingForIdr = true;
                return;
            }
            m_waitingForIdr = false;
            if (m_encodedFrames.size() >= MaxEncodedVideoFrames) {
                mediaCount("decode", objectName(), "encoded_dropped", m_encodedFrames.size());
                m_encodedFrames.clear();
            }
        }
        m_encodedFrames.push_back(EncodedFrame{frame, rtpTimestamp, track});
    }
    m_queueCondition.notify_one();
}

void VideoReceivePipeline::decodeLoop()
{
    while (true) {
        EncodedFrame encodedFrame;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCondition.wait(lock, [this] {
                return m_stopping || !m_encodedFrames.empty();
            });

            if (m_stopping) {
                return;
            }

            encodedFrame = std::move(m_encodedFrames.front());
            m_encodedFrames.pop_front();
        }

        if (encodedFrame.track && !encodedFrame.track->active) continue;
        if (encodedFrame.track != m_decoderTrack) {
            // 仅由解码线程切换参考状态，不能让新流沿用旧流的参考帧或重采样缓存。
            avcodec_flush_buffers(m_codecContext);
            m_decoderTrack = encodedFrame.track;
        }
        decodeFrame(encodedFrame);
    }
}

std::optional<quint32> VideoReceivePipeline::decodedTimestamp(const AVFrame &frame)
{
    const auto pts = frame.pts != AV_NOPTS_VALUE ? frame.pts : frame.best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) return std::nullopt;
    return quint32(pts);
}

void VideoReceivePipeline::decodeFrame(const EncodedFrame &encodedFrame)
{
    // AVPacket 需要持有一份独立内存。encodedFrame 离开本函数后会释放，不能让
    // FFmpeg 继续引用 QByteArray 内部地址，因此先复制到 av_new_packet 分配的缓冲区。
    av_packet_unref(m_packet);
    if (av_new_packet(m_packet, encodedFrame.data.size()) < 0) {
        return;
    }
    std::memcpy(m_packet->data,
                encodedFrame.data.constData(),
                static_cast<std::size_t>(encodedFrame.data.size()));
    m_packet->pts = encodedFrame.rtpTimestamp;
    m_packet->dts = AV_NOPTS_VALUE; // RTP 提供显示时刻，不能伪造解码顺序。

    const int sendResult = avcodec_send_packet(m_codecContext, m_packet);
    if (sendResult < 0) {
        mediaCount("decode", objectName(), "send_errors");
        mediaValue("decode", objectName(), "last_error", sendResult);
        return;
    }

    // 一次 send_packet 之后必须持续 receive_frame，直到解码器返回 EAGAIN。
    // 当前发送端关闭了 B 帧，一个 Access Unit 通常只产出一张图像，但这里仍按
    // FFmpeg 的标准调用方式取完本次能够输出的全部帧。
    int receiveResult;
    while ((receiveResult = avcodec_receive_frame(m_codecContext, m_decodedFrame)) == 0) {
        // 发送端固定编码为 YUV420P，解码后继续保持同一格式，避免为了显示提前转 RGB。
        // 三个平面分别保存 Y、U、V；色度平面的宽高均为亮度平面的一半。
        if (m_decodedFrame->format != AV_PIX_FMT_YUV420P) {
            mediaCount("decode", objectName(), "unsupported_pixel_format");
            av_frame_unref(m_decodedFrame);
            continue;
        }

        // 延迟输出或一次输入解出多帧时，必须使用输出帧自己的显示时刻。
        const auto pts = decodedTimestamp(*m_decodedFrame);
        if (!pts) {
            mediaCount("decode", objectName(), "missing_pts");
            av_frame_unref(m_decodedFrame);
            continue;
        }
        const int width = m_decodedFrame->width;
        const int height = m_decodedFrame->height;
        QVideoFrame videoFrame(QVideoFrameFormat(
            QSize(width, height), QVideoFrameFormat::Format_YUV420P));
        if (!videoFrame.map(QVideoFrame::WriteOnly)) {
            av_frame_unref(m_decodedFrame);
            continue;
        }

        const int planeWidths[3] = {width, (width + 1) / 2, (width + 1) / 2};
        const int planeHeights[3] = {height, (height + 1) / 2, (height + 1) / 2};
        for (int plane = 0; plane < 3; ++plane) {
            const int bytesPerRow = std::min(planeWidths[plane],
                                             videoFrame.bytesPerLine(plane));
            for (int row = 0; row < planeHeights[plane]; ++row) {
                std::memcpy(videoFrame.bits(plane) + row * videoFrame.bytesPerLine(plane),
                            m_decodedFrame->data[plane] + row * m_decodedFrame->linesize[plane],
                            static_cast<std::size_t>(bytesPerRow));
            }
        }
        videoFrame.unmap();

        mediaCount("decode", objectName(), "output");
        mediaValue("decode", objectName(), "output_rtp", *pts);
        const bool overflow = m_decoded.post(this, std::move(videoFrame), *pts,
            encodedFrame.track, [this](const auto &item) {
                const auto delay = std::chrono::steady_clock::now() - item.decoded;
                mediaValue("decode", objectName(), "handoff_us",
                           std::chrono::duration_cast<std::chrono::microseconds>(delay).count());
                emit frameDecoded(item.data, item.rtp);
            });
        if (overflow) mediaCount("decode", objectName(), "decoded_overflow");
        av_frame_unref(m_decodedFrame);
    }
    if (receiveResult != AVERROR(EAGAIN) && receiveResult != AVERROR_EOF) {
        mediaCount("decode", objectName(), "receive_errors");
        mediaValue("decode", objectName(), "last_error", receiveResult);
    }
}
