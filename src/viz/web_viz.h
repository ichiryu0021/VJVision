// WebView2 visualizer sink (3.0 techwear visual output, Windows).
//
// Replaces the old in-process QML QQuickWindow renderer. A dedicated
// WebViewHost (second WebView2 window) loads :/ui/web/viz/index.html and
// receives high-frequency spectrum frames + track/settings/status messages
// over the in-process WebMessage bridge. Local cover / standby / background
// files are served through the host's /__media/* provider (no HTTP port).
#pragma once

#include "viz_events.h"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariantList>

#include <atomic>
#include <memory>

namespace vj {

class WebViewHost;

class WebVizSink : public QObject, public VizSink {
    Q_OBJECT
public:
    explicit WebVizSink(const QString& dataDir, QObject* parent = nullptr);
    ~WebVizSink() override;

    // Creates the visualizer WebView2 window and starts loading the page.
    bool load(int screenIndex = -1);
    void requestClose();

    // VizSink — called from the capture/recognition worker thread.
    void onTrack(const TrackEvent& t) override;
    void onSpectrum(const float* bins, int count, float peak,
                    float beat = 0.f) override;
    void onStatus(VizStatus status) override;

    // Live settings — called on the GUI thread by VizController.
    float peak() const { return peakAtomic_.load(); }
    void setStandbyPath(const QString& p);
    void setBgVideoPath(const QString& p);
    void setBgOverlayDepth(float v);
    void setBgColor(const QString& c);
    void setVizMode(int v);
    void setBgMode(int v);
    void setFxTexture(int v);
    void setPerformanceMode(int v);
    void setLogoSizeStandby(float v);
    void setLogoSizePlaying(float v);
    void setDjName(const QString& name);

signals:
    void closeRequested();

    // Cross-thread transport (auto-queued onto the GUI thread).
    void trackArrived(bool valid, QString title, QString artist, QString album,
                      QString coverPath, bool tentative, float confidence);
    void statusArrived(QString status);
    void spectrumArrived(QVariantList bins, float peak, float beat);

private:
    void onReady();
    void onWebMessage(const QJsonObject& msg);
    bool serveMedia(const QString& path, QByteArray& body, QString& mime) const;
    void sendSettings();
    void sendTrack();
    void sendStatus();
    void sendFrame();

    std::unique_ptr<WebViewHost> host_;
    QString dataDir_;
    bool ready_ = false;
    bool hasTrack_ = false;
    QString title_;
    QString artist_;
    QString album_;
    QString coverLocal_;
    bool tentative_ = false;
    float confidence_ = 0.f;
    QString status_ = QStringLiteral("standby");
    QVariantList bins_;
    float beat_ = 0.f;
    std::atomic<float> peakAtomic_{0.f};

    QString standbyLocal_;
    QString bgLocal_;
    bool bgVideo_ = false;
    float bgOverlayDepth_ = 0.5f;
    QString bgColor_ = QStringLiteral("#000000");
    int vizMode_ = 0;
    int bgMode_ = 0;
    int fxTexture_ = -1;
    int performanceMode_ = 0;
    float logoSizeStandby_ = 1.0f;
    float logoSizePlaying_ = 0.3f;
    QString djName_ = QStringLiteral("VJVISION");
    int standbyRev_ = 0;
    int coverRev_ = 0;
    int bgRev_ = 0;
};

} // namespace vj
