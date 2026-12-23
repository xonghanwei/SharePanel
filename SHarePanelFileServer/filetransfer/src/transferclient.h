#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonObject>
#include <QObject>

#include "clioptions.h"

class QTcpSocket;
class QTimer;

/** 主动发起传输：send（推送）与 pull（拉取）共用同一套连接/收发状态机 */
class TransferClient : public QObject
{
    Q_OBJECT
public:
    explicit TransferClient(const CliOptions &options, QObject *parent = nullptr);

    void start();

    /** 中止传输：结束时会发出 finished(7, "传输已中止")，重复调用不会再发 */
    void abortTransfer();
    bool isFinished() const;

signals:
    void finished(int exitCode, const QString &summary);
    /** 进度（已节流为 250ms）；transferred 为已传字节，total 为文件大小 */
    void progress(qint64 transferred, qint64 total, double bytesPerSecond);

private slots:
    void onConnected();
    void onReadyRead();
    void onBytesWritten(qint64 bytes);
    void onDisconnected();
    void onIdleTimeout();

private:
    enum class State { Idle, Connecting, WaitReady, Sending, WaitFinal, Receiving };

    void processBuffer();
    bool handleMessage(const QJsonObject &obj);
    void handleReady(const QJsonObject &obj);
    void handleData(const QJsonObject &obj);
    void handleOk(const QJsonObject &obj);
    void handleError(const QJsonObject &obj);
    bool writeChunk(const QByteArray &chunk);
    void pumpSend();
    void updateProgress(bool force = false);
    void noteActivity();
    void fail(int exitCode, const QString &summary);
    void succeed(const QString &summary);

private:
    const CliOptions m_options;
    QTcpSocket *m_socket = nullptr;
    QTimer *m_idle = nullptr;
    QFile m_file;
    QByteArray m_buffer;

    State m_state = State::Idle;
    bool m_isSend = false;
    bool m_finished = false;

    QString m_id;
    QString m_destPath;   // send：远端相对路径；pull：本地保存绝对路径
    QString m_partPath;   // pull：本地临时文件
    QString m_sendSha;
    QString m_receiveSha;

    qint64 m_size = 0;
    qint64 m_written = 0;
    qint64 m_startBytes = 0;
    qint64 m_payloadRemaining = 0;
    qint64 m_requestedOffset = 0;
    qint64 m_sendSeq = 0;

    QElapsedTimer m_started;
    qint64 m_lastProgressMs = 0;
    bool m_progressShown = false;
};
