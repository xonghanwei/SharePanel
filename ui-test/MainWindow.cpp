#include "MainWindow.h"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/SDK/SharePanelSdk.h"

using namespace sc;

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent) {
    buildUi();
    appendLog("SharePanel UI test console ready");
}

MainWindow::~MainWindow() = default;

void MainWindow::buildUi() {
    setWindowTitle("SharePanel Protocol Test Console");
    resize(1100, 760);

    auto* root = new QWidget(this);
    auto* rootLayout = new QVBoxLayout(root);

    auto* serverBox = new QGroupBox("Local Server");
    auto* serverLayout = new QHBoxLayout(serverBox);
    ui.serverPort = new QSpinBox();
    ui.serverPort->setRange(1024, 65535);
    ui.serverPort->setValue(9001);
    ui.startServerButton = new QPushButton("Start Server");
    ui.stopServerButton = new QPushButton("Stop Server");
    ui.serverState = new QLabel("stopped");
    serverLayout->addWidget(new QLabel("Port"));
    serverLayout->addWidget(ui.serverPort);
    serverLayout->addWidget(ui.startServerButton);
    serverLayout->addWidget(ui.stopServerButton);
    serverLayout->addWidget(ui.serverState);
    serverLayout->addStretch(1);

    auto* clientBox = new QGroupBox("Clients");
    auto* clientLayout = new QGridLayout(clientBox);
    ui.connectA = new QPushButton("Connect Client A (id=10)");
    ui.connectB = new QPushButton("Connect Client B (id=11)");
    ui.scopeA = new QLineEdit("10,100");
    ui.scopeB = new QLineEdit("11,200");
    clientLayout->addWidget(ui.connectA, 0, 0);
    clientLayout->addWidget(new QLabel("scopeIds"), 0, 1);
    clientLayout->addWidget(ui.scopeA, 0, 2);
    clientLayout->addWidget(ui.connectB, 1, 0);
    clientLayout->addWidget(new QLabel("scopeIds"), 1, 1);
    clientLayout->addWidget(ui.scopeB, 1, 2);

    auto* sendBox = new QGroupBox("Send Test");
    auto* sendLayout = new QGridLayout(sendBox);
    ui.deliveryMode = new QComboBox();
    ui.deliveryMode->addItem("Unicast", static_cast<int>(DeliveryMode::Unicast));
    ui.deliveryMode->addItem("Broadcast", static_cast<int>(DeliveryMode::Broadcast));
    ui.deliveryMode->addItem("Multicast", static_cast<int>(DeliveryMode::Multicast));

    ui.targetId = new QSpinBox();
    ui.targetId->setRange(0, 100000);
    ui.targetId->setValue(11);

    ui.groupId = new QSpinBox();
    ui.groupId->setRange(0, 100000);
    ui.groupId->setValue(2);

    ui.destinationId = new QSpinBox();
    ui.destinationId->setRange(0, 100000);
    ui.destinationId->setValue(11);

    ui.payloadSize = new QComboBox();
    ui.payloadSize->addItem("256 B", 256);
    ui.payloadSize->addItem("1 KB", 1024);
    ui.payloadSize->addItem("4 KB", 4096);
    ui.payloadSize->addItem("16 KB", 16384);
    ui.payloadSize->setCurrentIndex(1);

    ui.messageCount = new QSpinBox();
    ui.messageCount->setRange(1, 1000000);
    ui.messageCount->setValue(100);

    ui.intervalUs = new QSpinBox();
    ui.intervalUs->setRange(1, 1000000);
    ui.intervalUs->setValue(120);

    ui.batchSize = new QSpinBox();
    ui.batchSize->setRange(1, 256);
    ui.batchSize->setValue(8);

    ui.sendButton = new QPushButton("Start Send");
    ui.stopSendButton = new QPushButton("Stop Send");

    sendLayout->addWidget(new QLabel("Delivery"), 0, 0);
    sendLayout->addWidget(ui.deliveryMode, 0, 1);
    sendLayout->addWidget(new QLabel("Target ID"), 0, 2);
    sendLayout->addWidget(ui.targetId, 0, 3);
    sendLayout->addWidget(new QLabel("Group ID"), 1, 0);
    sendLayout->addWidget(ui.groupId, 1, 1);
    sendLayout->addWidget(new QLabel("Destination ID"), 1, 2);
    sendLayout->addWidget(ui.destinationId, 1, 3);
    sendLayout->addWidget(new QLabel("Payload"), 2, 0);
    sendLayout->addWidget(ui.payloadSize, 2, 1);
    sendLayout->addWidget(new QLabel("Count"), 2, 2);
    sendLayout->addWidget(ui.messageCount, 2, 3);
    sendLayout->addWidget(new QLabel("Interval (us)"), 3, 0);
    sendLayout->addWidget(ui.intervalUs, 3, 1);
    sendLayout->addWidget(new QLabel("Batch"), 3, 2);
    sendLayout->addWidget(ui.batchSize, 3, 3);
    sendLayout->addWidget(ui.sendButton, 4, 0);
    sendLayout->addWidget(ui.stopSendButton, 4, 1);

    auto* priorityBox = new QGroupBox("Priority Competition");
    auto* priorityLayout = new QGridLayout(priorityBox);
    ui.priorityLevel = new QComboBox();
    ui.priorityLevel->addItem("L0 BestEffort", 0);
    ui.priorityLevel->addItem("L1 Normal", 1);
    ui.priorityLevel->addItem("L2 High", 2);
    ui.priorityLevel->addItem("L3 Critical", 3);
    ui.priorityLevel->setCurrentIndex(2);

    ui.priorityDataSize = new QSpinBox();
    ui.priorityDataSize->setRange(0, 1000000);
    ui.priorityDataSize->setValue(1024);

    ui.bidA = new QPushButton("Bid Client A");
    ui.bidB = new QPushButton("Bid Client B");
    ui.sendGrantedA = new QPushButton("Send Granted A");
    ui.sendGrantedB = new QPushButton("Send Granted B");

    priorityLayout->addWidget(new QLabel("Level"), 0, 0);
    priorityLayout->addWidget(ui.priorityLevel, 0, 1);
    priorityLayout->addWidget(new QLabel("Data Size"), 0, 2);
    priorityLayout->addWidget(ui.priorityDataSize, 0, 3);
    priorityLayout->addWidget(ui.bidA, 1, 0);
    priorityLayout->addWidget(ui.bidB, 1, 1);
    priorityLayout->addWidget(ui.sendGrantedA, 1, 2);
    priorityLayout->addWidget(ui.sendGrantedB, 1, 3);

    auto* fileBox = new QGroupBox("File Capability (Native SDK)");
    auto* fileLayout = new QGridLayout(fileBox);
    ui.initFileServicesButton = new QPushButton("Init Local/Peer File Services");
    ui.fileLocalRoot = new QLineEdit(QDir::currentPath() + QStringLiteral("/file-ui-local"));
    ui.filePeerRoot = new QLineEdit(QDir::currentPath() + QStringLiteral("/file-ui-peer"));
    ui.fileOperation = new QComboBox();
    const QStringList fileOperations{QStringLiteral("push"),
                                     QStringLiteral("pull"),
                                     QStringLiteral("list"),
                                     QStringLiteral("mkdir"),
                                     QStringLiteral("delete"),
                                     QStringLiteral("rmdir"),
                                     QStringLiteral("checksum"),
                                     QStringLiteral("sync")};
    for (const QString& operation : fileOperations) {
        ui.fileOperation->addItem(operation, operation);
    }
    ui.fileSource = new QLineEdit(QStringLiteral("demo/local-sample.txt"));
    ui.fileRemotePath = new QLineEdit(QStringLiteral("received/from-ui.txt"));
    ui.fileDestination = new QLineEdit(QStringLiteral("downloads/from-peer.txt"));
    ui.fileRoot = new QComboBox();
    ui.fileRoot->addItem(QStringLiteral("outgoing"), false);
    ui.fileRoot->addItem(QStringLiteral("incoming"), true);
    ui.fileSyncAction = new QComboBox();
    ui.fileSyncAction->addItem(QStringLiteral("copy"),
                               static_cast<int>(filetransfer::SyncAction::Copy));
    ui.fileSyncAction->addItem(QStringLiteral("delete"),
                               static_cast<int>(filetransfer::SyncAction::Delete));
    ui.fileSyncAction->addItem(QStringLiteral("rmdir"),
                               static_cast<int>(filetransfer::SyncAction::Rmdir));
    ui.fileSyncAction->addItem(QStringLiteral("skip"),
                               static_cast<int>(filetransfer::SyncAction::Skip));
    ui.runFileOperationButton = new QPushButton("Run File Operation");

    fileLayout->addWidget(ui.initFileServicesButton, 0, 0);
    fileLayout->addWidget(new QLabel("Local root"), 0, 1);
    fileLayout->addWidget(ui.fileLocalRoot, 0, 2);
    fileLayout->addWidget(new QLabel("Peer root"), 0, 3);
    fileLayout->addWidget(ui.filePeerRoot, 0, 4);
    fileLayout->addWidget(new QLabel("Operation"), 1, 0);
    fileLayout->addWidget(ui.fileOperation, 1, 1);
    fileLayout->addWidget(new QLabel("Root"), 1, 2);
    fileLayout->addWidget(ui.fileRoot, 1, 3);
    fileLayout->addWidget(new QLabel("Sync action"), 1, 4);
    fileLayout->addWidget(ui.fileSyncAction, 1, 5);
    fileLayout->addWidget(new QLabel("Source"), 2, 0);
    fileLayout->addWidget(ui.fileSource, 2, 1, 1, 2);
    fileLayout->addWidget(new QLabel("Remote path"), 2, 3);
    fileLayout->addWidget(ui.fileRemotePath, 2, 4, 1, 2);
    fileLayout->addWidget(new QLabel("Destination"), 3, 0);
    fileLayout->addWidget(ui.fileDestination, 3, 1, 1, 2);
    fileLayout->addWidget(ui.runFileOperationButton, 3, 4, 1, 2);

    ui.stats = new QLabel();
    ui.log = new QPlainTextEdit();
    ui.log->setReadOnly(true);

    rootLayout->addWidget(serverBox);
    rootLayout->addWidget(clientBox);
    rootLayout->addWidget(sendBox);
    rootLayout->addWidget(priorityBox);
    rootLayout->addWidget(fileBox);
    rootLayout->addWidget(ui.stats);
    rootLayout->addWidget(ui.log, 1);
    setCentralWidget(root);

    connect(ui.startServerButton, &QPushButton::clicked, this, &MainWindow::startServer);
    connect(ui.stopServerButton, &QPushButton::clicked, this, &MainWindow::stopServer);
    connect(ui.connectA, &QPushButton::clicked, this, &MainWindow::connectClients);
    connect(ui.connectB, &QPushButton::clicked, this, &MainWindow::connectClients);
    connect(ui.sendButton, &QPushButton::clicked, this, &MainWindow::startSend);
    connect(ui.stopSendButton, &QPushButton::clicked, this, &MainWindow::stopSend);
    connect(ui.bidA, &QPushButton::clicked, this, &MainWindow::requestPriorityA);
    connect(ui.bidB, &QPushButton::clicked, this, &MainWindow::requestPriorityB);
    connect(ui.sendGrantedA, &QPushButton::clicked, this, &MainWindow::sendGrantedA);
    connect(ui.sendGrantedB, &QPushButton::clicked, this, &MainWindow::sendGrantedB);
    connect(ui.initFileServicesButton, &QPushButton::clicked, this,
            &MainWindow::initFileServices);
    connect(ui.runFileOperationButton, &QPushButton::clicked, this,
            &MainWindow::runFileOperation);

    statsTimer_ = new QTimer(this);
    connect(statsTimer_, &QTimer::timeout, this, &MainWindow::refreshStats);
    statsTimer_->start(500);
    refreshStats();
}

void MainWindow::appendLog(const QString& line) {
    ui.log->appendPlainText(line);
}

QList<std::uint32_t> MainWindow::parseScopes(const QString& text) {
    QList<std::uint32_t> result;
    const auto parts = text.split(',', Qt::SkipEmptyParts);
    for (const auto& part : parts) {
        bool ok = false;
        const auto value = part.trimmed().toUInt(&ok);
        if (ok) {
            result.push_back(value);
        }
    }
    return result;
}

void MainWindow::startServer() {
    server_.setLogHandler([this](const std::string& line) {
        appendLog("[server] " + QString::fromStdString(line));
    });
    server_.setMessageHandler([this](const Message& message,
                                     const std::string&,
                                     std::uint16_t) {
        const auto& sections = message.businessPayload.sections;
        const int bytes = sections.empty()
                              ? 0
                              : static_cast<int>(sections.front().value.size());
        appendLog(QString("[server rx] sender=%1 seq=%2 delivery=%3 dest=%4 bytes=%5")
                      .arg(message.header.senderId)
                      .arg(message.header.seq)
                      .arg(message.header.delivery)
                      .arg(message.destination.destinationId)
                      .arg(bytes));
    });

    if (server_.start(static_cast<std::uint16_t>(ui.serverPort->value()))) {
        ui.serverState->setText("running");
        appendLog("server started");
    } else {
        appendLog("server start failed");
    }
}

void MainWindow::stopServer() {
    server_.stop();
    ui.serverState->setText("stopped");
}

void MainWindow::connectClients() {
    auto makeClient = [this](std::uint32_t id, QLineEdit* scopeEdit) {
        const auto scopeList = parseScopes(scopeEdit->text());
        const std::vector<std::uint32_t> scopes(scopeList.begin(), scopeList.end());
        auto client = std::make_unique<LocalClient>(id, scopes);
        client->setLogHandler([this, id](const std::string& line) {
            appendLog(QString("[client %1] %2").arg(id).arg(QString::fromStdString(line)));
        });
        client->setPriorityResultHandler([this, id](const priority::PriorityResult& result) {
            onPriorityResult(id, result);
        });
        client->setMessageHandler([this, id](const Message& message) {
            const auto& sections = message.businessPayload.sections;
            const int bytes = sections.empty()
                                  ? 0
                                  : static_cast<int>(sections.front().value.size());
            const int firstByte = sections.empty() || sections.front().value.empty()
                                      ? 0
                                      : static_cast<int>(sections.front().value.front());
            appendLog(QString("[client %1 rx] sender=%2 seq=%3 dest=%4 body=%5 first=%6")
                          .arg(id)
                          .arg(message.header.senderId)
                          .arg(message.header.seq)
                          .arg(message.destination.destinationId)
                          .arg(bytes)
                          .arg(firstByte));
        });
        client->start(0);
        client->connectToServer("127.0.0.1",
                                static_cast<std::uint16_t>(ui.serverPort->value()));
        return client;
    };

    if (!clientA_) {
        clientA_ = makeClient(10, ui.scopeA);
    }
    if (!clientB_) {
        clientB_ = makeClient(11, ui.scopeB);
    }
}

void MainWindow::startSend() {
    if (!clientA_) {
        appendLog("connect clients first");
        return;
    }

    remaining_ = static_cast<std::uint64_t>(ui.messageCount->value());
    sent_ = 0;

    if (!sendTimer_) {
        sendTimer_ = new QTimer(this);
        connect(sendTimer_, &QTimer::timeout, this, &MainWindow::sendBatch);
    }

    const int intervalMs = qMax(1, ui.intervalUs->value() / 1000);
    sendTimer_->start(intervalMs);
    appendLog(QString("send started: count=%1 interval=%2us batch=%3")
                  .arg(remaining_)
                  .arg(ui.intervalUs->value())
                  .arg(ui.batchSize->value()));
}

void MainWindow::stopSend() {
    if (sendTimer_) {
        sendTimer_->stop();
    }
    appendLog("send stopped");
}

void MainWindow::sendBatch() {
    if (remaining_ == 0 || !clientA_) {
        if (sendTimer_) {
            sendTimer_->stop();
        }
        return;
    }

    const auto delivery = static_cast<DeliveryMode>(ui.deliveryMode->currentData().toInt());
    const std::uint32_t targetId = static_cast<std::uint32_t>(ui.targetId->value());
    const std::uint32_t groupId = static_cast<std::uint32_t>(ui.groupId->value());
    const std::uint32_t destinationId = static_cast<std::uint32_t>(ui.destinationId->value());
    const std::size_t payloadSize = static_cast<std::size_t>(ui.payloadSize->currentData().toInt());
    const int batch = ui.batchSize->value();

    Bytes payload(payloadSize);
    for (std::size_t i = 0; i < payloadSize; ++i) {
        payload[i] = static_cast<std::uint8_t>(i % 251);
    }

    for (int i = 0; i < batch && remaining_ > 0; ++i) {
        payload[0] = static_cast<std::uint8_t>(sent_ & 0xFF);
        if (!clientA_->send(payload, delivery, targetId, groupId, destinationId,
                            QosLevel::AckNack, 6)) {
            appendLog("send failed");
            sendTimer_->stop();
            return;
        }
        --remaining_;
        ++sent_;
    }

    if (remaining_ == 0) {
        sendTimer_->stop();
        appendLog(QString("send completed: %1 messages").arg(sent_));
    }
}

namespace {

Bytes makeTestPayload(std::size_t size, std::uint8_t seed) {
    Bytes payload(size);
    for (std::size_t i = 0; i < size; ++i) {
        payload[i] = static_cast<std::uint8_t>((i + seed) % 251);
    }
    return payload;
}

} // namespace

void MainWindow::requestPriorityA() {
    if (!clientA_) {
        appendLog("connect clients first");
        return;
    }
    const auto level = static_cast<std::uint8_t>(ui.priorityLevel->currentData().toInt());
    const auto size = static_cast<std::uint32_t>(ui.priorityDataSize->value());
    if (clientA_->requestPriority(level, size)) {
        appendLog("client A priority bid sent");
    } else {
        appendLog("client A priority bid rejected locally");
    }
}

void MainWindow::requestPriorityB() {
    if (!clientB_) {
        appendLog("connect clients first");
        return;
    }
    const auto level = static_cast<std::uint8_t>(ui.priorityLevel->currentData().toInt());
    const auto size = static_cast<std::uint32_t>(ui.priorityDataSize->value());
    if (clientB_->requestPriority(level, size)) {
        appendLog("client B priority bid sent");
    } else {
        appendLog("client B priority bid rejected locally");
    }
}

void MainWindow::sendGrantedA() {
    if (!clientA_) {
        appendLog("connect clients first");
        return;
    }
    if (!clientA_->hasPriorityGrant()) {
        appendLog("client A has no valid grant");
        return;
    }
    const auto size = static_cast<std::size_t>(ui.priorityDataSize->value());
    if (clientA_->sendWithPriority(makeTestPayload(size, 10), DeliveryMode::Unicast,
                                   11, 0, 11, QosLevel::AckNack)) {
        appendLog("client A sent granted data");
    } else {
        appendLog("client A granted send failed");
    }
}

void MainWindow::sendGrantedB() {
    if (!clientB_) {
        appendLog("connect clients first");
        return;
    }
    if (!clientB_->hasPriorityGrant()) {
        appendLog("client B has no valid grant");
        return;
    }
    const auto size = static_cast<std::size_t>(ui.priorityDataSize->value());
    if (clientB_->sendWithPriority(makeTestPayload(size, 20), DeliveryMode::Unicast,
                                   10, 0, 10, QosLevel::AckNack)) {
        appendLog("client B sent granted data");
    } else {
        appendLog("client B granted send failed");
    }
}

void MainWindow::onPriorityResult(std::uint32_t clientId,
                                  const priority::PriorityResult& result) {
    appendLog(QString("[client %1 priority] result=%2 level=%3 token=%4 reason=%5")
                  .arg(clientId)
                  .arg(QString::fromStdString(priority::resultCodeName(
                      static_cast<priority::ResultCode>(result.resultCode))))
                  .arg(result.grantedLevel)
                  .arg(result.tokenId)
                  .arg(QString::fromStdString(priority::reasonName(
                      static_cast<priority::ReasonCode>(result.reasonCode)))));
}

void MainWindow::initFileServices() {
    const QString localRoot = QDir::cleanPath(ui.fileLocalRoot->text().trimmed().isEmpty()
                                                  ? QDir::currentPath() + QStringLiteral("/file-ui-local")
                                                  : ui.fileLocalRoot->text().trimmed());
    const QString peerRoot = QDir::cleanPath(ui.filePeerRoot->text().trimmed().isEmpty()
                                                 ? QDir::currentPath() + QStringLiteral("/file-ui-peer")
                                                 : ui.filePeerRoot->text().trimmed());
    QDir().mkpath(localRoot);
    QDir().mkpath(peerRoot);

    const auto writeSample = [](const QString& path, const QByteArray& content) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (!file.exists() && file.open(QIODevice::WriteOnly)) {
            file.write(content);
            file.close();
        }
    };
    writeSample(QDir(localRoot).filePath(QStringLiteral("demo/local-sample.txt")),
                QByteArray("sharepanel ui local sample\n"));
    writeSample(QDir(peerRoot).filePath(QStringLiteral("demo/peer-sample.txt")),
                QByteArray("sharepanel ui peer sample\n"));

    const auto makeOptions = [](const QString& root, const std::string& guid) {
        filetransfer::FileTransferOptions options;
        options.selfGuid = guid;
        options.localRoot = root.toStdString();
        options.incomingDirectory = QDir(root).filePath(QStringLiteral("incoming")).toStdString();
        options.outgoingRoot = QDir(root).filePath(QStringLiteral("outgoing")).toStdString();
        options.chunkSize = 16 * 1024;
        return options;
    };
    const auto makeSendHandler = [this](const std::string& senderGuid) {
        return [this, senderGuid](const std::string& targetGuid,
                                  const Bytes& frame) -> sdk::Result {
            fileFrames_.push_back(FileRelayFrame{senderGuid, targetGuid, frame});
            return {};
        };
    };

    localFileService_ = std::make_unique<filetransfer::FileTransferService>(
        makeOptions(localRoot, fileLocalGuid_), makeSendHandler(fileLocalGuid_));
    peerFileService_ = std::make_unique<filetransfer::FileTransferService>(
        makeOptions(peerRoot, filePeerGuid_), makeSendHandler(filePeerGuid_));

    const auto makeEventLogger = [this](const char* scope) {
        return [this, scope](const filetransfer::FileTransferEvent& event) {
            appendLog(QString("[file %1] type=%2 id=%3 peer=%4 path=%5 bytes=%6/%7 error=%8 msg=%9")
                          .arg(QString::fromLatin1(scope))
                          .arg(static_cast<int>(event.type))
                          .arg(QString::fromStdString(event.transferId))
                          .arg(QString::fromStdString(event.peerGuid))
                          .arg(QString::fromStdString(event.path))
                          .arg(event.transferredBytes)
                          .arg(event.totalSize)
                          .arg(static_cast<int>(event.error))
                          .arg(QString::fromStdString(event.message)));
        };
    };
    localFileService_->setEventHandler(makeEventLogger("local"));
    peerFileService_->setEventHandler(makeEventLogger("peer"));

    if (!filePumpTimer_) {
        filePumpTimer_ = new QTimer(this);
        connect(filePumpTimer_, &QTimer::timeout, this, &MainWindow::pumpFileFrames);
    }
    filePumpTimer_->start(5);
    appendLog(QString("file services initialized local=%1 guid=%2 peer=%3 guid=%4")
                  .arg(localRoot,
                       QString::fromStdString(fileLocalGuid_),
                       peerRoot,
                       QString::fromStdString(filePeerGuid_)));
}

void MainWindow::pumpFileFrames() {
    if (!localFileService_ || !peerFileService_) {
        return;
    }
    while (!fileFrames_.empty()) {
        FileRelayFrame frame = std::move(fileFrames_.front());
        fileFrames_.pop_front();
        auto* target = frame.targetGuid == fileLocalGuid_ ? localFileService_.get()
                                                          : peerFileService_.get();
        std::string error;
        const bool consumed = target->handleFrame(frame.senderGuid, frame.frame, &error);
        appendLog(QString("[file relay] %1 -> %2 bytes=%3 consumed=%4 error=%5")
                      .arg(QString::fromStdString(frame.senderGuid),
                           QString::fromStdString(frame.targetGuid))
                      .arg(frame.frame.size())
                      .arg(consumed ? 1 : 0)
                      .arg(QString::fromStdString(error)));
    }
}

QString MainWindow::digestHex(const filetransfer::FileTransferDigest& digest) {
    QString text;
    text.reserve(64);
    for (const auto byte : digest) {
        text += QString::number(byte, 16).rightJustified(2, QLatin1Char('0'));
    }
    return text;
}

void MainWindow::logFileList(const sdk::Result& result,
                             const std::vector<filetransfer::FileListEntry>& entries,
                             const std::string& requestId) {
    appendLog(QString("[file list] id=%1 ok=%2 entries=%3 message=%4")
                  .arg(QString::fromStdString(requestId))
                  .arg(result.ok() ? 1 : 0)
                  .arg(entries.size())
                  .arg(QString::fromStdString(result.message)));
    for (const auto& entry : entries) {
        appendLog(QString("[file list entry] %1 dir=%2 size=%3 sha256=%4")
                      .arg(QString::fromStdString(entry.path))
                      .arg(entry.directory ? 1 : 0)
                      .arg(entry.size)
                      .arg(entry.hasSha256 ? digestHex(entry.sha256)
                                           : QStringLiteral("-")));
    }
}

void MainWindow::runFileOperation() {
    if (!localFileService_ || !peerFileService_) {
        appendLog("initialize file services first");
        return;
    }
    const QString operation = ui.fileOperation->currentData().toString();
    const QString localRoot = QDir::cleanPath(ui.fileLocalRoot->text().trimmed().isEmpty()
                                                  ? QDir::currentPath() + QStringLiteral("/file-ui-local")
                                                  : ui.fileLocalRoot->text().trimmed());
    const std::string target = filePeerGuid_;
    const std::string remotePath = ui.fileRemotePath->text().trimmed().toStdString();
    const bool incomingRoot = ui.fileRoot->currentData().toBool();

    sdk::Result started;
    std::string requestId;
    if (operation == QStringLiteral("push")) {
        QString source = ui.fileSource->text().trimmed();
        if (QFileInfo(source).isRelative()) {
            source = QDir(localRoot).filePath(source);
        }
        const std::string remote = remotePath.empty()
                                       ? QFileInfo(source).fileName().toStdString()
                                       : remotePath;
        started = localFileService_->pushFile(target, source.toStdString(), remote, &requestId);
    } else if (operation == QStringLiteral("pull")) {
        QString destination = ui.fileDestination->text().trimmed();
        if (destination.isEmpty()) {
            destination = QDir(localRoot).filePath(
                QStringLiteral("downloads/%1").arg(
                    QString::fromStdString(remotePath).section(QLatin1Char('/'), -1)));
        }
        if (QFileInfo(destination).isRelative()) {
            destination = QDir(localRoot).filePath(destination);
        }
        QDir().mkpath(QFileInfo(destination).absolutePath());
        started = localFileService_->pullFile(target, remotePath, destination.toStdString(),
                                               &requestId);
    } else if (operation == QStringLiteral("list")) {
        started = localFileService_->listDirectory(
            target, remotePath, incomingRoot,
            [this](const sdk::Result& result,
                   const std::vector<filetransfer::FileListEntry>& entries,
                   const std::string& id) { logFileList(result, entries, id); },
            &requestId);
    } else if (operation == QStringLiteral("checksum")) {
        started = localFileService_->requestChecksum(
            target, remotePath, incomingRoot,
            [this](const sdk::Result& result,
                   const filetransfer::FileTransferDigest& digest,
                   bool hasSha256,
                   const std::string& id) {
                appendLog(QString("[file checksum] id=%1 ok=%2 sha256=%3 message=%4")
                              .arg(QString::fromStdString(id))
                              .arg(result.ok() ? 1 : 0)
                              .arg(hasSha256 ? digestHex(digest) : QStringLiteral("-"))
                              .arg(QString::fromStdString(result.message)));
            },
            &requestId);
    } else if (operation == QStringLiteral("mkdir") ||
               operation == QStringLiteral("delete") ||
               operation == QStringLiteral("rmdir")) {
        const auto action = operation == QStringLiteral("mkdir")
                                ? filetransfer::FileSystemAction::Mkdir
                                : (operation == QStringLiteral("delete")
                                       ? filetransfer::FileSystemAction::Delete
                                       : filetransfer::FileSystemAction::Rmdir);
        started = localFileService_->requestFileSystemAction(
            target, remotePath, incomingRoot, action,
            [this, operation](const sdk::Result& result, const std::string& id) {
                appendLog(QString("[file %1] id=%2 ok=%3 message=%4")
                              .arg(operation,
                                   QString::fromStdString(id),
                                   result.ok() ? QStringLiteral("1") : QStringLiteral("0"),
                                   QString::fromStdString(result.message)));
            },
            &requestId);
    } else if (operation == QStringLiteral("sync")) {
        filetransfer::FileSyncItem item;
        item.sourcePath = ui.fileSource->text().trimmed().toStdString();
        item.targetPath = remotePath;
        item.action = static_cast<filetransfer::SyncAction>(
            ui.fileSyncAction->currentData().toInt());
        started = localFileService_->syncFiles(
            target, {item},
            [this](const sdk::Result& result, const std::string& id) {
                appendLog(QString("[file sync] id=%1 ok=%2 message=%3")
                              .arg(QString::fromStdString(id),
                                   result.ok() ? QStringLiteral("1") : QStringLiteral("0"),
                                   QString::fromStdString(result.message)));
            },
            &requestId);
    } else {
        appendLog("unknown file operation: " + operation);
        return;
    }
    appendLog(QString("file op %1 started=%2 id=%3")
                  .arg(operation,
                       QString::fromStdString(sdk::statusName(started.status)),
                       QString::fromStdString(requestId)));
}

void MainWindow::refreshStats() {
    const auto serverRx = server_.metrics().rxBytes();
    const auto serverTx = server_.metrics().txBytes();
    const auto serverDrops = server_.metrics().dropped();

    std::uint64_t clientRx = 0;
    std::uint64_t clientTx = 0;
    std::uint64_t clientDrops = 0;
    if (clientA_) {
        clientRx += clientA_->metrics().rxBytes();
        clientTx += clientA_->metrics().txBytes();
        clientDrops += clientA_->metrics().dropped();
    }
    if (clientB_) {
        clientRx += clientB_->metrics().rxBytes();
        clientTx += clientB_->metrics().txBytes();
        clientDrops += clientB_->metrics().dropped();
    }

    ui.stats->setText(QString("clients=%1 | sent=%2 | server rx/tx/drop=%3/%4/%5 | client rx/tx/drop=%6/%7/%8")
                          .arg(server_.clientCount())
                          .arg(sent_)
                          .arg(serverRx)
                          .arg(serverTx)
                          .arg(serverDrops)
                          .arg(clientRx)
                          .arg(clientTx)
                          .arg(clientDrops));
}
