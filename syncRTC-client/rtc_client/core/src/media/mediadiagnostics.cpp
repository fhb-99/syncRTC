#include "mediadiagnostics.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QUuid>

#include <mutex>
#include <cstdio>
#ifdef Q_OS_ANDROID
#include <android/log.h>
#endif

namespace {
struct StreamStats {
    QString stage;
    QString stream;
    QMap<QString, qint64> counts;
    QMap<QString, qint64> totals;
    QMap<QString, qint64> values;
    qint64 updatedMs = 0;
};

struct DiagnosticState {
    QElapsedTimer clock;
    std::mutex statsMutex;
    QMap<QString, StreamStats> streams;
    qint64 lastFlushMs = 0;
    std::mutex fileMutex;
    QFile file;
    QString run = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QtMessageHandler previousHandler = nullptr;
    bool installed = false;
    DiagnosticState() { clock.start(); }
};

DiagnosticState &state()
{
    // 保持到进程结束，避免 Qt/RTC 线程退出时继续记录日志而访问已析构的静态对象。
    static auto *instance = new DiagnosticState;
    return *instance;
}

void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    auto &s = state();
    // 仅持久化本功能自己的白名单标签，不采集登录响应、聊天或第三方库的任意输出。
    if (message.startsWith("[media-") || message.startsWith("[diag-")) {
        const QByteArray line = QString("%1 mono_ms=%2 pid=%3 run=%4 %5\n")
            .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs))
            .arg(s.clock.elapsed()).arg(QCoreApplication::applicationPid()).arg(s.run, message).toUtf8();
        std::lock_guard<std::mutex> lock(s.fileMutex);
        if (s.file.isOpen()) {
            // 最多保留当前文件与两个历史分卷，各约 4 MiB，避免测试日志无限占用磁盘。
            if (s.file.size() + line.size() > 4 * 1024 * 1024) {
                const QString path = s.file.fileName();
                s.file.close();
                QFile::remove(path + ".2");
                QFile::rename(path + ".1", path + ".2");
                QFile::rename(path, path + ".1");
                s.file.open(QIODevice::WriteOnly | QIODevice::Append);
            }
            s.file.write(line);
            s.file.flush();
        }
    }
    if (s.previousHandler) {
        s.previousHandler(type, context, message);
    } else {
        const QByteArray formatted = qFormatLogMessage(type, context, message).toUtf8();
#ifdef Q_OS_ANDROID
        const int priority = type == QtFatalMsg ? ANDROID_LOG_FATAL
            : type == QtCriticalMsg ? ANDROID_LOG_ERROR
            : type == QtWarningMsg ? ANDROID_LOG_WARN
            : type == QtDebugMsg ? ANDROID_LOG_DEBUG : ANDROID_LOG_INFO;
        __android_log_write(priority, "SyncRTC", formatted.constData());
#else
        std::fprintf(stderr, "%s\n", formatted.constData());
#endif
    }
}

StreamStats &streamStats(DiagnosticState &s, const char *stage, const QString &stream)
{
    const QString key = QString::fromLatin1(stage) + '/' + stream;
    if (!s.streams.contains(key) && s.streams.size() >= 256) {
        auto oldest = s.streams.begin();
        for (auto it = s.streams.begin(); it != s.streams.end(); ++it) {
            if (it->updatedMs < oldest->updatedMs) oldest = it;
        }
        s.streams.erase(oldest);
    }
    auto &entry = s.streams[key];
    entry.stage = QString::fromLatin1(stage);
    entry.stream = stream;
    entry.updatedMs = s.clock.elapsed();
    return entry;
}

QJsonObject jsonValues(const QMap<QString, qint64> &values)
{
    QJsonObject result;
    for (auto it = values.cbegin(); it != values.cend(); ++it) result[it.key()] = it.value();
    return result;
}
}

void initializeMediaDiagnostics(const QString &directory, const QString &build)
{
    auto &s = state();
    if (s.installed) return;
    QDir().mkpath(directory);
    s.file.setFileName(QDir(directory).filePath("media-diagnostics.log"));
    s.file.open(QIODevice::WriteOnly | QIODevice::Append);
    s.previousHandler = qInstallMessageHandler(messageHandler);
    s.installed = true;
    qInfo().noquote() << "[diag-start] build=" << build << "qt=" << qVersion()
                      << "file=" << s.file.fileName() << "file_open=" << s.file.isOpen();
}

QString mediaDiagnosticLogFile()
{
    return state().file.fileName();
}

void mediaCount(const char *stage, const QString &stream, const char *counter, qint64 amount)
{
    auto &s = state();
    std::lock_guard<std::mutex> lock(s.statsMutex);
    auto &entry = streamStats(s, stage, stream);
    entry.counts[QString::fromLatin1(counter)] += amount;
    entry.totals[QString::fromLatin1(counter)] += amount;
}

void mediaValue(const char *stage, const QString &stream, const char *name, qint64 value)
{
    auto &s = state();
    std::lock_guard<std::mutex> lock(s.statsMutex);
    streamStats(s, stage, stream).values[QString::fromLatin1(name)] = value;
}

void flushMediaDiagnostics()
{
    auto &s = state();
    QMap<QString, StreamStats> snapshot;
    qint64 now, interval;
    {
        std::lock_guard<std::mutex> lock(s.statsMutex);
        now = s.clock.elapsed();
        interval = now - s.lastFlushMs;
        s.lastFlushMs = now;
        snapshot = s.streams;
        // 保留键，后续冻结时仍输出 0；否则无法区分停止收帧与漏采日志。
        for (auto &entry : s.streams) for (auto &count : entry.counts) count = 0;
    }
    qInfo().noquote() << "[diag-tick] interval_ms=" << interval;
    for (const auto &entry : snapshot) {
        QJsonObject row{{"stage", entry.stage}, {"stream", entry.stream},
                        {"interval_ms", interval}, {"idle_ms", now-entry.updatedMs},
                        {"counts", jsonValues(entry.counts)}, {"totals", jsonValues(entry.totals)},
                        {"values", jsonValues(entry.values)}};
        qInfo().noquote() << "[media-stats]" << QJsonDocument(row).toJson(QJsonDocument::Compact);
    }
}
