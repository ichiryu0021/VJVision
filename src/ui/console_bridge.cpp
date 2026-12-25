#include "console_bridge.h"

#include "../audio/wasapi_capture.h"
#include "../engine/indexer.h"
#include "../fp/fp_db.h"
#include "../update/updater.h"
#include "../util/version.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>

#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <exception>

namespace vj {
namespace {

QString nowStamp() { return QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")); }

QString fileUrl(const QString& path) {
    if (path.isEmpty()) return QString();
    QString p = QDir::toNativeSeparators(path);
    p.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return QStringLiteral("file:///") + p;
}

QString clippedName(const QString& name) {
    return name.size() > 22 ? name.left(21) + QChar(0x2026) : name;
}

QString pickFolder(HWND owner, const QString& title) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog)) )) return {};
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    const std::wstring wt = title.toStdWString();
    dialog->SetTitle(wt.c_str());
    if (FAILED(dialog->Show(owner))) return {};
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)) || !item) return {};
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return {};
    const QString path = QDir::toNativeSeparators(QString::fromWCharArray(raw));
    CoTaskMemFree(raw);
    return path;
}

QString pickFile(HWND owner, const QString& title, const wchar_t* filterName, const wchar_t* filterSpec) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog)) )) return {};
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    }
    const COMDLG_FILTERSPEC types[] = {{filterName, filterSpec}};
    dialog->SetFileTypes(1, types);
    const std::wstring wt = title.toStdWString();
    dialog->SetTitle(wt.c_str());
    if (FAILED(dialog->Show(owner))) return {};
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)) || !item) return {};
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return {};
    const QString path = QDir::toNativeSeparators(QString::fromWCharArray(raw));
    CoTaskMemFree(raw);
    return path;
}

} // namespace

ConsoleBridge::ConsoleBridge(QObject* parent) : QObject(parent) {
    prefs_ = Prefs::load();
    if (prefs_.dataDir.isEmpty()) prefs_.dataDir = Prefs::defaultDataDir();
    dataDir_ = prefs_.dataDir;
    dbPath_ = QDir(dataDir_).filePath(QStringLiteral("VJVision.db"));
    QDir().mkpath(dataDir_);

    updater_ = std::make_unique<Updater>(QCoreApplication::applicationDirPath(), dataDir_);
    updater_->setStateCallback([this](const QJsonObject& state) { onUpdateState(state); });
    updater_->setLogCallback([this](const QString& line) { appendLog(line); });
    updater_->setApplyCallback([this] {
        appendLog(QStringLiteral("[update] closing console for update restart"));
        QTimer::singleShot(0, this, [] { QCoreApplication::quit(); });
    });

    controller_ = std::make_unique<VizController>();
    QObject::connect(controller_.get(), &VizController::logMessage, this,
                     [this](const QString& line) { appendLog(line); });
    QObject::connect(controller_.get(), &VizController::sessionStopped, this,
                     [this] { onSessionStopped(); });
    QObject::connect(controller_.get(), &VizController::chargeUpdate, this,
                     [this](int a, int b, int c, int d, int e, double f) {
                         onChargeUpdate(a, b, c, d, e, f);
                     }, Qt::QueuedConnection);

    levelTimer_ = new QTimer(this);
    QObject::connect(levelTimer_, &QTimer::timeout, this, [this] { onLevelTimer(); });
    levelTimer_->start(50);

    refreshDevices(true);
    refreshSongCount();
    linkService_.warmUp();
    linkSnapshot_[QStringLiteral("enabled")] = false;
    linkSnapshot_[QStringLiteral("listening")] = false;
    linkSnapshot_[QStringLiteral("error")] = QString();
    linkSnapshot_[QStringLiteral("node")] = QString();
    linkSnapshot_[QStringLiteral("interface")] = QString();
    linkSnapshot_[QStringLiteral("interfaces")] = QJsonArray();
    appendLog(QStringLiteral("VJVision 3.0 console bridge ready. Data folder: %1").arg(dataDir_));
    // Warm the ProDJ Link stack at launch. CDJ-3000X briefly reports
    // trackId=0 for ~7 s after VirtualCdj joins; doing that at startup means
    // toggling LINK on later can display the already-warm snapshot instantly.
    startLinkWorker();
    // ProDJ Link is intentionally kept on across launches when the user left
    // it enabled (scratch / deck-pause transitions rely on its metadata).
    if (prefs_.proLinkOn) toggleLink();
    // Input level is useful before/without starting the visualizer. A light
    // capture + spectrum lane feeds the console meter; it is paused while the
    // visualizer owns the device.
    startLevelMonitor();
}

ConsoleBridge::~ConsoleBridge() { shutdown(); }

QString ConsoleBridge::userDataDir() const {
    const QString dir = QDir(dataDir_).filePath(QStringLiteral("webview2"));
    QDir().mkpath(dir);
    return dir;
}

void ConsoleBridge::send(const QJsonObject& obj) {
    if (sender_) sender_(obj);
}

void ConsoleBridge::appendLog(const QString& line) {
    {
        QFile file(QDir(dataDir_).filePath(QStringLiteral("console.log")));
        if (file.open(QIODevice::Append | QIODevice::Text)) {
            file.write((nowStamp() + QStringLiteral("  ") + line + QStringLiteral("\n")).toUtf8());
        }
    }
    QJsonObject entry;
    entry[QStringLiteral("t")] = nowStamp();
    entry[QStringLiteral("text")] = line;
    logs_.push_back(entry);
    while (logs_.size() > 400) logs_.pop_front();
    if (ready_ && !shuttingDown_) {
        QJsonObject msg;
        msg[QStringLiteral("type")] = QStringLiteral("log");
        msg[QStringLiteral("entry")] = entry;
        send(msg);
    }
}

QJsonObject ConsoleBridge::batterySnapshot() const {
    QJsonObject b;
    b[QStringLiteral("curId")] = battery_.curId;
    b[QStringLiteral("curBar")] = battery_.curBar;
    b[QStringLiteral("candId")] = battery_.candId;
    b[QStringLiteral("candBar")] = battery_.candBar;
    b[QStringLiteral("ev")] = battery_.ev;
    b[QStringLiteral("conf")] = battery_.conf;
    return b;
}

QJsonObject ConsoleBridge::prefsSnapshot() const {
    QJsonObject p;
    p[QStringLiteral("deviceId")] = prefs_.deviceId;
    p[QStringLiteral("deviceIdx")] = prefs_.deviceIdx;
    p[QStringLiteral("musicDir")] = prefs_.musicDir;
    p[QStringLiteral("standbyPath")] = prefs_.standbyPath;
    p[QStringLiteral("bgVideoPath")] = prefs_.bgVideoPath;
    p[QStringLiteral("bgMode")] = prefs_.bgMode;
    p[QStringLiteral("bgColor")] = prefs_.bgColor;
    p[QStringLiteral("bgOverlayDepth")] = double(prefs_.bgOverlayDepth);
    p[QStringLiteral("fxTexture")] = prefs_.fxTexture;
    p[QStringLiteral("performanceMode")] = prefs_.performanceMode;
    p[QStringLiteral("vizMode")] = prefs_.vizMode;
    p[QStringLiteral("djName")] = prefs_.djName;
    p[QStringLiteral("logoSizeStandby")] = double(prefs_.logoSizeStandby);
    p[QStringLiteral("logoSizePlaying")] = double(prefs_.logoSizePlaying);
    p[QStringLiteral("language")] = prefs_.language;
    return p;
}

QJsonArray ConsoleBridge::devicesSnapshot() const {
    QJsonArray arr;
    for (const auto& d : devices_) {
        QJsonObject o;
        o[QStringLiteral("index")] = d.index;
        o[QStringLiteral("id")] = d.id;
        o[QStringLiteral("name")] = d.name;
        o[QStringLiteral("shortName")] = d.shortName;
        o[QStringLiteral("isLoopback")] = d.isLoopback;
        arr.append(o);
    }
    return arr;
}

QJsonObject ConsoleBridge::stateSnapshot() const {
    QJsonObject st;
    st[QStringLiteral("version")] = QString::fromUtf8(kAppVersion);
    st[QStringLiteral("language")] = prefs_.language;
    st[QStringLiteral("dataDir")] = dataDir_;
    st[QStringLiteral("dbPath")] = dbPath_;
    st[QStringLiteral("dbExists")] = dbExists_;
    st[QStringLiteral("songCount")] = songCount_ >= 0 ? QJsonValue(songCount_) : QJsonValue(QJsonValue::Null);
    st[QStringLiteral("devices")] = devicesSnapshot();
    st[QStringLiteral("prefs")] = prefsSnapshot();
    st[QStringLiteral("indexing")] = indexing_;
    st[QStringLiteral("cancelling")] = indexing_ && cancelRequested_;
    QJsonObject prog;
    prog[QStringLiteral("done")] = progressDone_;
    prog[QStringLiteral("total")] = progressTotal_;
    prog[QStringLiteral("info")] = progressInfo_;
    st[QStringLiteral("indexProgress")] = prog;
    if (result_.valid) {
        QJsonObject r;
        r[QStringLiteral("ok")] = result_.ok;
        r[QStringLiteral("skipped")] = result_.skipped;
        r[QStringLiteral("failed")] = result_.failed;
        r[QStringLiteral("cancelled")] = result_.cancelled;
        st[QStringLiteral("indexResult")] = r;
    } else {
        st[QStringLiteral("indexResult")] = QJsonValue(QJsonValue::Null);
    }
    st[QStringLiteral("running")] = controller_ && controller_->isRunning();
    st[QStringLiteral("battery")] = batterySnapshot();
    st[QStringLiteral("link")] = linkSnapshot_;
    st[QStringLiteral("players")] = playersSnapshot_;
    st[QStringLiteral("update")] = updater_ ? updater_->snapshot() : QJsonObject();
    return st;
}

void ConsoleBridge::sendState() {
    if (!ready_ || shuttingDown_) return;
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("state");
    msg[QStringLiteral("state")] = stateSnapshot();
    send(msg);
}

void ConsoleBridge::sendInit() {
    ready_ = true;
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("init");
    msg[QStringLiteral("state")] = stateSnapshot();
    QJsonArray arr;
    for (const auto& e : logs_) arr.append(e);
    msg[QStringLiteral("logs")] = arr;
    send(msg);
    lastLevelSent_ = -1.f;
    onLevelTimer();
    if (updater_ && !updateCheckStarted_) {
        updateCheckStarted_ = true;
        // Startup check runs in the background well after the console is
        // interactive; it never blocks audio / ProDJ Link / the UI.
        QTimer::singleShot(1800, this, [this] {
            if (updater_ && !shuttingDown_) updater_->check(false);
        });
    }
}

void ConsoleBridge::onUpdateState(const QJsonObject& state) {
    if (shuttingDown_) return;
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("update");
    msg[QStringLiteral("update")] = state;
    send(msg);
    if (!ready_) return;
    const QString st = state.value(QStringLiteral("status")).toString();
    if (st == lastUpdateStatus_) return;
    const QString ver = state.value(QStringLiteral("latest")).toString();
    if (st == QStringLiteral("available")) {
        sendToast(QStringLiteral("info"),
                  tr2(QStringLiteral("发现新版本 v%1，正在后台下载…"),
                      QStringLiteral("Update v%1 available — downloading…")).arg(ver));
    } else if (st == QStringLiteral("ready")) {
        sendToast(QStringLiteral("info"),
                  tr2(QStringLiteral("更新 v%1 已下载并通过校验 · 点击左下 UPDATE 重启并更新"),
                      QStringLiteral("Update v%1 downloaded & verified · click UPDATE to restart")).arg(ver));
    } else if (st == QStringLiteral("upToDate") && state.value(QStringLiteral("manual")).toBool()) {
        sendToast(QStringLiteral("info"),
                  tr2(QStringLiteral("已是最新版本 v%1"),
                      QStringLiteral("You are on the latest version v%1"))
                      .arg(state.value(QStringLiteral("current")).toString()));
    } else if (st == QStringLiteral("error") &&
               (state.value(QStringLiteral("manual")).toBool() ||
                lastUpdateStatus_ == QStringLiteral("applying"))) {
        sendToast(QStringLiteral("error"),
                  tr2(QStringLiteral("更新失败：%1"), QStringLiteral("Update failed: %1"))
                      .arg(state.value(QStringLiteral("error")).toString()));
    }
    lastUpdateStatus_ = st;
}

void ConsoleBridge::openUpdatePage() {
    QString url = updater_ ? updater_->releasePageUrl()
                           : QStringLiteral("https://github.com/ichiryu0021/VJVision/releases");
    if (!url.startsWith(QStringLiteral("https://github.com/ichiryu0021/VJVision"), Qt::CaseInsensitive))
        url = QStringLiteral("https://github.com/ichiryu0021/VJVision/releases");
    const std::wstring w = url.toStdWString();
    ShellExecuteW(owner_, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void ConsoleBridge::sendToast(const QString& level, const QString& text) {
    if (!ready_ || shuttingDown_) return;
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("toast");
    msg[QStringLiteral("level")] = level;
    msg[QStringLiteral("text")] = text;
    send(msg);
}

void ConsoleBridge::refreshDevices(bool persist) {
    devices_.clear();
    const auto list = WasapiCapture::listDevices();
    for (const auto& d : list) {
        DeviceRow row;
        row.index = d.index;
        row.id = QString::fromWCharArray(d.id.c_str());
        row.name = QString::fromWCharArray(d.name.c_str());
        row.shortName = clippedName(row.name);
        row.isLoopback = d.isLoopback;
        devices_.push_back(row);
    }

    int selectIdx = 0; // 0 = default; 1..N = devices_[selectIdx-1]
    bool found = prefs_.deviceIdx < 0 && prefs_.deviceId.isEmpty();
    int legacyRow = -1;
    for (int i = 0; i < static_cast<int>(devices_.size()); ++i) {
        const auto& d = devices_[i];
        if (!prefs_.deviceId.isEmpty() && d.id == prefs_.deviceId) { selectIdx = i + 1; found = true; }
        if (prefs_.deviceId.isEmpty() && prefs_.deviceIdx == d.index) legacyRow = i + 1;
    }
    if (!found) {
        if (legacyRow >= 0) {
            selectIdx = legacyRow;
            found = true;
        } else if (prefs_.deviceIdx >= 0 || !prefs_.deviceId.isEmpty()) {
            appendLog(QStringLiteral("[ui] saved audio device unavailable — falling back to default loopback."));
            selectIdx = 0;
        }
    }
    const int resolvedIdx = selectIdx > 0 ? devices_[selectIdx - 1].index : -1;
    const QString resolvedId = selectIdx > 0 ? devices_[selectIdx - 1].id : QString();
    if (resolvedIdx != prefs_.deviceIdx || resolvedId != prefs_.deviceId) {
        prefs_.deviceIdx = resolvedIdx;
        prefs_.deviceId = resolvedId;
        if (persist) prefs_.save();
    }
    if (levelMonitorRunning_ && (!controller_ || !controller_->isRunning())) restartLevelMonitor();
}

void ConsoleBridge::refreshSongCount() {
    dbExists_ = QFileInfo::exists(dbPath_);
    if (!dbExists_) { songCount_ = -1; return; }
    FpDb db;
    if (db.open(dbPath_.toStdString())) songCount_ = static_cast<int>(db.listSongs().size());
    else songCount_ = -1;
}

void ConsoleBridge::syncController() {
    if (!controller_) return;
    controller_->setMatchParams(prefs_.match);
    controller_->setStandbyPath(fileUrl(prefs_.standbyPath.trimmed()));
    const QString bg = (prefs_.bgMode == 1) ? fileUrl(prefs_.bgVideoPath.trimmed()) : QString();
    controller_->setBgVideoPath(bg);
    controller_->setBgOverlayDepth(prefs_.bgOverlayDepth);
    controller_->setBgColor(prefs_.bgColor);
    controller_->setVizMode(prefs_.vizMode);
    controller_->setDjName(prefs_.djName);
    controller_->setBgMode(prefs_.bgMode);
    controller_->setFxTexture(prefs_.fxTexture);
    controller_->setPerformanceMode(prefs_.performanceMode);
    controller_->setLogoSizeStandby(prefs_.logoSizeStandby);
    controller_->setLogoSizePlaying(prefs_.logoSizePlaying);
}

void ConsoleBridge::applyPrefs(const QJsonObject& patch) {
    bool changed = false;
    bool deviceChanged = false;
    auto has = [&](const char* k) { return patch.contains(QString::fromLatin1(k)); };

    if (has("language")) {
        const QString v = patch.value(QStringLiteral("language")).toString();
        if ((v == QStringLiteral("zh") || v == QStringLiteral("en")) && v != prefs_.language) {
            prefs_.language = v; changed = true;
        }
    }
    if (has("musicDir")) {
        const QString v = patch.value(QStringLiteral("musicDir")).toString().trimmed();
        if (v != prefs_.musicDir) { prefs_.musicDir = v; changed = true; }
    }
    if (has("standbyPath")) {
        const QString v = patch.value(QStringLiteral("standbyPath")).toString().trimmed();
        if (v != prefs_.standbyPath) { prefs_.standbyPath = v; changed = true; }
    }
    if (has("bgVideoPath")) {
        const QString v = patch.value(QStringLiteral("bgVideoPath")).toString().trimmed();
        if (v != prefs_.bgVideoPath) { prefs_.bgVideoPath = v; changed = true; }
    }
    if (has("bgMode")) {
        const int v = patch.value(QStringLiteral("bgMode")).toInt(prefs_.bgMode);
        if ((v == 0 || v == 1) && v != prefs_.bgMode) { prefs_.bgMode = v; changed = true; }
    }
    if (has("bgColor")) {
        const QString v = patch.value(QStringLiteral("bgColor")).toString();
        static const QRegularExpression re(QStringLiteral("^#[0-9a-fA-F]{6}$"));
        if (re.match(v).hasMatch() && v != prefs_.bgColor) { prefs_.bgColor = v; changed = true; }
    }
    if (has("bgOverlayDepth")) {
        const double v = std::clamp(patch.value(QStringLiteral("bgOverlayDepth")).toDouble(double(prefs_.bgOverlayDepth)), 0.0, 1.0);
        if (std::abs(float(v) - prefs_.bgOverlayDepth) > 0.0005f) { prefs_.bgOverlayDepth = float(v); changed = true; }
    }
    if (has("fxTexture")) {
        const int v = patch.value(QStringLiteral("fxTexture")).toInt(prefs_.fxTexture);
        if (v >= -1 && v <= 2 && v != prefs_.fxTexture) { prefs_.fxTexture = v; changed = true; }
    }
    if (has("performanceMode")) {
        const int v = patch.value(QStringLiteral("performanceMode")).toInt(prefs_.performanceMode);
        if (v >= 0 && v <= 3 && v != prefs_.performanceMode) { prefs_.performanceMode = v; changed = true; }
    }
    if (has("vizMode")) {
        const int v = patch.value(QStringLiteral("vizMode")).toInt(prefs_.vizMode);
        if (v >= 0 && v <= 2 && v != prefs_.vizMode) { prefs_.vizMode = v; changed = true; }
    }
    if (has("djName")) {
        QString v = patch.value(QStringLiteral("djName")).toString().toUpper();
        v.remove(QRegularExpression(QStringLiteral("[^A-Z0-9 ]")));
        v.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
        v = v.trimmed().left(20).trimmed();
        if (v.isEmpty()) v = QStringLiteral("VJVISION");
        if (v != prefs_.djName) { prefs_.djName = v; changed = true; }
    }
    if (has("logoSizeStandby")) {
        const float v = float(std::clamp(patch.value(QStringLiteral("logoSizeStandby")).toDouble(double(prefs_.logoSizeStandby)), 0.3, 1.5));
        if (std::abs(v - prefs_.logoSizeStandby) > 0.0005f) { prefs_.logoSizeStandby = v; changed = true; }
    }
    if (has("logoSizePlaying")) {
        const float v = float(std::clamp(patch.value(QStringLiteral("logoSizePlaying")).toDouble(double(prefs_.logoSizePlaying)), 0.05, 0.8));
        if (std::abs(v - prefs_.logoSizePlaying) > 0.0005f) { prefs_.logoSizePlaying = v; changed = true; }
    }
    if (has("deviceId")) {
        if (controller_ && controller_->isRunning()) {
            appendLog(QStringLiteral("[ui] audio device change ignored: session is running."));
        } else {
            const QString id = patch.value(QStringLiteral("deviceId")).toString();
            int idx = -1;
            for (const auto& d : devices_) if (d.id == id) { idx = d.index; break; }
            if (idx != prefs_.deviceIdx || id != prefs_.deviceId) {
                prefs_.deviceIdx = idx;
                prefs_.deviceId = idx >= 0 ? id : QString();
                changed = true;
                deviceChanged = true;
            }
        }
    }
    if (changed) {
        prefs_.save();
        syncController();
    }
    if (deviceChanged) restartLevelMonitor();
}

void ConsoleBridge::applyPrefsAndNotify(const QJsonObject& patch) {
    applyPrefs(patch);
    sendState();
}

void ConsoleBridge::onLevelTimer() {
    if (!controller_ || shuttingDown_) return;
    if (!ready_) return;
    std::vector<float> bins;
    float peak = 0.f;
    if (controller_->isRunning()) {
        peak = controller_->peak();
        bins = controller_->binsSnapshot();
    } else {
        peak = monitorLevel();
        bins = levelBins_;
    }
    peak = std::clamp(peak, 0.f, 1.f);
    bins.resize(VIZ_SPECTRUM_BINS, 0.f);
    QJsonArray arr;
    for (float b : bins) arr.append(std::round(std::clamp(b, 0.f, 1.f) * 1000.f) / 1000.0);
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("level");
    msg[QStringLiteral("value")] = double(peak);
    msg[QStringLiteral("bins")] = arr;
    send(msg);
    lastLevelSent_ = peak;
}

float ConsoleBridge::monitorLevel() {
    if (!levelMonitorRunning_ || levelCap_.deviceLost()) {
        monitorPeak_ = 0.f;
        std::fill(levelBins_.begin(), levelBins_.end(), 0.f);
        return 0.f;
    }
    const auto win = levelRing_.readLatest(SpectrumAnalyzer::FFT_SIZE);
    float rawPeak = 0.f;
    for (float s : win) {
        const float a = s < 0.f ? -s : s;
        if (a > rawPeak) rawPeak = a;
    }
    float target = 0.f;
    if (rawPeak > 1e-4f) {
        // Normalise the analysis window to the current peak first: a quiet
        // line input otherwise falls under the analyzer's -65 dBFS floor and
        // only the lowest band survives. This changes the spectrum shape for
        // display only; PEAK still comes from the real capture level.
        std::vector<float> normWin = win;
        const float scale = std::min(0.5f / std::max(rawPeak, 1e-5f), 4000.f);
        for (float& s : normWin) s = std::clamp(s * scale, -1.f, 1.f);
        levelAnalyzer_.analyze(normWin.data(), normWin.size(), levelBins_.data(), levelRawBins_.data());
        float bandMax = 0.f;
        for (float b : levelBins_) bandMax = std::max(bandMax, b);
        const float db = 20.f * std::log10(std::max(rawPeak, 1e-7f));
        const float dbLevel = std::clamp((db + 56.f) / 56.f, 0.f, 1.f);
        target = std::clamp(std::max(dbLevel, 0.08f + 0.92f * bandMax), 0.f, 1.f);
    } else {
        std::fill(levelBins_.begin(), levelBins_.end(), 0.f);
    }
    if (target > monitorPeak_) monitorPeak_ = target;
    else monitorPeak_ = target + (monitorPeak_ - target) * 0.82f;
    if (monitorPeak_ < 0.004f) monitorPeak_ = 0.f;
    return monitorPeak_;
}

void ConsoleBridge::startLevelMonitor() {
    if (shuttingDown_ || levelMonitorRunning_) return;
    levelRing_.clear();
    levelAnalyzer_.reset();
    std::fill(levelBins_.begin(), levelBins_.end(), 0.f);
    std::fill(levelRawBins_.begin(), levelRawBins_.end(), 0.f);
    monitorPeak_ = 0.f;
    levelCap_.openEndpoint(prefs_.deviceId.toStdWString());
    levelMonitorRunning_ = levelCap_.start(&levelRing_);
    if (!levelMonitorRunning_) appendLog(QStringLiteral("[ui] input level monitor failed to start."));
}

void ConsoleBridge::stopLevelMonitor() {
    if (!levelMonitorRunning_) return;
    levelCap_.stop();
    levelMonitorRunning_ = false;
    monitorPeak_ = 0.f;
    levelRing_.clear();
}

void ConsoleBridge::restartLevelMonitor() {
    if (shuttingDown_) return;
    if (controller_ && controller_->isRunning()) return;
    stopLevelMonitor();
    startLevelMonitor();
}

void ConsoleBridge::onChargeUpdate(int curId, int curBar, int candId, int candBar, int ev, double conf) {
    if (shuttingDown_) return;
    battery_.curId = curId;
    battery_.curBar = curBar;
    battery_.candId = candId;
    battery_.candBar = candBar;
    battery_.ev = ev;
    battery_.conf = conf;
    if (!ready_) return;
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("battery");
    msg[QStringLiteral("battery")] = batterySnapshot();
    send(msg);
}

void ConsoleBridge::onSessionStopped() {
    if (shuttingDown_) return;
    battery_ = BatterySnap{};
    lastLevelSent_ = 0.f;
    if (ready_) {
        QJsonObject lvl;
        lvl[QStringLiteral("type")] = QStringLiteral("level");
        lvl[QStringLiteral("value")] = 0;
        send(lvl);
        sendState();
    }
    if (!shuttingDown_) startLevelMonitor();
}

void ConsoleBridge::startViz() {
    if (!controller_ || controller_->isRunning()) return;
    prefs_.save();
    stopLevelMonitor();
    const QString db = dbExists_ ? dbPath_ : QString();
    if (db.isEmpty()) appendLog(QStringLiteral("No VJVision.db in data folder — viz runs without track matching"));
    const bool ok = controller_->start(db.toStdString(), prefs_.deviceId.toStdWString());
    if (!ok) {
        appendLog(QStringLiteral("ERROR: failed to start visualizer."));
        sendToast(QStringLiteral("error"), tr2(QStringLiteral("可视化启动失败，请查看日志。"), QStringLiteral("Visualizer failed to start; check the event stream.")));
        sendState();
        startLevelMonitor();
        return;
    }
    syncController();
    battery_ = BatterySnap{};
    appendLog(QStringLiteral("Visualizer session started (device=%1).")
                  .arg(prefs_.deviceId.isEmpty() ? QStringLiteral("default loopback") : QStringLiteral("selected endpoint")));
    sendState();
}

void ConsoleBridge::stopViz() {
    if (!controller_ || !controller_->isRunning()) return;
    controller_->stop();
    appendLog(QStringLiteral("Visualizer session stopped."));
    sendState();
}

void ConsoleBridge::toggleViz() {
    if (!controller_) return;
    if (controller_->isRunning()) stopViz();
    else startViz();
}

void ConsoleBridge::onIndexProgress(int done, int total, const QString& info) {
    if (shuttingDown_) return;
    progressDone_ = done;
    progressTotal_ = total;
    progressInfo_ = info;
    sendState();
}

void ConsoleBridge::finishIndex(int ok, int skipped, int failed) {
    if (shuttingDown_) return;
    const bool wasCancelled = cancelFlag_.load();
    indexing_ = false;
    cancelRequested_ = false;
    cancelFlag_.store(false);
    result_.valid = true;
    result_.cancelled = wasCancelled;
    result_.ok = ok;
    result_.skipped = skipped;
    result_.failed = failed;
    refreshSongCount();
    if (wasCancelled) {
        appendLog(QStringLiteral("Analysis cancelled: ok=%1 skipped=%2 failed=%3").arg(ok).arg(skipped).arg(failed));
    } else {
        appendLog(QStringLiteral("Analysis complete: ok=%1 skipped=%2 failed=%3").arg(ok).arg(skipped).arg(failed));
    }
    sendState();
}

void ConsoleBridge::startIndex() {
    if (indexing_) return;
    const QString dir = prefs_.musicDir.trimmed();
    if (dir.isEmpty()) {
        appendLog(QStringLiteral("[ui] need a music directory first."));
        sendToast(QStringLiteral("warn"), tr2(QStringLiteral("请先选择音乐目录"), QStringLiteral("Pick a music directory first")));
        return;
    }
    if (indexThread_.joinable()) indexThread_.join();
    QDir().mkpath(dataDir_);
    const QString finalDb = dbPath_;
    indexing_ = true;
    cancelRequested_ = false;
    cancelFlag_.store(false);
    result_ = IndexResultSnap{};
    progressDone_ = 0;
    progressTotal_ = 0;
    progressInfo_.clear();
    appendLog(QStringLiteral("Analysis started: %1").arg(dir));
    sendState();

    indexThread_ = std::thread([this, dir, finalDb] {
        try {
            FpDb db;
            if (!db.open(finalDb.toStdString())) {
                QMetaObject::invokeMethod(this, [this] {
                    appendLog(QStringLiteral("Analysis failed: cannot open database."));
                    finishIndex(0, 0, 0);
                }, Qt::QueuedConnection);
                return;
            }
            Indexer indexer;
            const IndexResult res = indexer.indexDirectory(dir.toStdString(), db, 0,
                [this](const IndexProgress& p) {
                    const int done = p.done, total = p.total;
                    const QString info = QString::fromStdString(p.info);
                    QMetaObject::invokeMethod(this, [this, done, total, info] {
                        onIndexProgress(done, total, info);
                    }, Qt::QueuedConnection);
                }, &cancelFlag_);
            QMetaObject::invokeMethod(this, [this, res] {
                finishIndex(res.indexedOk, res.skipped, res.failed);
            }, Qt::QueuedConnection);
        } catch (const std::exception& e) {
            const QString msg = QString::fromUtf8(e.what());
            QMetaObject::invokeMethod(this, [this, msg] {
                appendLog(QStringLiteral("Analysis failed: %1").arg(msg));
                finishIndex(0, 0, 0);
            }, Qt::QueuedConnection);
        } catch (...) {
            QMetaObject::invokeMethod(this, [this] {
                appendLog(QStringLiteral("Analysis failed: unknown error."));
                finishIndex(0, 0, 0);
            }, Qt::QueuedConnection);
        }
    });
}

void ConsoleBridge::cancelIndex() {
    if (!indexing_ || cancelRequested_) return;
    cancelRequested_ = true;
    cancelFlag_.store(true);
    appendLog(QStringLiteral("Analysis cancellation requested…"));
    sendState();
}

void ConsoleBridge::forceReindex() {
    if (indexing_) return;
    const QString dir = prefs_.musicDir.trimmed();
    if (dir.isEmpty()) {
        appendLog(QStringLiteral("[ui] need a music directory first."));
        sendToast(QStringLiteral("warn"), tr2(QStringLiteral("请先选择音乐目录"), QStringLiteral("Pick a music directory first")));
        return;
    }
    if (indexThread_.joinable()) indexThread_.join();
    if (controller_ && controller_->isRunning()) {
        controller_->stop();
        appendLog(QStringLiteral("Visualizer stopped before archive rebuild."));
    }
    QDir().mkpath(dataDir_);
    FpDb db;
    if (db.open(dbPath_.toStdString())) {
        db.clear();
        db.vacuum();
        db.close();
    }
    appendLog(QStringLiteral("Database cleared; re-analyzing…"));
    refreshSongCount();
    startIndex();
}

void ConsoleBridge::browseFor(const QString& target) {
    if (target == QStringLiteral("musicDir")) {
        const QString picked = pickFolder(owner_, tr2(QStringLiteral("选择音乐目录"), QStringLiteral("Choose music directory")));
        if (!picked.isEmpty()) {
            QJsonObject patch; patch[QStringLiteral("musicDir")] = picked;
            applyPrefsAndNotify(patch);
        }
    } else if (target == QStringLiteral("standby")) {
        const QString picked = pickFile(owner_, tr2(QStringLiteral("选择待机 Logo"), QStringLiteral("Choose standby logo")),
            L"Images (*.png;*.jpg;*.jpeg;*.gif;*.webp)", L"*.png;*.jpg;*.jpeg;*.gif;*.webp");
        if (!picked.isEmpty()) { QJsonObject patch; patch[QStringLiteral("standbyPath")] = picked; applyPrefsAndNotify(patch); }
    } else if (target == QStringLiteral("bgVideo")) {
        const QString picked = pickFile(owner_, tr2(QStringLiteral("选择背景媒体"), QStringLiteral("Choose background media")),
            L"Background (*.gif;*.webp;*.png;*.jpg;*.jpeg;*.mp4;*.mov;*.mkv;*.avi)",
            L"*.gif;*.webp;*.png;*.jpg;*.jpeg;*.mp4;*.mov;*.mkv;*.avi");
        if (!picked.isEmpty()) { QJsonObject patch; patch[QStringLiteral("bgVideoPath")] = picked; applyPrefsAndNotify(patch); }
    }
}

void ConsoleBridge::openPath(const QString& target) {
    QString path;
    if (target == QStringLiteral("dataDir")) path = dataDir_;
    else if (target == QStringLiteral("musicDir")) path = prefs_.musicDir.trimmed();
    if (path.isEmpty() || !QDir(path).exists()) {
        appendLog(QStringLiteral("[ui] folder does not exist: %1").arg(path));
        sendToast(QStringLiteral("warn"), tr2(QStringLiteral("目录不存在或无法打开"), QStringLiteral("Folder does not exist or cannot be opened")));
        return;
    }
    const std::wstring wp = QDir::toNativeSeparators(path).toStdWString();
    const HINSTANCE res = ShellExecuteW(nullptr, L"open", wp.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        appendLog(QStringLiteral("[ui] failed to open folder: %1").arg(path));
        sendToast(QStringLiteral("warn"), tr2(QStringLiteral("目录不存在或无法打开"), QStringLiteral("Folder does not exist or cannot be opened")));
    }
}

void ConsoleBridge::toggleLink() {
    if (linkWanted_) {
        linkWanted_ = false;
        if (prefs_.proLinkOn) { prefs_.proLinkOn = false; prefs_.save(); }
        ++linkGeneration_;
        // Keep the worker warm (see startLinkWorker): re-joining the LAN makes
        // CDJs replay their 7 s trackId=0 transient, so only hide the data here.
        linkSnapshot_ = QJsonObject{
            {QStringLiteral("enabled"), false},
            {QStringLiteral("listening"), false},
            {QStringLiteral("error"), QString()},
            {QStringLiteral("node"), QString()},
            {QStringLiteral("interface"), QString()},
            {QStringLiteral("interfaces"), QJsonArray()},
        };
        playersSnapshot_ = QJsonArray();
        lastLinkSig_.clear();
        clearVizLinkFallback();
        appendLog(QStringLiteral("[link] ProDJ Link monitoring stopped."));
        sendState();
        return;
    }
    linkWanted_ = true;
    if (!prefs_.proLinkOn) { prefs_.proLinkOn = true; prefs_.save(); }
    ++linkGeneration_;
    clearVizLinkFallback();
    linkSnapshot_[QStringLiteral("enabled")] = true;
    linkSnapshot_[QStringLiteral("listening")] = false;
    linkSnapshot_[QStringLiteral("error")] = QString();
    linkSnapshot_[QStringLiteral("node")] = QString();
    playersSnapshot_ = QJsonArray();
    lastLinkSig_.clear();
    appendLog(QStringLiteral("[link] ProDJ Link monitoring starting…"));
    if (!linkService_.isRunning() ||
        (!warmLink_.isEmpty() && !warmLink_.value(QStringLiteral("error")).toString().isEmpty())) {
        startLinkWorker();
        sendState();
        return;
    }
    // Worker is already warm: adopt its latest snapshot immediately instead of
    // restarting VirtualCdj (which would cost another 7 s CDJ re-sync).
    if (!warmLink_.isEmpty() && warmLink_.value(QStringLiteral("listening")).toBool()) {
        onLinkSnapshot(warmLink_, warmPlayers_);
        return;
    }
    sendState();
}

void ConsoleBridge::startLinkWorker() {
    if (linkService_.isRunning()) return;
    const int workerGen = ++linkWorkerGeneration_;
    linkService_.start([this, workerGen](const QJsonObject& link, const QJsonArray& players) {
        QMetaObject::invokeMethod(this, [this, workerGen, link, players] {
            if (shuttingDown_ || workerGen != linkWorkerGeneration_) return;
            warmLink_ = link;
            warmPlayers_ = players;
            if (!linkWanted_) return; // silently refresh the warm cache
            onLinkSnapshot(link, players);
        }, Qt::QueuedConnection);
    }, [this, workerGen](const QString& line) {
        QMetaObject::invokeMethod(this, [this, workerGen, line] {
            if (shuttingDown_ || workerGen != linkWorkerGeneration_ || !linkWanted_) return;
            appendLog(QStringLiteral("[link] ") + line);
        }, Qt::QueuedConnection);
    });
}

void ConsoleBridge::clearVizLinkFallback(bool allowAudioHold) {
    ++linkHoldGeneration_;
    lastVizLinkKey_.clear();
    lastVizLinkNumber_ = 0;
    lastVizLinkTitle_.clear();
    lastVizLinkPosMs_ = -1.0;
    if (controller_) controller_->clearLinkFallback(allowAudioHold);
}

// The visualizer can use the ProDJ Link metadata as its track source while no
// fingerprint song is locked. Pick the playing deck (onAir / tempo master win
// when two decks are live), cache its art data URL next to the user data as a
// local cover file, and hand the result to VizController's worker.
void ConsoleBridge::updateVizLinkFallback(const QJsonArray& players, bool holdOnEmpty) {
    if (!controller_) return;
    QJsonObject best;
    int bestScore = -1;
    for (const QJsonValue& value : players) {
        const QJsonObject p = value.toObject();
        if (!p.value(QStringLiteral("online")).toBool() ||
            !p.value(QStringLiteral("playing")).toBool()) continue;
        const QString title = p.value(QStringLiteral("title")).toString().trimmed();
        if (title.isEmpty()) continue;
        const int score = (p.value(QStringLiteral("onAir")).toBool() ? 4 : 0) +
                          (p.value(QStringLiteral("master")).toBool() ? 2 : 0);
        if (score > bestScore) {
            bestScore = score;
            best = p;
        }
    }
    if (best.isEmpty()) {
        // Scratch / touch-jog flips the CDJ state playing→paused while the same
        // track stays loaded. Do NOT clear the fallback here: clearing resets
        // the audio-hold permission on the very next 400 ms snapshot (the key
        // fields are empty by then), which cut the audio hold to one publish
        // interval. Keep the fallback valid and mark it "soft paused" on the
        // controller; the worker then holds on real audio energy (audible
        // scratch = unlimited) and clears to standby after 1.4 s of silence.
        if (holdOnEmpty && !lastVizLinkKey_.isEmpty()) {
            QJsonObject same;
            for (const QJsonValue& value : players) {
                const QJsonObject p = value.toObject();
                if (!p.value(QStringLiteral("online")).toBool() ||
                    !p.value(QStringLiteral("loaded")).toBool()) continue;
                if (p.value(QStringLiteral("number")).toInt() != lastVizLinkNumber_) continue;
                const QString title = p.value(QStringLiteral("title")).toString().trimmed();
                if (!lastVizLinkTitle_.isEmpty() && !title.isEmpty() &&
                    title != lastVizLinkTitle_) continue;
                same = p;
                break;
            }
            if (!same.isEmpty()) {
                if (controller_) controller_->setLinkPaused(true);
                return;
            }
        }
        clearVizLinkFallback();
        return;
    }

    ++linkHoldGeneration_;   // a playing deck is visible: cancel pending hold-clear
    const QString title = best.value(QStringLiteral("title")).toString().trimmed();
    const QString artist = best.value(QStringLiteral("artist")).toString().trimmed();
    const QString album = best.value(QStringLiteral("album")).toString().trimmed();
    const QString art = best.value(QStringLiteral("artDataUrl")).toString();
    const QString artHash = QCryptographicHash::hash(art.toUtf8(), QCryptographicHash::Sha1)
                                .toHex().left(16);
    const QString key = QStringLiteral("%1|%2|%3|%4|%5|%6")
                            .arg(best.value(QStringLiteral("number")).toInt())
                            .arg(best.value(QStringLiteral("trackId")).toInt())
                            .arg(title)
                            .arg(artist)
                            .arg(album)
                            .arg(artHash);
    const double playedMs = best.value(QStringLiteral("timePlayedMs")).toDouble(0.0);
    lastVizLinkNumber_ = best.value(QStringLiteral("number")).toInt();
    lastVizLinkTitle_ = title;
    lastVizLinkPosMs_ = playedMs;
    if (controller_) controller_->setLinkPaused(false);
    if (key == lastVizLinkKey_) return;

    QString coverPath;
    if (art.startsWith(QStringLiteral("data:image/"), Qt::CaseInsensitive)) {
        const int comma = art.indexOf(QLatin1Char(','));
        if (comma > 0) {
            const QByteArray bytes = QByteArray::fromBase64(art.mid(comma + 1).toLatin1());
            if (!bytes.isEmpty()) {
                const QString cacheDir = QDir(dataDir_).filePath(QStringLiteral("link-cache"));
                if (QDir().mkpath(cacheDir)) {
                    const QString cacheFile = QDir(cacheDir).filePath(QStringLiteral("cover.jpg"));
                    QFile f(cacheFile);
                    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                        if (f.write(bytes) == bytes.size())
                            coverPath = QDir::fromNativeSeparators(cacheFile);
                        f.close();
                    }
                }
            }
        }
    }
    controller_->setLinkFallback(title, artist, album, coverPath, key);
    lastVizLinkKey_ = key;
}

void ConsoleBridge::onLinkSnapshot(const QJsonObject& link, const QJsonArray& players) {
    if (!linkWanted_ || shuttingDown_) return;
    const QString err = link.value(QStringLiteral("error")).toString();
    const bool listening = link.value(QStringLiteral("listening")).toBool();
    linkSnapshot_ = link;
    linkSnapshot_[QStringLiteral("enabled")] = err.isEmpty();
    playersSnapshot_ = players;
    updateVizLinkFallback(err.isEmpty() && listening ? players : QJsonArray(),
                          err.isEmpty() && listening);
    if (!err.isEmpty()) {
        linkWanted_ = false;
        appendLog(QStringLiteral("[link] %1").arg(err));
        sendToast(QStringLiteral("error"), tr2(QStringLiteral("ProDJ Link 启动失败：%1"), QStringLiteral("ProDJ Link failed to start: %1")).arg(err));
    } else if (listening) {
        QString signature = QString::number(players.size());
        QStringList summary;
        QStringList details;
        for (const auto& value : players) {
            const QJsonObject p = value.toObject();
            if (!p.value(QStringLiteral("online")).toBool()) continue;
            const bool hasArt = p.value(QStringLiteral("artDataUrl")).toString().startsWith(QStringLiteral("data:image"));
            details << QStringLiteral("P%1 duration=%2ms played=%3ms art=%4")
                .arg(p.value(QStringLiteral("number")).toInt())
                .arg(static_cast<qint64>(p.value(QStringLiteral("durationMs")).toDouble()))
                .arg(static_cast<qint64>(p.value(QStringLiteral("timePlayedMs")).toDouble()))
                .arg(hasArt ? QStringLiteral("yes") : QStringLiteral("no"));
            signature += QStringLiteral("|%1:%2:%3:%4:%5:%6")
                .arg(p.value(QStringLiteral("number")).toInt())
                .arg(p.value(QStringLiteral("title")).toString())
                .arg(p.value(QStringLiteral("playing")).toBool())
                .arg(p.value(QStringLiteral("bpm")).toDouble(), 0, 'f', 1)
                .arg(p.value(QStringLiteral("trackId")).toInt())
                .arg(p.value(QStringLiteral("state")).toString());
            summary << QStringLiteral("P%1 %2 / %3 [%4, %5 BPM]")
                .arg(p.value(QStringLiteral("number")).toInt())
                .arg(p.value(QStringLiteral("title")).toString())
                .arg(p.value(QStringLiteral("artist")).toString())
                .arg(p.value(QStringLiteral("state")).toString())
                .arg(p.value(QStringLiteral("bpm")).toDouble(), 0, 'f', 1);
        }
        if (signature != lastLinkSig_) {
            lastLinkSig_ = signature;
            if (summary.isEmpty()) appendLog(QStringLiteral("[link] listening — no players online yet."));
            else {
                appendLog(QStringLiteral("[link] %1 — %2").arg(link.value(QStringLiteral("node")).toString(), summary.join(QStringLiteral(" | "))));
                appendLog(QStringLiteral("[link] detail: ") + details.join(QStringLiteral(" | ")));
            }
        }
    }
    QJsonObject msg;
    msg[QStringLiteral("type")] = QStringLiteral("players");
    msg[QStringLiteral("link")] = linkSnapshot_;
    msg[QStringLiteral("players")] = playersSnapshot_;
    send(msg);
    sendState();
}

void ConsoleBridge::handleMessage(const QJsonObject& message) {
    if (shuttingDown_) return;
    const QString type = message.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("ready")) {
        sendInit();
    } else if (type == QStringLiteral("toggle-viz")) {
        toggleViz();
    } else if (type == QStringLiteral("refresh-devices")) {
        refreshDevices(true);
        appendLog(QStringLiteral("Audio devices refreshed."));
        sendState();
    } else if (type == QStringLiteral("setPrefs")) {
        applyPrefsAndNotify(message.value(QStringLiteral("patch")).toObject());
    } else if (type == QStringLiteral("browse")) {
        browseFor(message.value(QStringLiteral("target")).toString());
    } else if (type == QStringLiteral("openPath")) {
        openPath(message.value(QStringLiteral("target")).toString());
    } else if (type == QStringLiteral("analyze")) {
        startIndex();
    } else if (type == QStringLiteral("cancel-analysis")) {
        cancelIndex();
    } else if (type == QStringLiteral("reindex")) {
        forceReindex();
    } else if (type == QStringLiteral("toggle-link")) {
        toggleLink();
    } else if (type == QStringLiteral("set-link-interface")) {
        // Interface selection is not exposed by beat-link-cpp on Windows yet.
    } else if (type == QStringLiteral("updateCheck")) {
        if (updater_) updater_->check(true);
    } else if (type == QStringLiteral("updateApply")) {
        if (updater_) updater_->applyAndRestart();
    } else if (type == QStringLiteral("updateOpenPage")) {
        openUpdatePage();
    } else {
        appendLog(QStringLiteral("[bridge] unknown message type: %1").arg(type));
    }
}

void ConsoleBridge::shutdown() {
    if (shuttingDown_) return;
    shuttingDown_ = true;
    if (updater_) {
        updater_->setStateCallback(nullptr);
        updater_->setLogCallback(nullptr);
        updater_->setApplyCallback(nullptr);
    }
    if (levelTimer_) levelTimer_->stop();
    stopLevelMonitor();
    cancelFlag_.store(true);
    if (indexThread_.joinable()) indexThread_.join();
    ++linkGeneration_;
    linkWanted_ = false;
    linkService_.stop();
    if (controller_) controller_->stop();
    prefs_.save();
    ready_ = false;
}

} // namespace vj
