#include "prodjlink_service.h"

#include <beatlink/BeatLink.hpp>
#include <beatlink/Util.hpp>
#include <beatlink/data/WaveformFinder.hpp>
#include <beatlink/dbserver/ConnectionManager.hpp>

#include <QBuffer>
#include <QByteArray>
#include <QImage>
#include <QString>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <utility>

namespace vj {
namespace {

std::string labelOf(const std::optional<beatlink::data::SearchableItem>& item) {
    return item ? item->getLabel() : std::string();
}

QString slotName(int slot) {
    switch (slot) {
    case 1: return QStringLiteral("CD");
    case 2: return QStringLiteral("SD 1");
    case 3: return QStringLiteral("USB 1");
    case 4: return QStringLiteral("COLLECTION");
    case 7: return QStringLiteral("USB 2");
    default: return QStringLiteral("—");
    }
}

struct ArtCache {
    QString key;
    QString dataUrl;
};
ArtCache gArt[7];

QString artDataUrl(int player, int trackId, const std::shared_ptr<beatlink::data::AlbumArt>& art) {
    if (!art || art->getRawSize() == 0 || trackId == 0) {
        gArt[player].key.clear();
        gArt[player].dataUrl.clear();
        return {};
    }
    const QString key = QStringLiteral("%1:%2:%3").arg(trackId).arg(art->getRawSize()).arg(QString::fromStdString(art->getImageFormat()));
    if (gArt[player].key == key) return gArt[player].dataUrl;
    const auto raw = art->getRawBytes();
    QImage image = QImage::fromData(reinterpret_cast<const uchar*>(raw.data()), static_cast<int>(raw.size()));
    if (image.isNull()) {
        gArt[player].key.clear();
        gArt[player].dataUrl.clear();
        return {};
    }
    if (image.width() > 192 || image.height() > 192) {
        image = image.scaled(192, 192, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    if (!image.save(&buffer, "JPG", 84)) {
        gArt[player].key.clear();
        gArt[player].dataUrl.clear();
        return {};
    }
    const QString url = QStringLiteral("data:image/jpeg;base64,") + QString::fromLatin1(jpeg.toBase64());
    gArt[player].key = key;
    gArt[player].dataUrl = url;
    return url;
}

} // namespace

ProDjLinkService::~ProDjLinkService() { stop(); }

void ProDjLinkService::warmUp() {
    try { beatlink::DeviceFinder::getInstance().start(); } catch (...) {}
    try { beatlink::dbserver::ConnectionManager::getInstance().start(); } catch (...) {}
}

void ProDjLinkService::start(SnapshotCallback callback, LogCallback logger) {
    if (thread_.joinable()) { stop_ = true; thread_.join(); }
    callback_ = std::move(callback);
    logger_ = std::move(logger);
    stop_ = false;
    running_ = true;
    error_.clear();
    for (auto& a : gArt) { a.key.clear(); a.dataUrl.clear(); }
    thread_ = std::thread(&ProDjLinkService::worker, this);
}

void ProDjLinkService::stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    running_ = false;
}

void ProDjLinkService::publish(bool listening, const QString& error) {
    if (!callback_) return;
    QJsonObject link;
    link[QStringLiteral("enabled")] = true;
    link[QStringLiteral("listening")] = listening;
    link[QStringLiteral("error")] = error;
    QString node;
    if (listening) {
        try { node = QString::fromStdString(beatlink::VirtualCdj::getInstance().getLocalAddress().to_string()); }
        catch (...) {}
    }
    link[QStringLiteral("node")] = node;
    link[QStringLiteral("interface")] = QString();
    link[QStringLiteral("interfaces")] = QJsonArray();
    callback_(link, listening ? buildPlayers() : QJsonArray());
}

QJsonArray ProDjLinkService::buildPlayers() {
    QJsonArray players;
    auto& vcdj = beatlink::VirtualCdj::getInstance();
    auto& metadataFinder = beatlink::data::MetadataFinder::getInstance();
    auto& timeFinder = beatlink::data::TimeFinder::getInstance();
    auto& artFinder = beatlink::data::ArtFinder::getInstance();

    for (int n = 1; n <= 6; ++n) {
        QJsonObject p;
        p[QStringLiteral("number")] = n;
        auto update = vcdj.getLatestStatusFor(n);
        auto status = std::dynamic_pointer_cast<beatlink::CdjStatus>(update);
        if (!update || !status) {
            p[QStringLiteral("online")] = false;
            players.append(p);
            continue;
        }
        p[QStringLiteral("online")] = true;
        const bool playing = status->isPlaying();
        const bool loaded = status->isTrackLoaded();
        p[QStringLiteral("playing")] = playing;
        p[QStringLiteral("paused")] = !playing && loaded;
        p[QStringLiteral("cued")] = false;
        p[QStringLiteral("state")] = playing ? QStringLiteral("playing") : (loaded ? QStringLiteral("paused") : QStringLiteral("stopped"));
        p[QStringLiteral("onAir")] = status->isOnAir();
        p[QStringLiteral("master")] = status->isTempoMaster();
        p[QStringLiteral("synced")] = status->isSynced();
        p[QStringLiteral("bpm")] = status->getBpm() / 100.0;
        p[QStringLiteral("effectiveBpm")] = status->getEffectiveTempo();
        const double pitch = beatlink::Util::pitchToPercentage(status->getPitch());
        p[QStringLiteral("pitch")] = pitch;
        p[QStringLiteral("pitchText")] = QStringLiteral("%1%2%").arg(pitch >= 0 ? QStringLiteral("+") : QString()).arg(pitch, 0, 'f', 1);
        p[QStringLiteral("beatWithinBar")] = status->getBeatWithinBar();
        p[QStringLiteral("beatNumber")] = status->getBeatNumber();
        const int trackId = status->getRekordboxId();
        const int slot = static_cast<int>(status->getTrackSourceSlot());
        p[QStringLiteral("trackId")] = trackId;
        p[QStringLiteral("loaded")] = loaded;
        p[QStringLiteral("sourceSlot")] = slot;
        p[QStringLiteral("source")] = slotName(slot);

        double durationMs = 0;
        int artTrackId = trackId;
        if (auto md = metadataFinder.getLatestMetadataFor(n)) {
            p[QStringLiteral("title")] = QString::fromStdString(md->getTitle());
            p[QStringLiteral("artist")] = QString::fromStdString(labelOf(md->getArtist()));
            p[QStringLiteral("album")] = QString::fromStdString(labelOf(md->getAlbum()));
            p[QStringLiteral("genre")] = QString::fromStdString(labelOf(md->getGenre()));
            p[QStringLiteral("key")] = QString::fromStdString(labelOf(md->getKey()));
            durationMs = std::max(0, md->getDuration()) * 1000.0;
            // CDJ-3000X flicks trackId to 0 for a few seconds after a new
            // VirtualCdj joins. Metadata survives that grace period; keep using
            // its track id for the artwork cache too so the cover does not
            // disappear until the status field recovers.
            if (artTrackId == 0) artTrackId = md->getTrackReference().getRekordboxId();
            if (status->getBpm() == 0 && md->getTempo() > 0) p[QStringLiteral("bpm")] = md->getTempo() / 100.0;
        }
        p[QStringLiteral("durationMs")] = durationMs;
        double playedMs = 0;
        try {
            const int64_t ms = timeFinder.getTimeFor(n);
            if (ms > 0) playedMs = static_cast<double>(ms);
        } catch (...) {}
        if (durationMs > 0) playedMs = std::min(playedMs, durationMs);
        p[QStringLiteral("timePlayedMs")] = playedMs;

        QString art;
        try { art = artDataUrl(n, artTrackId, artFinder.getLatestArtFor(n)); } catch (...) {}
        if (!art.isEmpty()) p[QStringLiteral("artDataUrl")] = art;
        players.append(p);
    }
    return players;
}

void ProDjLinkService::worker() {
    bool bfStarted = false, vcStarted = false, mfStarted = false, tfStarted = false, afStarted = false, wfStarted = false;
    auto& df = beatlink::DeviceFinder::getInstance();
    auto& bf = beatlink::BeatFinder::getInstance();
    auto& vc = beatlink::VirtualCdj::getInstance();
    auto& mf = beatlink::data::MetadataFinder::getInstance();
    auto& tf = beatlink::data::TimeFinder::getInstance();
    auto& af = beatlink::data::ArtFinder::getInstance();
    auto& wf = beatlink::data::WaveformFinder::getInstance();
    auto cleanup = [&] {
        try { if (wfStarted) wf.stop(); } catch (...) {}
        try { if (afStarted) af.stop(); } catch (...) {}
        try { if (tfStarted) tf.stop(); } catch (...) {}
        try { if (mfStarted) mf.stop(); } catch (...) {}
        try { if (vcStarted) vc.setSendingStatus(false); } catch (...) {}
        try { if (vcStarted) vc.stop(); } catch (...) {}
        try { if (bfStarted) bf.stop(); } catch (...) {}
        // Keep DeviceFinder + dbserver ConnectionManager warm between LINK
        // off/on toggles; they are passive listeners and are stopped on exit.
    };

    QString err;
    bool listening = false;
    auto log = [this](const QString& line) { if (logger_) logger_(line); };
    const auto workerStart = std::chrono::steady_clock::now();
    auto elapsedMs = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - workerStart)
            .count();
    };
    try {
        if (!df.start()) {
            err = QStringLiteral("DeviceFinder 启动失败（网络套接字不可用）");
        } else {
            bool haveDevice = false;
            // VirtualCdj::start() waits up to 100 s for the first device; probe briefly
            // first so an empty LAN fails fast instead of freezing the worker.
            for (int i = 0; i < 15 && !stop_.load(); ++i) {
                if (!df.getCurrentDevices().empty()) { haveDevice = true; break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (!haveDevice) {
                if (!stop_.load()) err = QStringLiteral("未发现 ProDJ Link 设备（请确认 CDJ / XDJ 与电脑在同一局域网）");
            } else if (stop_.load()) {
                err.clear();
            } else {
                // Port lookup only needs DeviceFinder announcements; run it
                // while VirtualCdj is still doing the claim staircase.
                try {
                    auto& cm = beatlink::dbserver::ConnectionManager::getInstance();
                    if (!cm.isRunning()) cm.start();
                } catch (...) {}
                if (!bf.start()) {
                    err = QStringLiteral("BeatFinder 启动失败");
                } else {
                    bfStarted = true;
                    try {
                        for (const auto& d : df.getCurrentDevices()) {
                            log(QStringLiteral("device: %1").arg(QString::fromStdString(d.toString())));
                        }
                    } catch (...) {}
                    log(QStringLiteral("timing: devices ready after %1 ms").arg(elapsedMs()));
                    auto pickFreeNumber = [&](int avoid) {
                        bool used[13] = {};
                        try {
                            for (const auto& d : df.getCurrentDevices()) {
                                const int n = d.getDeviceNumber();
                                if (n >= 1 && n <= 12) used[n] = true;
                            }
                        } catch (...) {}
                        if (avoid >= 1 && avoid <= 12) used[avoid] = true;
                        for (int n = 1; n <= 4; ++n) {
                            if (!used[n]) return n;
                        }
                        return 6;
                    };
                    vc.setDeviceName("VJVision");
                    int chosenNumber = pickFreeNumber(0);
                    bool vcOk = vc.start(static_cast<uint8_t>(chosenNumber));
                    int actualNumber = vcOk ? static_cast<int>(vc.getDeviceNumber()) : 0;
                    if (vcOk && actualNumber != chosenNumber && actualNumber > 4) {
                        // Another soft player (e.g. the Mac VJVision) claimed our
                        // number during discovery; CDJs rejected the claim and
                        // beat-link fell back to 6+ where the status beacon is
                        // unavailable. Retry another free 1-4 slot (usually 4)
                        // so status and metadata stay fast and compatible.
                        const int retryNumber = pickFreeNumber(chosenNumber);
                        log(QStringLiteral("VirtualCdj(%1) claim rejected; retrying with player %2")
                                .arg(chosenNumber)
                                .arg(retryNumber));
                        if (retryNumber >= 1 && retryNumber <= 4) {
                            try { vc.stop(); } catch (...) {}
                            vcStarted = false;
                            chosenNumber = retryNumber;
                            vcOk = vc.start(static_cast<uint8_t>(chosenNumber));
                            actualNumber = vcOk ? static_cast<int>(vc.getDeviceNumber()) : 0;
                        }
                    }
                    if (!vcOk) {
                        err = QStringLiteral("VirtualCdj 启动失败（端口被占用或设备号冲突？）");
                    } else {
                        vcStarted = true;
                        chosenNumber = actualNumber;
                        // Sending status is only valid for device numbers 1-4. If a
                        // collision could not be resolved, keep listening on 6+.
                        if (chosenNumber >= 1 && chosenNumber <= 4) {
                            try {
                                vc.setSendingStatus(true);
                                log(QStringLiteral("VirtualCdj status sender enabled (device %1)").arg(chosenNumber));
                            } catch (const std::exception& e) {
                                log(QStringLiteral("VirtualCdj setSendingStatus failed: %1").arg(QString::fromUtf8(e.what())));
                            }
                        } else {
                            log(QStringLiteral("VirtualCdj running as non-standard device %1 (status beacon off)").arg(chosenNumber));
                        }
                        mf.start(); mfStarted = true;
                        tf.start(); tfStarted = true;
                        af.start(); afStarted = true;
                        try {
                            wf.setPreferredStyle(beatlink::data::WaveformStyle::THREE_BAND);
                            wf.setFindDetails(false);
                            wf.start();
                            wfStarted = true;
                        } catch (...) {}
                        listening = true;
                        try {
                            log(QStringLiteral("VirtualCdj(%1) started: local=%2 broadcast=%3 (init %4 ms)")
                                    .arg(chosenNumber)
                                    .arg(QString::fromStdString(vc.getLocalAddress().to_string()),
                                         QString::fromStdString(vc.getBroadcastAddress().to_string()))
                                    .arg(elapsedMs()));
                        } catch (...) {}
                        publish(true, QString());
                        try {
                            auto& cm = beatlink::dbserver::ConnectionManager::getInstance();
                            log(QStringLiteral("timing: dbserver ports P2=%1 P3=%2")
                                    .arg(cm.getPlayerDBServerPort(2))
                                    .arg(cm.getPlayerDBServerPort(3)));
                        } catch (...) {}
                        auto nextPublish = std::chrono::steady_clock::now();
                        QString lastStatusSig;
                        bool firstMetaLogged = false;
                        bool wfLogged[7] = {};
                        while (!stop_.load()) {
                            const auto now = std::chrono::steady_clock::now();
                            if (now >= nextPublish) {
                                QString sig;
                                try {
                                    for (const auto& u : vc.getLatestStatus()) {
                                        if (!u) continue;
                                        sig += QStringLiteral("%1:%2;").arg(u->getDeviceNumber()).arg(QString::fromStdString(u->getDeviceName()));
                                    }
                                } catch (...) {}
                                if (sig != lastStatusSig) {
                                    lastStatusSig = sig;
                                    log(QStringLiteral("latest status updates: %1").arg(sig.isEmpty() ? QStringLiteral("none") : sig));
                                }
                                const auto pubStart = std::chrono::steady_clock::now();
                                publish(true, QString());
                                const auto pubMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                       std::chrono::steady_clock::now() - pubStart)
                                                       .count();
                                if (pubMs > 200) {
                                    log(QStringLiteral("timing: publish snapshot took %1 ms").arg(pubMs));
                                }
                                if (!firstMetaLogged) {
                                    for (int n = 1; n <= 6; ++n) {
                                        auto md = mf.getLatestMetadataFor(n);
                                        if (md && !md->getTitle().empty()) {
                                            firstMetaLogged = true;
                                            log(QStringLiteral("timing: first metadata after %1 ms").arg(elapsedMs()));
                                            break;
                                        }
                                    }
                                }
                                for (int n = 1; n <= 6; ++n) {
                                    if (wfLogged[n]) continue;
                                    auto wp = wf.getLatestPreviewFor(n);
                                    if (!wp || wp->getSegmentCount() <= 0) continue;
                                    wfLogged[n] = true;
                                    QString sample;
                                    try {
                                        const int segs = wp->getSegmentCount();
                                        for (int k = 0; k < 3; ++k) {
                                            const int idx = std::min(segs - 1, (segs * (k + 1)) / 4);
                                            if (wp->getStyle() == beatlink::data::WaveformStyle::THREE_BAND) {
                                                sample += QStringLiteral(" [%1: L%2 M%3 H%4]")
                                                              .arg(idx)
                                                              .arg(wp->segmentHeight(idx, beatlink::data::ThreeBandLayer::LOW))
                                                              .arg(wp->segmentHeight(idx, beatlink::data::ThreeBandLayer::MID))
                                                              .arg(wp->segmentHeight(idx, beatlink::data::ThreeBandLayer::HIGH));
                                            } else {
                                                sample += QStringLiteral(" [%1:%2]").arg(idx).arg(wp->segmentHeight(idx, false));
                                            }
                                        }
                                    } catch (...) {}
                                    log(QStringLiteral("waveform preview P%1: style=%2 segments=%3 maxHeight=%4%5")
                                            .arg(n)
                                            .arg(static_cast<int>(wp->getStyle()))
                                            .arg(wp->getSegmentCount())
                                            .arg(wp->getMaxHeight())
                                            .arg(sample));
                                }
                                nextPublish = now + std::chrono::milliseconds(400);
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(80));
                        }
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        err = QStringLiteral("ProDJ Link 异常: %1").arg(QString::fromUtf8(e.what()));
    } catch (...) {
        err = QStringLiteral("ProDJ Link 未知异常");
    }
    cleanup();
    running_ = false;
    if (!err.isEmpty() && !stop_.load()) {
        publish(false, err);
    } else if (stop_.load()) {
        // Intentional stop: bridge already cleared its state.
    }
}

} // namespace vj
