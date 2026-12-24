#pragma once

#include <QObject>
#include <QString>

#include <cstdint>
#include <memory>
#include <string>

class QProcess;
class QTimer;

namespace spgs::control {

struct LocalReplicaOptions {
    bool enabled = false;
    std::string executable;
    std::string centerHost;
    std::uint16_t centerPort = 0;
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    std::string mediaRoot;
    std::string dataRoot;
    std::string preview = "status-card";
    bool previewAllPlayers = false;
    int restartDelayMs = 2000;
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
};

// Supervises one local sharepanel-player replica process for a room. The
// replica uses a dedicated JSON config and log file under <dataRoot>/replica/
// and is automatically restarted while the room manager is running.
class LocalReplicaSupervisor final : public QObject {
public:
    explicit LocalReplicaSupervisor(LocalReplicaOptions options,
                                    QObject* parent = nullptr);
    ~LocalReplicaSupervisor() override;

    bool start(std::string* error = nullptr);
    void stop();

    bool running() const;
    int restarts() const noexcept { return restarts_; }
    const QString& configPath() const noexcept { return configPath_; }
    const QString& logPath() const noexcept { return logPath_; }

private:
    void spawn();
    void onFinished();
    void onError();

    LocalReplicaOptions options_;
    QProcess* process_ = nullptr;
    QTimer* restartTimer_ = nullptr;
    QString configPath_;
    QString logPath_;
    bool stopping_ = false;
    int restarts_ = 0;
};

} // namespace spgs::control
