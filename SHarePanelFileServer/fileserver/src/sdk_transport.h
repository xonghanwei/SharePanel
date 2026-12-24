#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <functional>
#include <utility>
#include <vector>

#include "SharePanel/File/FileTransferProtocol.h"

class QTcpSocket;

/**
 * SharePanelClientSdk 文件传输适配层。
 *
 * 复用 FileServer 现有 QTcpServer 监听与阻塞 I/O，把自定义 v3 行协议的数据面
 * 替换为 SharePanelClientSdk 的传输组件：
 *   TCP 帧 = 4 字节大端长度（TcpFrame::encode）
 *   载荷   = FileTransferCodec::encode/decode（core Message + BusinessPayload
 *             Meta/Body，application=filetransfer，Body=FileBlockCodec 报文）
 *
 * 可选 --auth-key 的 hello / challenge / auth / hello_ok 握手仍保留为 JSON 行前导，
 * 首帧以 '{' 开头时按前导处理，其余按 SDK 长度前缀帧处理。
 *
 * 向上的 InboundSession / OutboundTask 仍使用 v3 QJsonObject + 原始负载，因此
 * 文件 IO、断点续传、块位图、限速、配额、HTTP/WebUI 与 CLI 逻辑保持不变。
 */
class SdkFileTransport
{
public:
    using WaitForData = std::function<bool(QString *, QString *)>;
    using FlushSocket = std::function<bool(QString *)>;
    using WriteBytes = std::function<bool(const QByteArray &, QString *)>;
    using Throttle = std::function<void(qint64)>;

    SdkFileTransport() = default;
    SdkFileTransport(QTcpSocket *socket,
                     const QString &selfGuid,
                     WaitForData waitForData,
                     FlushSocket flushSocket,
                     WriteBytes writeBytes,
                     Throttle throttle = nullptr);

    void setPeerGuid(const QString &guid) { m_peerGuid = guid; }
    QString peerGuid() const { return m_peerGuid; }
    QString selfGuid() const { return m_selfGuid; }
    QTcpSocket *socket() const { return m_socket; }

    /** 读取一帧：返回 v3 语义的 QJsonObject 与原始负载（数据帧可用）。 */
    bool readFrame(QJsonObject *obj, QByteArray *payload, QString *code, QString *message);
    /** 发送一帧：把 v3 语义对象与负载编码为 SDK 传输帧。 */
    bool writeFrame(const QJsonObject &obj, const QByteArray &payload, QString *error);

    /** 重置单连接接收缓冲与传输上下文（新尝试/新请求前调用）。 */
    void reset();

    /** 是否属于鉴权前导帧（不走 SDK 编解码）。 */
    static bool isAuthFrame(const QJsonObject &obj);
    /** 由主机名 + 节点名派生的稳定本地 GUID（用于 SDK 路由元信息）。 */
    static QString defaultLocalGuid(const QString &nodeName = QString());

private:
    struct Frame {
        QJsonObject obj;
        QByteArray payload;
    };
    struct TransferContext {
        quint64 totalSize = 0;
        quint32 chunkSize = 0;
        bool pull = false;
    };

    bool ensureBuffered(QString *code, QString *message);
    void compactRx();
    bool readLegacyLine(QJsonObject *obj, QByteArray *payload, QString *code, QString *message);
    bool readSdkFrame(QJsonObject *obj, QByteArray *payload, QString *code, QString *message);
    void rememberContext(const QJsonObject &obj);
    bool fromSdkMessage(const sc::filetransfer::FileTransferMessage &src,
                        QJsonObject *obj, QByteArray *payload, QString *error);
    bool toSdkMessage(const QJsonObject &obj, const QByteArray &payload,
                      sc::filetransfer::FileTransferMessage *out, QString *error);

    QTcpSocket *m_socket = nullptr;
    QString m_selfGuid;
    QString m_peerGuid;
    WaitForData m_waitForData;
    FlushSocket m_flushSocket;
    WriteBytes m_writeBytes;
    Throttle m_throttle;

    QByteArray m_rx;
    int m_rxPos = 0;
    bool m_legacy = false; // 对端使用旧 v3 行协议时自动切换（保持向后兼容）
    QString m_transferId;
    TransferContext m_context;
    std::vector<Frame> m_pending;
};
