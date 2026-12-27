#ifndef MEDIADIAGNOSTICS_H
#define MEDIADIAGNOSTICS_H

#include <QString>
#include <QtGlobal>

// 所有线程只更新少量计数，由主线程每秒汇总。日志只记录媒体元数据，不写 SDP、凭据或媒体内容。
void initializeMediaDiagnostics(const QString &directory, const QString &build);
QString mediaDiagnosticLogFile();
void mediaCount(const char *stage, const QString &stream, const char *counter, qint64 amount = 1);
void mediaValue(const char *stage, const QString &stream, const char *name, qint64 value);
void flushMediaDiagnostics();

#endif
