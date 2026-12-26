// Owns one running visualizer session: the Qt Quick fullscreen window
// (QtVizSink), the IPC pipe outlet, and the capture/spectrum/recognition
// worker thread. The control panel (M4) starts/stops this; the CLI
// `viz` command uses the same class.
//
// Threading: start()/stop() run on the GUI thread. The worker emits
// logMessage() (auto-connection → queued onto the GUI thread) and pushes
// viz events through MulticastSink. Recognition thresholds can be
// changed live via setMatchParams() while a session is running.
#pragma once
#include "viz_events.h"
#include "../engine/i_match_engine.h"

#include <QObject>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace beatlink { class BeatListener; }

namespace vj {

class WebVizSink;
class IpcVizSink;

class VizController : public QObject {
    Q_OBJECT
public:
    explicit VizController(QObject* parent = nullptr);
    ~VizController() override;

    // Creates the QML windowed-on-screen-and-user-can-drag-then-F-fullscreen
    // and starts capture/recognition. Must be called on the GUI thread.
    // dbPath may be empty — viz still runs (shows only standby), no track matching.
    // deviceId is the stable WASAPI endpoint id; empty = default render loopback.
    // Returns false only on QML load failure or if a session is already running.
    bool start(const std::string& dbPath, const std::wstring& deviceId);

    // Signals the worker to stop and joins it, tears down the QML window
    // and IPC. Idempotent; safe to call from closeEvent.
    void stop();

    bool isRunning() const { return running_.load(); }

    // Latest capture peak 0..1 (written on the GUI thread by the sink's
    // queued slot, so reading it from GUI timers is safe).
    float peak() const;
    // Latest 64 visualizer bins (low → high), for the console AUDIO LINK meter.
    std::vector<float> binsSnapshot() const;

    // ProDJ Link fallback track metadata (title/artist/album/coverPath).
    // Shows only while no fingerprint track is locked; set from ConsoleBridge.
    void setLinkFallback(const QString& title, const QString& artist,
                         const QString& album, const QString& coverPath,
                         const QString& key);
void clearLinkFallback(bool allowAudioHold = false);
void setLinkPaused(bool paused);   // soft pause: keep metadata, hold on audio energy

    // Live recognition thresholds.
    void setMatchParams(const MatchParams& p);
    MatchParams matchParams() const;

    // Live background media + effects — slider changes apply instantly while viz is running.
    void setStandbyPath(const QString& path);
    void setBgVideoPath(const QString& path);
    void setBgOverlayDepth(float v);      // 0..1
    void setBgColor(const QString& hex);
    void setVizMode(int v);
    void setBgMode(int v);
    void setFxTexture(int v);
    void setPerformanceMode(int v);
    void setLogoSizeStandby(float v);
    void setLogoSizePlaying(float v);
    void setDjName(const QString& name);

signals:
    // Emitted from the worker thread; arrives queued on the GUI thread.
    void logMessage(QString line);
    void sessionStarted();
    void sessionStopped();
    // DEBUG 电量观察窗：每拍从 worker 发出（queued 到 GUI 线程）。
    // ev = MatchEvent 序号；curId<0 表示空槽。
    void chargeUpdate(int curId, int curBar, int candId, int candBar,
                      int ev, double conf);

private:
    void workerFunc(std::string dbPath, std::wstring deviceId);

    std::atomic<bool> running_{false};
    std::thread worker_;

    std::shared_ptr<WebVizSink> qtSink_;
    std::shared_ptr<IpcVizSink> ipcSink_;
    std::shared_ptr<MulticastSink> multicast_;

    mutable std::mutex paramsMtx_;
    MatchParams params_;
    mutable std::mutex binsMtx_;
    std::vector<float> lastBins_;

    struct LinkFallback {
        bool valid = false;
        std::string title;
        std::string artist;
        std::string album;
        std::string coverPath;
        std::string key;
    };
LinkFallback linkFallbackCopy() const;
    mutable std::mutex linkMtx_;
    LinkFallback linkFallback_;
    std::atomic<bool> linkAudioHold_{false}; // pause/scratch clear may hold while audible
    std::atomic<bool> linkPaused_{false};    // CDJ paused: audio-energy hold decides

    // ProDJ Link beat clock: BeatFinder delivers real CDJ "new beat" packets
    // (UDP 50001); the worker converts its sequence into the visual pulse.
    // Keep the counter in a shared_ptr because a beat callback may still be
    // iterating after stop() removes the listener.
    std::shared_ptr<std::atomic<uint64_t>> linkBeatSeq_;
    std::shared_ptr<beatlink::BeatListener> linkBeatListener_;
};

} // namespace vj
