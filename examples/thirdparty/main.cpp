#include <iostream>
#include <thread>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"

using namespace sc;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    LocalServer server;
    if (!server.start(9001)) {
        std::cerr << "failed to start server" << std::endl;
        return 1;
    }

    LocalClient clientA(10, {10});
    LocalClient clientB(11, {11});

    clientB.setMessageHandler([](const Message& message) {
        const auto& body = message.businessPayload.sections[0].value;
        std::cout << "client 11 received " << body.size() << " bytes, seq="
                  << message.header.seq << std::endl;
    });

    clientA.start(0);
    clientB.start(0);
    clientA.connectToServer("127.0.0.1", 9001);
    clientB.connectToServer("127.0.0.1", 9001);

    QTimer::singleShot(200, [&]() {
        Bytes payload = BusinessPayloadCodec::makeSimple(Bytes(1024, 0x5A)).sections[0].value;
        clientA.send(payload,
                     DeliveryMode::Unicast,
                     11,
                     0,
                     11,
                     QosLevel::AckNack,
                     6);
    });

    QTimer::singleShot(1000, &app, &QCoreApplication::quit);
    return app.exec();
}
