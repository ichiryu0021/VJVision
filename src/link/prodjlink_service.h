// ProDJ Link monitoring service — a read-only, additive data source.
// Runs the beat-link-cpp stack on a worker thread and publishes player snapshots.
// It never touches the existing fingerprint/ChargeBar recognition pipeline.
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace vj {

class ProDjLinkService {
public:
    using SnapshotCallback = std::function<void(const QJsonObject& link, const QJsonArray& players)>;
    using LogCallback = std::function<void(const QString&)>;

    ProDjLinkService() = default;
    ~ProDjLinkService();
    ProDjLinkService(const ProDjLinkService&) = delete;
    ProDjLinkService& operator=(const ProDjLinkService&) = delete;

    void start(SnapshotCallback callback, LogCallback logger = {});
    void stop();
    // Starts the passive LAN listeners (device discovery + dbserver port map)
    // at app launch so enabling LINK does not pay discovery latency again.
    void warmUp();
    bool isRunning() const { return running_.load(); }

private:
    void worker();
    void publish(bool listening, const QString& error);
    QJsonArray buildPlayers();

    SnapshotCallback callback_;
    LogCallback logger_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::string error_;
};

} // namespace vj
