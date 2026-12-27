#include "mediadiagnostics.h"
#include "mediadevicecapture.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSource>
#include <QCamera>
#include <QCameraDevice>
#include <QDebug>
#include <QIODevice>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QVideoSink>

MediaDeviceCapture::MediaDeviceCapture(QObject *parent)
    : QObject(parent),
      m_captureSession(std::make_unique<QMediaCaptureSession>())
{
}

MediaDeviceCapture::~MediaDeviceCapture()
{
    stopAll();
}

bool MediaDeviceCapture::startCamera()
{
    if (m_camera) {
        return true;
    }

    QCameraDevice device;
#ifdef Q_OS_ANDROID
    // Android 默认选择屏幕同侧的自拍摄像头；没有前摄时提示失败，不静默拍摄背面环境。
    const auto videoInputs = QMediaDevices::videoInputs();
    for (const QCameraDevice &candidate : videoInputs) {
        qInfo() << "[media-camera-device] position=" << int(candidate.position())
                << "description=" << candidate.description();
        if (candidate.position() == QCameraDevice::FrontFace) {
            device = candidate;
            break;
        }
    }
#else
    device = QMediaDevices::defaultVideoInput();
#endif
    if (device.isNull()) {
        qWarning() << "[media-camera-error] No front camera device available";
        return false;
    }

    m_videoSink = std::make_unique<QVideoSink>();
    connect(m_videoSink.get(), &QVideoSink::videoFrameChanged,
            this, [this](const QVideoFrame &frame) {
        mediaCount("capture", "local", "frames");
        mediaValue("capture", "local", "width", frame.width());
        mediaValue("capture", "local", "height", frame.height());
        mediaValue("capture", "local", "pixel_format", int(frame.pixelFormat()));
        mediaValue("capture", "local", "capture_pts_us", frame.startTime());
        emit videoFrameCaptured(frame);
    });

    qInfo() << "[media-camera-selected] position=" << int(device.position())
            << "description=" << device.description();
    m_camera = std::make_unique<QCamera>(device);
    connect(m_camera.get(), &QCamera::errorOccurred, this,
            [](QCamera::Error error, const QString &message) {
        qWarning() << "[media-camera-error] code=" << int(error) << "message=" << message;
    });
    connect(m_camera.get(), &QCamera::activeChanged, this, [](bool active) {
        qInfo() << "[media-camera-active] active=" << active;
    });
    m_captureSession->setCamera(m_camera.get());
    m_captureSession->setVideoSink(m_videoSink.get());

    // QVideoSink 只负责把摄像头帧交给 MediaController。
    // 后续会按“像素格式转换 -> H.264编码 -> RTP封装 -> WebRTC视频Track”的顺序发送到MediaServer。
    m_camera->start();
    return true;
}

void MediaDeviceCapture::stopCamera()
{
    if (!m_camera) {
        return;
    }

    qInfo() << "[media-camera-stop]";
    m_camera->stop();
    m_captureSession->setCamera(nullptr);
    m_captureSession->setVideoSink(nullptr);
    m_camera.reset();
    m_videoSink.reset();
}

bool MediaDeviceCapture::startMicrophone()
{
    if (m_audioSource) {
        return true;
    }

    const QAudioDevice device = QMediaDevices::defaultAudioInput();
    if (device.isNull()) {
        qWarning() << "No microphone device available";
        return false;
    }

    QAudioFormat format;
    format.setSampleRate(48000);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    if (!device.isFormatSupported(format)) {
        qWarning() << "Microphone does not support 48000Hz mono Int16 PCM";
        return false;
    }

    m_audioSource = std::make_unique<QAudioSource>(device, format);
    m_audioDevice = m_audioSource->start();
    if (!m_audioDevice) {
        m_audioSource.reset();
        return false;
    }

    // readyRead 每次拿到的数据长度不固定，先把 PCM 交给 MediaController。
    // 后续 AudioEncodeWorker 会在独立线程中按 20ms 切片，完成 Opus 编码和 RTP 封装；
    // 完成的 RTP 包再交给专用 RTC 传输线程写入音频 Track，采集回调不直接触碰网络对象。
    connect(m_audioDevice, &QIODevice::readyRead, this, [this]() {
        if (m_audioDevice) {
            // readAll() 读到的是麦克风采集出的 PCM 原始音频数据，还没有经过压缩编码。
            emit audioPcmDataCaptured(m_audioDevice->readAll());
        }
    });
    return true;
}

void MediaDeviceCapture::stopMicrophone()
{
    if (!m_audioSource) {
        return;
    }

    m_audioSource->stop();
    m_audioSource.reset();
    m_audioDevice = nullptr;
}

void MediaDeviceCapture::stopAll()
{
    stopMicrophone();
    stopCamera();
}
