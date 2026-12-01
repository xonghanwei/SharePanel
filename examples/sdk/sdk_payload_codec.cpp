#include <algorithm>
#include <iostream>
#include <memory>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

class PrefixPayloadCodec final : public sc::sdk::PayloadDatasetCodec {
public:
    sc::Result<sc::Bytes> encode(
        const sc::sdk::PayloadDataset& payload) const override {
        auto sections = delegate_.encodeSections(payload);
        if (!sections.ok()) {
            return {sections.error, {}};
        }

        sc::Bytes out = prefix();
        out.insert(out.end(), sections.value.begin(), sections.value.end());
        return {sc::ErrorCode::Ok, std::move(out)};
    }

    sc::Result<sc::sdk::PayloadDataset> decode(
        const sc::Bytes& wirePayload) const override {
        const sc::Bytes magic = prefix();
        if (wirePayload.size() < magic.size() ||
            !std::equal(magic.begin(), magic.end(), wirePayload.begin())) {
            return {sc::ErrorCode::InvalidPayload, {}};
        }

        const sc::Bytes sections(wirePayload.begin() + magic.size(),
                                 wirePayload.end());
        auto decoded = delegate_.decodeSections(sections);
        if (!decoded.ok()) {
            return {decoded.error, {}};
        }
        decoded.value.header.magic = sc::kPayloadMagic;
        decoded.value.header.version = sc::kPayloadVersion;
        return decoded;
    }

    sc::Result<sc::Bytes> encodeSections(
        const sc::sdk::PayloadDataset& payload) const override {
        return delegate_.encodeSections(payload);
    }

    sc::Result<sc::sdk::PayloadDataset> decodeSections(
        const sc::Bytes& sectionsWire) const override {
        return delegate_.decodeSections(sectionsWire);
    }

private:
    static sc::Bytes prefix() {
        return sc::Bytes{'S', 'P', 'C', '1'};
    }

    sc::sdk::DefaultPayloadDatasetCodec delegate_;
};

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    auto payloadCodec = std::make_shared<PrefixPayloadCodec>();

    UdpServerOptions serverOptions;
    serverOptions.port = 19007;
    serverOptions.payloadCodec = payloadCodec;
    serverOptions.messageHandler = [](const sc::Message& message,
                                      const std::string&,
                                      std::uint16_t) {
        const auto& sections = message.businessPayload.sections;
        const auto body = std::find_if(
            sections.begin(), sections.end(),
            [](const sc::sdk::PayloadDatasetSection& section) {
                return section.header.tag ==
                       static_cast<std::uint16_t>(sc::PayloadSectionTag::Body);
            });
        if (body == sections.end()) {
            return;
        }
        std::cout << "server received dataset body=" << textOf(body->value)
                  << std::endl;
    };

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed: " << serverResult.message << std::endl;
        return 1;
    }

    UdpClientOptions clientOptions;
    clientOptions.clientId = 91;
    clientOptions.serverPort = serverOptions.port;
    clientOptions.payloadCodec = payloadCodec;

    ClientHandle client;
    auto clientResult = SharePanelSdk::connectUdpClient(clientOptions, &client);
    if (!clientResult.ok()) {
        std::cerr << "client connect failed: " << clientResult.message
                  << std::endl;
        return 2;
    }

    QTimer::singleShot(100, [&]() {
        auto dataset = SharePanelSdk::makePayloadDataset(
            std::string("custom wire format"), sc::PayloadEncoding::Raw);

        sc::sdk::PayloadDatasetSection meta;
        meta.header.tag = static_cast<std::uint16_t>(sc::PayloadSectionTag::Meta);
        meta.header.flags = sc::SectionCritical | sc::SectionInline;
        meta.value = sc::Bytes{'v', '1'};
        meta.header.length = static_cast<std::uint32_t>(meta.value.size());
        dataset.sections.insert(dataset.sections.begin(), meta);
        dataset.header.encoding = static_cast<std::uint8_t>(sc::PayloadEncoding::Raw);

        const auto sendResult = client.publish(dataset);
        if (!sendResult.ok()) {
            std::cerr << "publish dataset failed: " << sendResult.message
                      << std::endl;
        }
    });

    QTimer::singleShot(1000, [&]() {
        client.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
