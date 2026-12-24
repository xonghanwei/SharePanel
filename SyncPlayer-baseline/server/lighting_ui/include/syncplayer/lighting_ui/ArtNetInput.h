#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>

#include "syncplayer/lighting_ui/IDmxInput.h"

class QElapsedTimer;
class QUdpSocket;

namespace syncplayer::lighting_ui {

// Art-Net (ArtDMX, OpCode 0x5000) UDP 输入。
// 只缓存每个 Universe 的最新 DMX，不做帧率整形；由录制会话按素材位置采样。
class ArtNetInput final : public QObject, public IDmxInput {
    Q_OBJECT

public:
    explicit ArtNetInput(QObject* parent = nullptr);
    ~ArtNetInput() override;

    // universes 为空表示接收全部 Universe；录制时由调用方保证非空。
    bool start(const QString& bindAddress, quint16 port,
               const QList<quint16>& universes, QString* detail);
    void stop();

    bool isRunning() const noexcept { return socket_ != nullptr; }
    QString lastError() const { return lastError_; }

    bool hasData() const override;
    QByteArray latest(quint16 universe) const override;
    ArtNetInputStats stats() const override;

    // 解析单个 ArtDMX 包；测试与复用入口。
    static bool parseArtDmx(const QByteArray& datagram, quint16* universe,
                            QByteArray* dmx, QString* detail = nullptr);

signals:
    void dataArrived(quint16 universe);
    void statsChanged();

private slots:
    void onReadyRead();

private:
    void updateRate();

    QUdpSocket* socket_ = nullptr;
    QList<quint16> universes_;
    QHash<quint16, QByteArray> cache_;
    QHash<quint16, qint64> lastArrivalMs_;
    ArtNetInputStats stats_;
    QElapsedTimer* rateTimer_ = nullptr;
    quint64 ratePackets_ = 0;
    QString lastError_;
};

} // namespace syncplayer::lighting_ui
