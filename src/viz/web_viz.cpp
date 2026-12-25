#include "web_viz.h"

#include "../ui/webview_host.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>
#include <cstdio>

namespace vj {
namespace {

QString normalizeLocal(const QString& p) {
    QString s = p.trimmed();
    if (s.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
        const QString local = QUrl(s).toLocalFile();
        if (!local.isEmpty()) s = local;
    }
    return QDir::cleanPath(QDir::fromNativeSeparators(s));
}

bool isVideoPath(const QString& p) {
    const QString e = QFileInfo(p).suffix().toLower();
    return e == QStringLiteral("mp4") || e == QStringLiteral("webm") ||
           e == QStringLiteral("mov") || e == QStringLiteral("mkv") ||
           e == QStringLiteral("avi") || e == QStringLiteral("m4v");
}

QString mimeForLocal(const QString& p) {
    const QString e = QFileInfo(p).suffix().toLower();
    if (e == QStringLiteral("png")) return QStringLiteral("image/png");
    if (e == QStringLiteral("jpg") || e == QStringLiteral("jpeg")) return QStringLiteral("image/jpeg");
    if (e == QStringLiteral("webp")) return QStringLiteral("image/webp");
    if (e == QStringLiteral("gif")) return QStringLiteral("image/gif");
    if (e == QStringLiteral("bmp")) return QStringLiteral("image/bmp");
    if (e == QStringLiteral("svg")) return QStringLiteral("image/svg+xml");
    if (e == QStringLiteral("mp4") || e == QStringLiteral("m4v")) return QStringLiteral("video/mp4");
    if (e == QStringLiteral("webm")) return QStringLiteral("video/webm");
    if (e == QStringLiteral("mov")) return QStringLiteral("video/quicktime");
    if (e == QStringLiteral("mkv")) return QStringLiteral("video/x-matroska");
    if (e == QStringLiteral("avi")) return QStringLiteral("video/x-msvideo");
    return QStringLiteral("application/octet-stream");
}

} // namespace

WebVizSink::WebVizSink(const QString& dataDir, QObject* parent)
    : QObject(parent), dataDir_(QDir::cleanPath(dataDir)) {
    QObject::connect(this, &WebVizSink::trackArrived, this,
                     [this](bool valid, QString title, QString artist, QString album,
                            QString coverPath, bool tentative, float confidence) {
        if (!valid) {
            hasTrack_ = false;
            sendTrack();
            return;
        }
        title_ = std::move(title);
        artist_ = std::move(artist);
        album_ = std::move(album);
        tentative_ = tentative;
        confidence_ = confidence;
        hasTrack_ = true;
        ++coverRev_;
        coverLocal_ = normalizeLocal(coverPath);
        sendTrack();
    });
    QObject::connect(this, &WebVizSink::statusArrived, this, [this](QString status) {
        status_ = std::move(status);
        sendStatus();
    });
    QObject::connect(this, &WebVizSink::spectrumArrived, this,
                     [this](QVariantList bins, float peak, float beat) {
        bins_ = std::move(bins);
        beat_ = beat;
        peakAtomic_.store(peak);
        sendFrame();
    });
}

WebVizSink::~WebVizSink() {
    if (host_) {
        host_->shutdown();
        host_.reset();
    }
}

bool WebVizSink::load(int /*screenIndex*/) {
    const QString udf = QDir(dataDir_).filePath(QStringLiteral("webview2-viz"));
    host_ = std::make_unique<WebViewHost>(GetModuleHandleW(nullptr), udf,
                                          QStringLiteral("VJVISION // VISUAL OUTPUT"),
                                          1280, 720);
    // Start in real-data mode; the macOS-derived page otherwise shows its
    // synthetic demo until the first VJViz.update() round-trip arrives.
    host_->setStartPage(QStringLiteral("viz/index.html?demo=0"));
    host_->setMinimumSize(640, 360);
    host_->setResourceProvider([this](const QString& path, QByteArray& body, QString& mime) {
        return serveMedia(path, body, mime);
    });
    const bool ok = host_->start(
        [this](const QJsonObject& msg) { onWebMessage(msg); },
        [this](int /*exitCode*/) {
            QMetaObject::invokeMethod(this, [this] { emit closeRequested(); }, Qt::QueuedConnection);
        });
    if (!ok) {
        fprintf(stderr, "[WebVizSink] WebView2 visualizer host failed: %s\n",
                host_->lastError().toUtf8().constData());
        host_.reset();
        return false;
    }
    return true;
}

void WebVizSink::requestClose() {
    if (host_) host_->requestClose();
}

void WebVizSink::onReady() {
    ready_ = true;
    sendSettings();
    sendTrack();
    sendStatus();
    sendFrame();
}

void WebVizSink::onWebMessage(const QJsonObject& msg) {
    const QString type = msg.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("ready")) onReady();
}

void WebVizSink::onTrack(const TrackEvent& t) {
    emit trackArrived(t.valid, QString::fromUtf8(t.title.c_str()),
                      QString::fromUtf8(t.artist.c_str()),
                      QString::fromUtf8(t.album.c_str()),
                      QString::fromUtf8(t.coverPath.c_str()), t.tentative, t.confidence);
}

void WebVizSink::onSpectrum(const float* bins, int count, float peak, float beat) {
    QVariantList list;
    list.reserve(std::max(0, count));
    for (int i = 0; i < count; ++i) list.append(double(bins[i]));
    emit spectrumArrived(std::move(list), peak, beat);
}

void WebVizSink::onStatus(VizStatus status) {
    const char* s = "standby";
    switch (status) {
        case VizStatus::Listening: s = "listening"; break;
        case VizStatus::Matching: s = "matched"; break;
        case VizStatus::Mixing: s = "mixing"; break;
        case VizStatus::Standby: s = "standby"; break;
    }
    emit statusArrived(QString::fromUtf8(s));
}

void WebVizSink::setStandbyPath(const QString& p) {
    const QString local = normalizeLocal(p);
    if (local == standbyLocal_) return;
    standbyLocal_ = local;
    ++standbyRev_;
    sendSettings();
}

void WebVizSink::setBgVideoPath(const QString& p) {
    const QString local = normalizeLocal(p);
    if (local == bgLocal_) return;
    bgLocal_ = local;
    bgVideo_ = isVideoPath(local);
    ++bgRev_;
    sendSettings();
}

void WebVizSink::setBgOverlayDepth(float v) {
    bgOverlayDepth_ = std::clamp(v, 0.f, 1.f);
    sendSettings();
}

void WebVizSink::setBgColor(const QString& c) {
    bgColor_ = c;
    sendSettings();
}

void WebVizSink::setVizMode(int v) {
    vizMode_ = std::clamp(v, 0, 2);
    sendSettings();
}

void WebVizSink::setBgMode(int v) {
    bgMode_ = std::clamp(v, 0, 1);
    sendSettings();
}

void WebVizSink::setFxTexture(int v) {
    fxTexture_ = std::clamp(v, -1, 2);
    sendSettings();
}

void WebVizSink::setPerformanceMode(int v) {
    performanceMode_ = std::clamp(v, 0, 3);
    sendSettings();
}

void WebVizSink::setLogoSizeStandby(float v) {
    logoSizeStandby_ = std::clamp(v, 0.3f, 1.5f);
    sendSettings();
}

void WebVizSink::setLogoSizePlaying(float v) {
    logoSizePlaying_ = std::clamp(v, 0.05f, 0.8f);
    sendSettings();
}

void WebVizSink::setDjName(const QString& name) {
    QString v = name.toUpper();
    v.remove(QRegularExpression(QStringLiteral("[^A-Z0-9 ]")));
    v.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    v = v.trimmed().left(20).trimmed();
    if (v.isEmpty()) v = QStringLiteral("VJVISION");
    if (v == djName_) return;
    djName_ = v;
    sendSettings();
}

bool WebVizSink::serveMedia(const QString& path, QByteArray& body, QString& mime) const {
    QString local;
    if (path == QStringLiteral("/__media/cover")) local = coverLocal_;
    else if (path == QStringLiteral("/__media/standby")) local = standbyLocal_;
    else if (path == QStringLiteral("/__media/background")) local = bgLocal_;
    else return false;
    if (local.isEmpty()) return false;
    QFile f(local);
    if (!f.open(QIODevice::ReadOnly)) return false;
    body = f.readAll();
    if (body.isEmpty()) return false;
    mime = mimeForLocal(local);
    return true;
}

void WebVizSink::sendSettings() {
    if (!ready_ || !host_) return;
    QJsonObject o;
    o[QStringLiteral("type")] = QStringLiteral("settings");
    o[QStringLiteral("bgColor")] = bgColor_;
    o[QStringLiteral("bgMode")] = bgMode_;
    o[QStringLiteral("bgOverlayDepth")] = double(bgOverlayDepth_);
    o[QStringLiteral("vizMode")] = vizMode_;
    o[QStringLiteral("fxTexture")] = fxTexture_;
    o[QStringLiteral("performanceMode")] = performanceMode_;
    o[QStringLiteral("logoSizeStandby")] = double(logoSizeStandby_);
    o[QStringLiteral("logoSizePlaying")] = double(logoSizePlaying_);
    o[QStringLiteral("djName")] = djName_;
    QJsonObject standby;
    standby[QStringLiteral("present")] = !standbyLocal_.isEmpty();
    standby[QStringLiteral("rev")] = standbyRev_;
    o[QStringLiteral("standby")] = standby;
    QJsonObject bg;
    bg[QStringLiteral("present")] = !bgLocal_.isEmpty();
    bg[QStringLiteral("rev")] = bgRev_;
    bg[QStringLiteral("video")] = bgVideo_;
    o[QStringLiteral("background")] = bg;
    host_->postJson(o);
}

void WebVizSink::sendTrack() {
    if (!ready_ || !host_) return;
    QJsonObject o;
    o[QStringLiteral("type")] = QStringLiteral("track");
    o[QStringLiteral("hasTrack")] = hasTrack_;
    o[QStringLiteral("title")] = title_;
    o[QStringLiteral("artist")] = artist_;
    o[QStringLiteral("album")] = album_;
    o[QStringLiteral("hasCover")] = !coverLocal_.isEmpty();
    o[QStringLiteral("coverRev")] = coverRev_;
    o[QStringLiteral("tentative")] = tentative_;
    o[QStringLiteral("confidence")] = double(confidence_);
    host_->postJson(o);
}

void WebVizSink::sendStatus() {
    if (!ready_ || !host_) return;
    QJsonObject o;
    o[QStringLiteral("type")] = QStringLiteral("status");
    o[QStringLiteral("status")] = status_;
    host_->postJson(o);
}

void WebVizSink::sendFrame() {
    if (!ready_ || !host_) return;
    QJsonObject o;
    o[QStringLiteral("type")] = QStringLiteral("frame");
    QJsonArray arr;
    for (const QVariant& v : bins_) arr.append(v.toDouble());
    o[QStringLiteral("bins")] = arr;
    o[QStringLiteral("peak")] = double(peakAtomic_.load());
    o[QStringLiteral("beat")] = double(beat_);
    host_->postJson(o);
}

} // namespace vj
