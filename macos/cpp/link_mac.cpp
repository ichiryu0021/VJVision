// link_mac.cpp — VJVision 3.0 macOS ProDJ Link read-only service.
//
// Qt-free port of src/link/prodjlink_service.cpp (Windows), running the
// vendored beat-link-cpp stack (third_party/beatlink-macos, EPL-2.0) on a
// worker thread.  See link_mac.h for the public C API and snapshot contract,
// and macos/docs/link-notes.md for build/verification notes.
//
// This file is original VJVision code (MIT) and is independent from the
// fingerprint / ChargeBar recognition pipeline.

#include "link_mac.h"

#include <beatlink/BeatLink.hpp>
#include <beatlink/Util.hpp>
#include <beatlink/data/WaveformFinder.hpp>
#include <beatlink/dbserver/ConnectionManager.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace {

// ─────────────────────────────────────────────────────────────────────────────
// Small JSON writer helpers (UTF-8 safe, no external JSON dependency)
// ─────────────────────────────────────────────────────────────────────────────

// Length of a valid UTF-8 sequence starting at s[i], or 0 if invalid.
size_t utf8SequenceLength(const std::string& s, size_t i) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    const size_t n = s.size();
    auto cont = [&](size_t k) {
        return k < n && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80;
    };
    if (c0 >= 0xC2 && c0 <= 0xDF) {
        return cont(i + 1) ? 2 : 0;
    }
    if (c0 == 0xE0) {
        if (i + 2 >= n) return 0;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        return (c1 >= 0xA0 && c1 <= 0xBF && cont(i + 2)) ? 3 : 0;
    }
    if ((c0 >= 0xE1 && c0 <= 0xEC) || (c0 >= 0xEE && c0 <= 0xEF)) {
        return (cont(i + 1) && cont(i + 2)) ? 3 : 0;
    }
    if (c0 == 0xED) {
        if (i + 2 >= n) return 0;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        return (c1 >= 0x80 && c1 <= 0x9F && cont(i + 2)) ? 3 : 0;
    }
    if (c0 == 0xF0) {
        if (i + 3 >= n) return 0;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        return (c1 >= 0x90 && c1 <= 0xBF && cont(i + 2) && cont(i + 3)) ? 4 : 0;
    }
    if (c0 >= 0xF1 && c0 <= 0xF3) {
        return (cont(i + 1) && cont(i + 2) && cont(i + 3)) ? 4 : 0;
    }
    if (c0 == 0xF4) {
        if (i + 3 >= n) return 0;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        return (c1 >= 0x80 && c1 <= 0x8F && cont(i + 2) && cont(i + 3)) ? 4 : 0;
    }
    return 0;
}

void appendJsonString(std::string& out, const std::string& value) {
    out.push_back('"');
    size_t i = 0;
    while (i < value.size()) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        switch (c) {
            case '"': out += "\\\""; ++i; continue;
            case '\\': out += "\\\\"; ++i; continue;
            case '\b': out += "\\b"; ++i; continue;
            case '\f': out += "\\f"; ++i; continue;
            case '\n': out += "\\n"; ++i; continue;
            case '\r': out += "\\r"; ++i; continue;
            case '\t': out += "\\t"; ++i; continue;
            default: break;
        }
        if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        const size_t len = utf8SequenceLength(value, i);
        if (len == 0) {
            out += "\xEF\xBF\xBD";  // U+FFFD replacement for invalid bytes
            ++i;
        } else {
            out.append(value, i, len);
            i += len;
        }
    }
    out.push_back('"');
}

void appendKeyString(std::string& out, const char* key, const std::string& value) {
    out.push_back(',');
    out.push_back('"');
    out += key;
    out += "\":";
    appendJsonString(out, value);
}

void appendKeyBool(std::string& out, const char* key, bool value) {
    out.push_back(',');
    out.push_back('"');
    out += key;
    out += "\":";
    out += value ? "true" : "false";
}

void appendKeyInt(std::string& out, const char* key, long long value) {
    out.push_back(',');
    out.push_back('"');
    out += key;
    out += "\":";
    out += std::to_string(value);
}

// Fixed-decimal number with trailing zeros trimmed (but always a valid JSON
// number: "0", "-0.2", "128.5").  Non-finite values collapse to 0.
void appendKeyNumber(std::string& out, const char* key, double value, int decimals) {
    out.push_back(',');
    out.push_back('"');
    out += key;
    out += "\":";
    if (!std::isfinite(value)) value = 0.0;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, value);
    std::string num(buf);
    if (num.find('.') != std::string::npos) {
        while (!num.empty() && num.back() == '0') num.pop_back();
        if (!num.empty() && num.back() == '.') num.pop_back();
    }
    if (num.empty() || num == "-0") num = "0";
    out += num;
}

// ─────────────────────────────────────────────────────────────────────────────
// Base64 (for artDataUrl) — cached per player, only re-encoded on change
// ─────────────────────────────────────────────────────────────────────────────

void appendBase64(std::string& out, const unsigned char* data, size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t oldSize = out.size();
    out.resize(oldSize + ((len + 2) / 3) * 4);
    char* dst = &out[oldSize];
    size_t i = 0;
    while (i + 2 < len) {
        const unsigned int v = (static_cast<unsigned int>(data[i]) << 16) |
                               (static_cast<unsigned int>(data[i + 1]) << 8) |
                               static_cast<unsigned int>(data[i + 2]);
        *dst++ = kAlphabet[(v >> 18) & 0x3F];
        *dst++ = kAlphabet[(v >> 12) & 0x3F];
        *dst++ = kAlphabet[(v >> 6) & 0x3F];
        *dst++ = kAlphabet[v & 0x3F];
        i += 3;
    }
    if (i < len) {
        unsigned int v = static_cast<unsigned int>(data[i]) << 16;
        *dst++ = kAlphabet[(v >> 18) & 0x3F];
        if (i + 1 < len) {
            v |= static_cast<unsigned int>(data[i + 1]) << 8;
            *dst++ = kAlphabet[(v >> 12) & 0x3F];
            *dst++ = kAlphabet[(v >> 6) & 0x3F];
        } else {
            *dst++ = kAlphabet[(v >> 12) & 0x3F];
            *dst++ = '=';
        }
        *dst++ = '=';
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Player snapshot content
// ─────────────────────────────────────────────────────────────────────────────

struct ArtCacheEntry {
    std::string key;
    std::string dataUrl;
};

std::string slotName(int slot) {
    switch (slot) {
        case 1: return "CD";
        case 2: return "SD 1";
        case 3: return "USB 1";
        case 4: return "COLLECTION";
        case 7: return "USB 2";
        default: return "\xE2\x80\x94";  // em dash "—"
    }
}

std::string labelOf(const std::optional<beatlink::data::SearchableItem>& item) {
    return item ? item->getLabel() : std::string();
}

// Raw artwork → data URL with original format (jpeg/png only; anything else is
// treated like the Windows QImage decode failure → empty).  Cached per player
// by (trackId, rawSize, format) so base64 is not recomputed every publish.
const std::string& cachedArtDataUrl(int player, int trackId,
                                    const std::shared_ptr<beatlink::data::AlbumArt>& art,
                                    ArtCacheEntry (&cache)[7]) {
    static const std::string kEmpty;
    if (player < 1 || player > 6 || !art || art->getRawSize() == 0 || trackId == 0) {
        if (player >= 1 && player <= 6) {
            cache[player].key.clear();
            cache[player].dataUrl.clear();
        }
        return kEmpty;
    }
    const std::string format = art->getImageFormat();
    if (format != "jpeg" && format != "png") {
        cache[player].key.clear();
        cache[player].dataUrl.clear();
        return kEmpty;
    }
    const std::string key = std::to_string(trackId) + ":" + std::to_string(art->getRawSize()) + ":" + format;
    ArtCacheEntry& entry = cache[player];
    if (entry.key == key && !entry.dataUrl.empty()) {
        return entry.dataUrl;
    }
    const auto raw = art->getRawBytes();
    std::string url;
    url.reserve(32 + ((raw.size() + 2) / 3) * 4);
    url += "data:image/";
    url += format;
    url += ";base64,";
    appendBase64(url, raw.data(), raw.size());
    entry.key = key;
    entry.dataUrl = std::move(url);
    return entry.dataUrl;
}

void appendOfflinePlayer(std::string& out, int number) {
    out += "{\"number\":";
    out += std::to_string(number);
    out += ",\"online\":false,\"playing\":false,\"paused\":false,\"cued\":false"
           ",\"state\":\"stopped\",\"onAir\":false,\"master\":false,\"synced\":false"
           ",\"bpm\":0,\"effectiveBpm\":0,\"pitch\":0,\"pitchText\":\"+0.0%\""
           ",\"beatWithinBar\":0,\"beatNumber\":0,\"trackId\":0,\"loaded\":false"
           ",\"sourceSlot\":0,\"source\":\"\xE2\x80\x94\""
           ",\"title\":\"\",\"artist\":\"\",\"album\":\"\",\"genre\":\"\",\"key\":\"\""
           ",\"durationMs\":0,\"timePlayedMs\":0,\"artDataUrl\":\"\"}";
}

std::string buildOfflinePlayersJson() {
    std::string out;
    out.reserve(6 * 420);
    out.push_back('[');
    for (int n = 1; n <= 6; ++n) {
        if (n > 1) out.push_back(',');
        appendOfflinePlayer(out, n);
    }
    out.push_back(']');
    return out;
}

// Mirrors ProDjLinkService::buildPlayers() from the Windows service, except
// that every field is always present (offline players get deterministic
// defaults) and cued/state are derived from the CDJ play state.
std::string buildPlayersJson(ArtCacheEntry (&artCache)[7]) {
    using beatlink::CdjStatus;
    using beatlink::VirtualCdj;

    auto& vcdj = VirtualCdj::getInstance();
    auto& metadataFinder = beatlink::data::MetadataFinder::getInstance();
    auto& timeFinder = beatlink::data::TimeFinder::getInstance();
    auto& artFinder = beatlink::data::ArtFinder::getInstance();

    std::string out;
    out.reserve(6 * 1400);
    out.push_back('[');
    for (int n = 1; n <= 6; ++n) {
        if (n > 1) out.push_back(',');
        std::shared_ptr<beatlink::DeviceUpdate> update;
        try {
            update = vcdj.getLatestStatusFor(n);
        } catch (...) {
            update.reset();
        }
        auto status = std::dynamic_pointer_cast<CdjStatus>(update);
        if (!update || !status) {
            appendOfflinePlayer(out, n);
            continue;
        }

        out += "{\"number\":";
        out += std::to_string(n);
        out += ",\"online\":true";

        const bool playing = status->isPlaying();
        const bool loaded = status->isTrackLoaded();
        bool cued = false;
        try {
            cued = loaded && !playing && status->isAtCue();
        } catch (...) {
            cued = false;
        }
        const bool paused = loaded && !playing && !cued;
        const char* state = playing ? "playing" : (cued ? "cued" : (loaded ? "paused" : "stopped"));
        appendKeyBool(out, "playing", playing);
        appendKeyBool(out, "paused", paused);
        appendKeyBool(out, "cued", cued);
        appendKeyString(out, "state", state);
        appendKeyBool(out, "onAir", status->isOnAir());
        appendKeyBool(out, "master", status->isTempoMaster());
        appendKeyBool(out, "synced", status->isSynced());

        double bpm = status->getBpm() / 100.0;
        double effectiveBpm = status->getEffectiveTempo();
        const double pitch = beatlink::Util::pitchToPercentage(status->getPitch());
        std::string title, artist, album, genre, key;
        long long durationMs = 0;

        int artTrackId = status->getRekordboxId();
        std::shared_ptr<beatlink::data::TrackMetadata> md;
        try {
            md = metadataFinder.getLatestMetadataFor(n);
        } catch (...) {
            md.reset();
        }
        if (md) {
            title = md->getTitle();
            artist = labelOf(md->getArtist());
            album = labelOf(md->getAlbum());
            genre = labelOf(md->getGenre());
            key = labelOf(md->getKey());
            durationMs = static_cast<long long>(std::max(0, md->getDuration())) * 1000LL;
            // CDJ-3000X flicks trackId to 0 for a few seconds after a new
            // VirtualCdj joins. Metadata survives that grace period; keep using
            // its track id for the artwork cache too so the cover does not
            // disappear until the status field recovers (Windows 5197ca2).
            if (artTrackId == 0) artTrackId = md->getTrackReference().getRekordboxId();
            if (status->getBpm() == 0 && md->getTempo() > 0) {
                bpm = md->getTempo() / 100.0;
            }
        }

        const int trackId = status->getRekordboxId();
        const int slot = static_cast<int>(status->getTrackSourceSlot());

        long long playedMs = 0;
        try {
            const int64_t ms = timeFinder.getTimeFor(n);
            if (ms > 0) playedMs = static_cast<long long>(ms);
        } catch (...) {
            playedMs = 0;
        }
        if (durationMs > 0 && playedMs > durationMs) playedMs = durationMs;

        const std::string& art = cachedArtDataUrl(n, artTrackId, artFinder.getLatestArtFor(n), artCache);

        appendKeyNumber(out, "bpm", bpm, 2);
        appendKeyNumber(out, "effectiveBpm", effectiveBpm, 3);
        appendKeyNumber(out, "pitch", pitch, 2);
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%+.1f%%", pitch);
            appendKeyString(out, "pitchText", buf);
        }
        appendKeyInt(out, "beatWithinBar", status->getBeatWithinBar());
        appendKeyInt(out, "beatNumber", status->getBeatNumber());
        appendKeyInt(out, "trackId", trackId);
        appendKeyBool(out, "loaded", loaded);
        appendKeyInt(out, "sourceSlot", slot);
        appendKeyString(out, "source", slotName(slot));
        appendKeyString(out, "title", title);
        appendKeyString(out, "artist", artist);
        appendKeyString(out, "album", album);
        appendKeyString(out, "genre", genre);
        appendKeyString(out, "key", key);
        appendKeyInt(out, "durationMs", durationMs);
        appendKeyInt(out, "timePlayedMs", playedMs);
        appendKeyString(out, "artDataUrl", art);
        out.push_back('}');
    }
    out.push_back(']');
    return out;
}

std::string composeSnapshotJson(std::uint64_t seq, bool enabled, bool listening,
                                const std::string& error, const std::string& node,
                                const std::string& playersJson) {
    std::string out;
    out.reserve(128 + playersJson.size());
    out += "{\"seq\":";
    out += std::to_string(seq);
    out += ",\"link\":{\"enabled\":";
    out += enabled ? "true" : "false";
    out += ",\"listening\":";
    out += listening ? "true" : "false";
    out += ",\"error\":";
    appendJsonString(out, error);
    out += ",\"node\":";
    appendJsonString(out, node);
    out += ",\"interface\":\"\",\"interfaces\":[]},\"players\":";
    out += playersJson;
    out.push_back('}');
    return out;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Service implementation
// ─────────────────────────────────────────────────────────────────────────────

struct VJLinkService {
    std::mutex mutex;               // guards snapshot + seq
    std::string snapshot;           // latest JSON document
    std::uint64_t seq = 0;

    std::string deviceName = "VJVision";  // written by start() before the thread starts
    int preferredNumber = 0;              // written by start() before the thread starts

    std::thread workerThread;       // touched only by start/stop/destroy
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> running{false};
    std::atomic<bool> availableFlag{false};  // worker running && snapshot listening=true
    std::atomic<bool> warmHeld{false};       // holds one ref on warm DF/CM listeners
};

namespace {

// beat-link-cpp's finders / VirtualCdj are process-wide singletons, so only one
// VJLinkService worker may be active in a process at a time.
std::atomic<VJLinkService*> g_activeService{nullptr};

// Reference count on the warm passive listeners (DeviceFinder + dbserver
// ConnectionManager).  vj_link_warmup() / a worker start acquires one ref per
// handle; vj_link_destroy() releases it and the last owner stops both listeners
// (ConnectionManager first, then DeviceFinder) so all their threads are joined
// before destroy returns.  vj_link_stop() intentionally does NOT release them:
// LINK off/on toggles stay warm and do not re-discover the LAN.
std::atomic<int> g_warmRefs{0};

bool vjLinkDebug() {
    static const bool on = (std::getenv("VJVISION_LINK_DEBUG") != nullptr);
    return on;
}

void vjLinkDebugLog(const char* fmt, ...) {
    if (!vjLinkDebug()) return;
    std::va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[vjlink-mac] ");
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

void holdWarmRef(VJLinkService* svc) {
    if (!svc->warmHeld.exchange(true)) {
        g_warmRefs.fetch_add(1);
    }
}

// Passive warm-up: DeviceFinder + dbserver ConnectionManager only.  No worker
// thread, no VirtualCdj, no HELLO/claim/status packets — the CDJ does not see a
// new player and shows no confirmation prompt.  Idempotent.
bool ensureWarmListeners(VJLinkService* svc) {
    try {
        auto& df = beatlink::DeviceFinder::getInstance();
        if (!df.start()) return false;
        auto& cm = beatlink::dbserver::ConnectionManager::getInstance();
        if (!cm.isRunning()) cm.start();
        holdWarmRef(svc);
        return true;
    } catch (...) {
        return false;
    }
}

void releaseWarmListeners(VJLinkService* svc) {
    if (!svc->warmHeld.exchange(false)) return;
    if (g_warmRefs.fetch_sub(1) == 1) {
        try { beatlink::dbserver::ConnectionManager::getInstance().stop(); } catch (...) {}
        try { beatlink::DeviceFinder::getInstance().stop(); } catch (...) {}
        vjLinkDebugLog("warm listeners stopped (ConnectionManager then DeviceFinder)");
    }
}

void storeSnapshot(VJLinkService* svc, bool enabled, bool listening,
                   const std::string& error, const std::string& node,
                   const std::string& playersJson) {
    std::lock_guard<std::mutex> lock(svc->mutex);
    svc->seq += 1;
    svc->snapshot = composeSnapshotJson(svc->seq, enabled, listening, error, node, playersJson);
    svc->availableFlag.store(enabled && listening, std::memory_order_release);
}

void publishStopped(VJLinkService* svc) {
    storeSnapshot(svc, false, false, std::string(), std::string(), buildOfflinePlayersJson());
}

void linkWorker(VJLinkService* svc) {
    bool bfStarted = false, vcStarted = false;
    bool mfStarted = false, tfStarted = false, afStarted = false, wfStarted = false;
    auto& df = beatlink::DeviceFinder::getInstance();
    auto& bf = beatlink::BeatFinder::getInstance();
    auto& vc = beatlink::VirtualCdj::getInstance();
    auto& mf = beatlink::data::MetadataFinder::getInstance();
    auto& tf = beatlink::data::TimeFinder::getInstance();
    auto& af = beatlink::data::ArtFinder::getInstance();
    auto& wf = beatlink::data::WaveformFinder::getInstance();
    auto cleanup = [&] {
        // Same order as Windows master 5197ca2: WaveformFinder first, then
        // art / time / metadata finders, VirtualCdj, BeatFinder.  DeviceFinder
        // and the dbserver ConnectionManager deliberately stay warm between
        // LINK off/on toggles (released by vj_link_destroy()).
        try { if (wfStarted) wf.stop(); } catch (...) {}
        try { if (afStarted) af.stop(); } catch (...) {}
        try { if (tfStarted) tf.stop(); } catch (...) {}
        try { if (mfStarted) mf.stop(); } catch (...) {}
        try { if (vcStarted) vc.setSendingStatus(false); } catch (...) {}
        try { if (vcStarted) vc.stop(); } catch (...) {}
        try { if (bfStarted) bf.stop(); } catch (...) {}
    };
    auto stopNow = [svc] {
        return svc->stopRequested.load(std::memory_order_acquire);
    };

    // Test hook only: deterministic exercise of the empty-LAN fast-fail path.
    // Never set by the app / AppModel.
    bool faultNoDevices = false;
    if (const char* fault = std::getenv("VJ_LINK_FAULT_INJECT")) {
        faultNoDevices = (std::strcmp(fault, "no-devices") == 0);
    }

    ArtCacheEntry artCache[7];
    std::string err;
    try {
        if (!df.start()) {
            err = "DeviceFinder 启动失败（网络套接字不可用）";
        } else {
            holdWarmRef(svc);
            bool haveDevice = false;
            // VirtualCdj::start() waits up to ~100 s for the first device.
            // Probe briefly first so an empty LAN fails fast (~3 s), exactly
            // like the Windows service.  With warm DeviceFinder the device map
            // is already populated, so this loop exits immediately.
            for (int i = 0; i < 15 && !stopNow(); ++i) {
                if (!faultNoDevices) {
                    try {
                        if (!df.getCurrentDevices().empty()) {
                            haveDevice = true;
                            break;
                        }
                    } catch (...) {
                    }
                }
                // Two 100 ms slices keep stop responsive during the probe.
                for (int k = 0; k < 2 && !stopNow(); ++k) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            if (stopNow()) {
                err.clear();
            } else if (!haveDevice) {
                err = "未发现 ProDJ Link 设备（请确认 CDJ / XDJ 与电脑在同一局域网）";
            } else {
                // Port lookup only needs DeviceFinder announcements; run the
                // dbserver ConnectionManager while VirtualCdj is still doing
                // the claim staircase (Windows 5197ca2).
                try {
                    auto& cm = beatlink::dbserver::ConnectionManager::getInstance();
                    if (!cm.isRunning()) cm.start();
                } catch (...) {
                }
                if (!bf.start()) {
                    err = "BeatFinder 启动失败";
                } else {
                    bfStarted = true;

                    // VJVision macOS device-number policy (differs from Windows):
                    // auto mode (preferredNumber == 0) prefers the FREE number 4;
                    // if 4 is already taken it falls back to 6, which only
                    // listens and does not emit virtual player status.  It never
                    // auto-claims 1–3: Windows VJVision defaults to 1, and two
                    // VJVision instances racing for 1 caused repeated
                    // number-claim rejects and CDJ menu contention on the shared
                    // LAN.  An explicit preferredNumber 1–12 still forces that
                    // number (1–4 enable virtual status sending; 5–12 listen
                    // without it).
                    const bool autoMode = !(svc->preferredNumber >= 1 && svc->preferredNumber <= 12);
                    auto pickFreeNumber = [&](int avoid) -> int {
                        bool used[13] = {};
                        try {
                            for (const auto& d : df.getCurrentDevices()) {
                                const int num = d.getDeviceNumber();
                                if (num >= 1 && num <= 12) used[num] = true;
                            }
                        } catch (...) {
                        }
                        if (avoid >= 1 && avoid <= 12) used[avoid] = true;
                        for (int n = 1; n <= 4; ++n) {
                            if (!used[n]) return n;
                        }
                        return 6;
                    };

                    int chosenNumber = 6;
                    if (autoMode) {
                        bool used4 = false;
                        try {
                            for (const auto& d : df.getCurrentDevices()) {
                                if (d.getDeviceNumber() == 4) {
                                    used4 = true;
                                    break;
                                }
                            }
                        } catch (...) {
                        }
                        chosenNumber = used4 ? 6 : 4;
                    } else {
                        chosenNumber = svc->preferredNumber;
                    }

                    vc.setDeviceName(svc->deviceName);
                    bool vcOk = vc.start(static_cast<uint8_t>(chosenNumber));
                    int actualNumber = vcOk ? static_cast<int>(vc.getDeviceNumber()) : 0;
                    if (vcOk && actualNumber != chosenNumber && actualNumber > 4) {
                        // Another soft player (e.g. the Windows VJVision) claimed
                        // our number during discovery; CDJs rejected the claim and
                        // beat-link fell back to 6+ where the status beacon is
                        // unavailable.  Windows 5197ca2 retries another free 1–4
                        // slot.  macOS auto mode never auto-claims 1–3, so only an
                        // explicit preferredNumber gets that retry; auto mode keeps
                        // the 6+ fallback (listen-only).
                        if (!autoMode) {
                            const int retryNumber = pickFreeNumber(chosenNumber);
                            if (retryNumber >= 1 && retryNumber <= 4 && retryNumber != chosenNumber) {
                                vjLinkDebugLog("VirtualCdj(%d) claim rejected; retrying with player %d",
                                               chosenNumber, retryNumber);
                                try { vc.stop(); } catch (...) {}
                                vcStarted = false;
                                chosenNumber = retryNumber;
                                vcOk = vc.start(static_cast<uint8_t>(chosenNumber));
                                actualNumber = vcOk ? static_cast<int>(vc.getDeviceNumber()) : 0;
                            }
                        } else {
                            vjLinkDebugLog("VirtualCdj(%d) claim rejected in auto mode; keeping fallback device %d (listen-only)",
                                           chosenNumber, actualNumber);
                        }
                    }
                    if (!vcOk) {
                        err = "VirtualCdj 启动失败（端口被占用或设备号冲突？）";
                    } else {
                        vcStarted = true;
                        chosenNumber = actualNumber;
                        // Sending status is only valid for device numbers 1–4.
                        // If a collision could not be resolved, keep listening
                        // on 6+ without emitting virtual player status.
                        if (chosenNumber >= 1 && chosenNumber <= 4) {
                            try {
                                vc.setSendingStatus(true);
                            } catch (...) {
                                // Non-fatal: keep listening even if status sending
                                // could not be enabled (Windows logs and continues).
                            }
                        }
                        if (vjLinkDebug()) {
                            std::string local, bcast;
                            try {
                                local = vc.getLocalAddress().to_string();
                                bcast = vc.getBroadcastAddress().to_string();
                            } catch (...) {
                            }
                            vjLinkDebugLog("VirtualCdj(%d) started local=%s broadcast=%s",
                                           chosenNumber, local.c_str(), bcast.c_str());
                        }
                        mf.start();
                        mfStarted = true;
                        tf.start();
                        tfStarted = true;
                        af.start();
                        afStarted = true;
                        // WaveformFinder parity (Windows 5197ca2): warm the 3-band
                        // waveform previews used by the reference-waveform path.
                        try {
                            wf.setPreferredStyle(beatlink::data::WaveformStyle::THREE_BAND);
                            wf.setFindDetails(false);
                            wf.start();
                            wfStarted = true;
                        } catch (...) {
                        }

                        std::string node;
                        try {
                            node = vc.getLocalAddress().to_string();
                        } catch (...) {
                            node.clear();
                        }

                        // Immediate publish on entering listening state, then a
                        // 4 Hz refresh cadence (250 ms) while the worker runs.
                        storeSnapshot(svc, true, true, std::string(), node, buildPlayersJson(artCache));
                        auto nextPublish = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
                        while (!stopNow()) {
                            const auto now = std::chrono::steady_clock::now();
                            if (now >= nextPublish) {
                                storeSnapshot(svc, true, true, std::string(), node, buildPlayersJson(artCache));
                                nextPublish = now + std::chrono::milliseconds(250);
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        }
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        err = std::string("ProDJ Link 异常: ") + e.what();
    } catch (...) {
        err = "ProDJ Link 未知异常";
    }

    cleanup();
    svc->availableFlag.store(false, std::memory_order_release);
    svc->running.store(false);

    if (!err.empty() && !stopNow()) {
        // Terminal fast-fail / runtime error: enabled=false, error non-empty,
        // all players offline; the worker exits (vj_link_running() == false).
        storeSnapshot(svc, false, false, err, std::string(), buildOfflinePlayersJson());
    }

    VJLinkService* expected = svc;
    g_activeService.compare_exchange_strong(expected, nullptr);
}

}  // namespace

extern "C" {

VJLinkService* vj_link_create(void) {
    try {
        auto* svc = new VJLinkService();
        svc->snapshot = composeSnapshotJson(0, false, false, std::string(), std::string(),
                                            buildOfflinePlayersJson());
        return svc;
    } catch (...) {
        return nullptr;
    }
}

void vj_link_destroy(VJLinkService* svc) {
    if (!svc) return;
    // Stop/join the worker, then release this handle's warm listeners.  The
    // last owner synchronously stops ConnectionManager then DeviceFinder, so
    // all threads are joined before destroy returns (no exit abort).
    vj_link_stop(svc);
    releaseWarmListeners(svc);
    delete svc;
}

void vj_link_warmup(VJLinkService* svc) {
    if (!svc) return;
    if (svc->warmHeld.load()) return;  // already warm (or a worker owns it)
    (void)ensureWarmListeners(svc);
}

bool vj_link_warm(VJLinkService* svc) {
    return svc && svc->warmHeld.load();
}

bool vj_link_available(VJLinkService* svc) {
    return svc && svc->running.load() && svc->availableFlag.load();
}

bool vj_link_start(VJLinkService* svc, const char* deviceName, int preferredNumber) {
    if (!svc) return false;

    // Warm idempotence: a healthy worker (probing, claiming or listening) is
    // already on the network.  Do NOT restart VirtualCdj — toggling LINK back
    // on in the AppModel must adopt the warm snapshot instantly (Windows
    // master 5197ca2 ConsoleBridge::toggleLink does the same).  deviceName /
    // preferredNumber are ignored while a worker is running; stop() first to
    // change them.
    if (svc->running.load()) {
        return true;
    }

    // Join a dead worker (e.g. the previous fast-fail error) while keeping the
    // warm DeviceFinder/ConnectionManager listeners alive for a fast retry.
    if (svc->workerThread.joinable()) {
        vj_link_stop(svc);
    }

    // Only one worker per process (beat-link-cpp finders are singletons).
    VJLinkService* expected = nullptr;
    if (!g_activeService.compare_exchange_strong(expected, svc)) {
        return false;
    }

    std::string name = (deviceName && *deviceName) ? std::string(deviceName) : std::string("VJVision");
    if (name.size() > 20) name.resize(20);  // kDeviceNameLength in VirtualCdj.cpp
    svc->deviceName = std::move(name);
    svc->preferredNumber = preferredNumber;
    svc->stopRequested.store(false, std::memory_order_release);

    // Synchronous initial state: enabled=true, listening=false, players offline.
    // (4 Hz snapshots follow from the worker; this satisfies "start 后立刻回状态".)
    storeSnapshot(svc, true, false, std::string(), std::string(), buildOfflinePlayersJson());
    svc->running.store(true);

    try {
        svc->workerThread = std::thread(&linkWorker, svc);
    } catch (...) {
        svc->running.store(false);
        svc->stopRequested.store(true);
        g_activeService.compare_exchange_strong(svc, nullptr);
        storeSnapshot(svc, false, false, std::string("无法创建 ProDJ Link 工作线程"), std::string(),
                      buildOfflinePlayersJson());
        return false;
    }
    return true;
}

void vj_link_stop(VJLinkService* svc) {
    if (!svc) return;
    svc->stopRequested.store(true, std::memory_order_release);
    if (svc->workerThread.joinable()) {
        svc->workerThread.join();
    }
    svc->running.store(false);
    svc->availableFlag.store(false, std::memory_order_release);
    // Explicit stop leaves a clean stopped snapshot (error cleared) but keeps
    // the passive DeviceFinder/ConnectionManager listeners warm for an instant
    // next start.  This also covers destroy() on an already-failed service.
    publishStopped(svc);
}

bool vj_link_running(VJLinkService* svc) {
    return svc && svc->running.load();
}

char* vj_link_snapshot(VJLinkService* svc) {
    if (!svc) return nullptr;
    std::string copy;
    try {
        std::lock_guard<std::mutex> lock(svc->mutex);
        copy = svc->snapshot;
    } catch (...) {
        return nullptr;
    }
    auto* out = static_cast<char*>(std::malloc(copy.size() + 1));
    if (!out) return nullptr;
    std::memcpy(out, copy.data(), copy.size());
    out[copy.size()] = '\0';
    return out;
}

void vj_link_free_string(char* s) {
    std::free(s);
}

}  // extern "C"
