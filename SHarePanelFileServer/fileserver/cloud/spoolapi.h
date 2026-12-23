#pragma once

#include <QJsonObject>
#include <QString>
#include <QSslConfiguration>
#include <QVector>

#include "cloudconfig.h"
#include "metadb.h"

class QAbstractSocket;
class QTcpServer;
class RelayServer;
class SpoolStore;

/**
 * 暂存 REST 与管理接口（HTTP/1.1，短连接）：
 *   --spool-port 9701：/healthz、/metrics、/v1/spool^*（0 表示不启动）
 *   --admin-port 0：/admin^*（默认不监听；只监听 127.0.0.1）
 *
 * 鉴权：Authorization: FSSN sn=<SN>, ts=<毫秒>, mac=<HMAC-SHA256>
 *   mac = HMAC(token, "fsrest1:" + sn + ":" + METHOD + ":" + path + ":" + ts)
 * /healthz 与 /metrics 不鉴权（只读、不含文件内容）。
 */
class SpoolApi : public QObject
{
    Q_OBJECT

public:
    SpoolApi(const CloudConfig &config, MetaDb *db, SpoolStore *store, RelayServer *relay,
             bool admin, QObject *parent = nullptr);
    ~SpoolApi() override;

    bool start(quint16 port, const QString &bindAddress, QString *error);
    void stop();

private:
    struct Conn;

    void acceptDescriptor(qintptr descriptor);
    void onReadyRead(Conn *conn);
    void dispatch(Conn *conn, const QString &method, const QString &path,
                  const QHash<QString, QString> &query, const QByteArray &body);
    void handleSpool(Conn *conn, const QString &method, const QString &path,
                     const QHash<QString, QString> &query, const QByteArray &body);
    void handleAdmin(Conn *conn, const QString &method, const QString &path,
                     const QHash<QString, QString> &query, const QByteArray &body);
    bool authenticate(Conn *conn, const QString &method, const QString &path, QString *sn,
                      QString *error) const;

    void respond(Conn *conn, int status, const QByteArray &body, const QString &contentType);
    void respondJson(Conn *conn, int status, const QJsonObject &object);
    void respondError(Conn *conn, int status, const QString &code, const QString &message);
    void finish(Conn *conn);

    CloudConfig m_config;
    MetaDb *m_db = nullptr;
    SpoolStore *m_store = nullptr;
    RelayServer *m_relay = nullptr;
    bool m_admin = false;
    quint16 m_port = 0;
    QTcpServer *m_server = nullptr;
    QSslConfiguration m_sslConfig;
    bool m_tls = false;
    QVector<Conn *> m_conns;
};
