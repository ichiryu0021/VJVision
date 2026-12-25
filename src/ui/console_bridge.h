// In-process bridge between the WebView2 console and VJVision's real backend.
// All UI actions arrive as JSON objects from the WebView2 message bridge and are
// executed on the GUI thread; worker threads marshal updates back here.
#pragma once

#include "prefs.h"
#include "../audio/ring_buffer.h"
#include "../audio/spectrum.h"
#include "../audio/wasapi_capture.h"
#include "../link/prodjlink_service.h"
#include "../viz/viz_controller.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace vj {

class Updater;

class ConsoleBridge : public QObject {
public:
    using Sender = std::function<void(const QJsonObject&)>;

    explicit ConsoleBridge(QObject* parent = nullptr);
    ~ConsoleBridge() override;

    void setSender(Sender sender) { sender_ = std::move(sender); }
    void setOwnerWindow(HWND owner) { owner_ = owner; }
    QString userDataDir() const;
    void handleMessage(const QJsonObject& message);
    void shutdown();

private:
    struct DeviceRow {
        int index = -1;
        QString id;
        QString name;
        QString shortName;
        bool isLoopback = false;
    };
    struct BatterySnap {
        int curId = -1, curBar = 0, candId = -1, candBar = 0, ev = 0;
        double conf = 0.0;
    };
    struct IndexResultSnap {
        bool valid = false, cancelled = false;
        int ok = 0, skipped = 0, failed = 0;
    };

    void send(const QJsonObject& obj);
    void sendState();
    void sendInit();
    void sendToast(const QString& level, const QString& text);
    QString tr2(const QString& zh, const QString& en) const { return prefs_.language == QStringLiteral("en") ? en : zh; }
    QJsonObject stateSnapshot() const;
    QJsonObject batterySnapshot() const;
    QJsonObject prefsSnapshot() const;
    QJsonArray devicesSnapshot() const;

    void refreshDevices(bool persist);
    void refreshSongCount();
    void applyPrefs(const QJsonObject& patch);
    void applyPrefsAndNotify(const QJsonObject& patch);
    void syncController();
    void startIndex();
    void cancelIndex();
    void forceReindex();
    void toggleViz();
    void startViz();
    void stopViz();
    void browseFor(const QString& target);
    void openPath(const QString& target);
    void toggleLink();
    void startLinkWorker();
    void onLinkSnapshot(const QJsonObject& link, const QJsonArray& players);
    void updateVizLinkFallback(const QJsonArray& players, bool holdOnEmpty = false);
    void clearVizLinkFallback(bool allowAudioHold = false);
    void appendLog(const QString& line);
    void onLevelTimer();
    void startLevelMonitor();
    void stopLevelMonitor();
    void restartLevelMonitor();
    float monitorLevel();
    void onChargeUpdate(int curId, int curBar, int candId, int candBar, int ev, double conf);
    void onSessionStopped();
    void onIndexProgress(int done, int total, const QString& info);
    void finishIndex(int ok, int skipped, int failed);
    void onUpdateState(const QJsonObject& state);
    void openUpdatePage();

    Prefs prefs_;
    std::unique_ptr<VizController> controller_;
    QTimer* levelTimer_ = nullptr;
    HWND owner_ = nullptr;
    Sender sender_;
    QString dataDir_;
    QString dbPath_;
    std::vector<DeviceRow> devices_;
    BatterySnap battery_;
    IndexResultSnap result_;
    int progressDone_ = 0, progressTotal_ = 0;
    QString progressInfo_;
    int songCount_ = -1; // -1 = unknown / no database
    bool dbExists_ = false;
    bool indexing_ = false;
    bool cancelRequested_ = false;
    bool ready_ = false;
    bool shuttingDown_ = false;
    bool linkWanted_ = false;
    int linkGeneration_ = 0;
    int linkWorkerGeneration_ = 0;
    QJsonObject linkSnapshot_;
    QJsonArray playersSnapshot_;
    QJsonObject warmLink_;
    QJsonArray warmPlayers_;
    QString lastLinkSig_;
    QString lastVizLinkKey_;
    int linkHoldGeneration_ = 0;   // cancels stale ProDJ Link hold timers
    int lastVizLinkNumber_ = 0;    // deck currently shown by the fallback
    QString lastVizLinkTitle_;     // its loaded track (for pause/scratch matching)
    double lastVizLinkPosMs_ = -1.0; // last seen timePlayedMs (position motion)
    ProDjLinkService linkService_;
    float lastLevelSent_ = 0.f;
    WasapiCapture levelCap_;
    RingBuffer levelRing_{44100 * 4};
    SpectrumAnalyzer levelAnalyzer_{44100};
    std::vector<float> levelBins_ = std::vector<float>(VIZ_SPECTRUM_BINS, 0.f);
    std::vector<float> levelRawBins_ = std::vector<float>(VIZ_SPECTRUM_BINS, 0.f);
    bool levelMonitorRunning_ = false;
    float monitorPeak_ = 0.f;
    std::atomic<bool> cancelFlag_{false};
    std::thread indexThread_;
    std::deque<QJsonObject> logs_;
    std::unique_ptr<Updater> updater_;
    QString lastUpdateStatus_;
    bool updateCheckStarted_ = false;
};

} // namespace vj
