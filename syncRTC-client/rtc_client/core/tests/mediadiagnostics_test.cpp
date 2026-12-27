#include <QtTest>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <thread>
#include <vector>
#include "../src/media/mediadiagnostics.h"

class MediaDiagnosticsTest : public QObject
{
    Q_OBJECT
private slots:
    void concurrentCountersRemainAccurateAndIdleIsVisible()
    {
        // 日志证据留在测试工作目录，避免写入用户应用目录。
        QTemporaryDir directory(QDir::currentPath() + "/diagnostics-test-XXXXXX");
        QVERIFY(directory.isValid());
        directory.setAutoRemove(false);
        initializeMediaDiagnostics(directory.path(), "test-build");
        qInfo() << "unrelated-private-message-sentinel";
        std::vector<std::thread> writers;
        for (int n = 0; n < 8; ++n) writers.emplace_back([] {
            for (int i = 0; i < 1000; ++i) mediaCount("test", "stream", "frames");
        });
        for (auto &writer : writers) writer.join();
        flushMediaDiagnostics();
        flushMediaDiagnostics();
        QFile file(mediaDiagnosticLogFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        QVERIFY(!bytes.contains("unrelated-private-message-sentinel"));
        QList<QJsonObject> samples;
        for (const auto &line : bytes.split('\n')) {
            const int index = line.indexOf("[media-stats] ");
            if (index >= 0) samples.append(QJsonDocument::fromJson(line.mid(index + 14)).object());
        }
        QCOMPARE(samples.size(), 2);
        QCOMPARE(samples[0]["counts"].toObject()["frames"].toInteger(), qint64(8000));
        QCOMPARE(samples[1]["counts"].toObject()["frames"].toInteger(), qint64(0));
        QCOMPARE(samples[1]["totals"].toObject()["frames"].toInteger(), qint64(8000));
        QVERIFY(bytes.contains("pid="));
        QVERIFY(bytes.contains("run="));
    }
};
QTEST_GUILESS_MAIN(MediaDiagnosticsTest)
#include "mediadiagnostics_test.moc"
