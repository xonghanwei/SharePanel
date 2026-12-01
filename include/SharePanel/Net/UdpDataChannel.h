#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <QObject>

#include "SharePanel/Core/Types.h"

namespace sc {

class UdpDataChannelPrivate;

class UdpDataChannel final : public QObject {
public:
    using DatagramHandler = std::function<void(const std::string& host,
                                               std::uint16_t port,
                                               const Bytes& datagram)>;

    explicit UdpDataChannel(std::uint16_t bindPort, QObject* parent = nullptr);
    ~UdpDataChannel() override;

    bool start();
    void stop();
    bool isRunning() const;

    bool send(const std::string& host, std::uint16_t port, const Bytes& datagram);

    void setDatagramHandler(DatagramHandler handler);

    std::uint16_t localPort() const;

private:
    std::unique_ptr<UdpDataChannelPrivate> d;
};

} // namespace sc
