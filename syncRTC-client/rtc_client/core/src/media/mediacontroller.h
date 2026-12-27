#ifndef MEDIACONTROLLER_H
#define MEDIACONTROLLER_H

#include <QObject>
#include <QElapsedTimer>
#include <QString>
#include <QTimer>
#include <QVideoFrame>

#include <memory>
#include <unordered_map>

class QJsonObject;
class QVideoSink;
class MediaDeviceCapture;
class RemoteMediaReceiver;
class RemoteVideoRenderer;
class AudioEncodeWorker;
class VideoEncodeWorker;
class RtcTransportWorker;
class QThread;

class MediaController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool cameraEnabled READ cameraEnabled NOTIFY cameraEnabledChanged)
    Q_PROPERTY(bool microphoneEnabled READ microphoneEnabled NOTIFY microphoneEnabledChanged)
    Q_PROPERTY(bool localVideoAvailable READ localVideoAvailable
               NOTIFY localVideoAvailableChanged)
    Q_PROPERTY(QString mediaQualityState READ mediaQualityState NOTIFY mediaQualityChanged)
    Q_PROPERTY(double mediaRttMs READ mediaRttMs NOTIFY mediaQualityChanged)
    Q_PROPERTY(double mediaDelayMs READ mediaDelayMs NOTIFY mediaQualityChanged)
    Q_PROPERTY(int mediaRttAgeSeconds READ mediaRttAgeSeconds NOTIFY mediaQualityChanged)
public:
    explicit MediaController(QObject *parent = nullptr);
    ~MediaController() override;

    bool cameraEnabled() const { return m_cameraEnabled; }
    bool microphoneEnabled() const { return m_microphoneEnabled; }
    bool localVideoAvailable() const;
    QString mediaQualityState() const { return m_mediaQualityState; }
    double mediaRttMs() const { return m_mediaRttMs; }
    // 仅在路径近似对称时估算本端到媒体服务器的单程网络耗时。
    double mediaDelayMs() const { return m_mediaRttMs >= 0.0 ? m_mediaRttMs / 2.0 : -1.0; }
    int mediaRttAgeSeconds() const { return m_mediaRttAgeSeconds; }

    Q_INVOKABLE void requestOpenCamera(const QString &meetingId);
    Q_INVOKABLE void requestCloseCamera(const QString &meetingId);
    Q_INVOKABLE void requestOpenMicrophone();
    Q_INVOKABLE void requestCloseMicrophone();
    Q_INVOKABLE void requestStopAll();

    Q_INVOKABLE bool applyMediaAnswer(const QJsonObject &json);
    Q_INVOKABLE bool applyMediaOffer(const QJsonObject &json);
    Q_INVOKABLE bool applyMediaCandidate(const QJsonObject &json);
    Q_INVOKABLE bool applyMediaQuality(const QJsonObject &json);
    // VideoOutput.videoSink 是只读对象，QML 创建成员画面后将它交给这里完成 UID 绑定。
    Q_INVOKABLE void bindLocalVideoSink(QObject *sinkObject);
    Q_INVOKABLE void unbindLocalVideoSink(QObject *sinkObject);
    Q_INVOKABLE void bindRemoteVideoSink(int publisherUid, QObject *sinkObject);
    Q_INVOKABLE void unbindRemoteVideoSink(int publisherUid, QObject *sinkObject);

signals:
    void cameraEnabledChanged();
    void microphoneEnabledChanged();
    void localVideoAvailableChanged();
    void mediaQualityChanged();
    void mediaError(const QString &message);
    // 视频已经根据对应成员的音频主时钟完成调度，上层可直接交给 QVideoSink 显示。
    void remoteVideoFrameReady(int publisherUid, const QVideoFrame &frame);

private:
    void slotLocalOfferReady(const QString &meetingId, const QString &sdp);
    void slotLocalAnswerReady(const QString &meetingId, const QString &sdp);
    void slotLocalCandidateReady(const QString &meetingId, const QString &candidate,
                                 const QString &mid);
    void slotRemoteVideoEncodedFrameReady(int publisherUid, const QByteArray &frame,
                                           quint32 rtpTimestamp);
    void slotRemoteAudioEncodedFrameReady(int publisherUid, const QByteArray &frame,
                                           quint32 rtpTimestamp);
    void slotAudioPcmDataCaptured(const QByteArray &pcmData);
    void slotVideoFrameCaptured(const QVideoFrame &frame);
    void slotMediaRttUpdated(double rttMs);
    void refreshMediaRttState();
    void startMediaQualitySession(const QString &meetingId);
    void resetMediaQuality(const QString &state);
    RemoteMediaReceiver *receiverFor(int publisherUid);

    std::unique_ptr<MediaDeviceCapture> m_deviceCapture;
    std::unique_ptr<QThread> m_rtcTransportThread;
    RtcTransportWorker *m_rtcTransportWorker = nullptr;
    std::unique_ptr<QThread> m_audioEncodeThread;
    AudioEncodeWorker *m_audioEncodeWorker = nullptr;
    std::unique_ptr<QThread> m_videoEncodeThread;
    VideoEncodeWorker *m_videoEncodeWorker = nullptr;
    std::unique_ptr<RemoteVideoRenderer> m_videoRenderer;
    std::unordered_map<int, std::unique_ptr<RemoteMediaReceiver>> m_remoteReceivers;
    bool m_cameraEnabled = false;
    bool m_microphoneEnabled = false;
    // 停止后丢弃已排队的旧信令和远端帧；自动重建与完整媒体代次另行实现。
    bool m_mediaStopped = true;
    QString m_activeMeetingId;
    QString m_mediaQualityState = QStringLiteral("media_disabled");
    double m_mediaRttMs = -1.0;
    int m_mediaRttAgeSeconds = -1;
    quint64 m_qualityGeneration = 0;
    qint64 m_serverSampleSequence = 0;
    QElapsedTimer m_mediaRttFreshness;
    QTimer m_mediaQualityTimer;
};

#endif // MEDIACONTROLLER_H
