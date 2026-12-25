// VJVision 3.0 — macOS audio engine core (Qt-free C++17).
//
// Implements the pure-C API declared in engine_mac.h on top of the shared
// Windows/Linux/macOS C++ core:
//   * fingerprinting / alignment : src/fp/{stft,peaks,hashing,fp_db,align}
//   * spectrum + beat            : src/audio/{spectrum,beat_tracker}
//   * indexing                   : src/engine/indexer
//   * decision state machine     : src/engine/charge_engine ("Music Battery")
//   * audio decoding + tags      : src/util/{audio_file,tags,wav,path_util}
//   * FFT                        : third_party/pffft (vendored radix-2)
//   * SQLite                     : macOS system libsqlite3 (the vendored
//                                  sqlite3.c is absent from this checkout)
//
// The recognition worker is a faithful port of the Qt VizController::workerFunc
// pipeline (src/viz/viz_controller.cpp) without any Qt dependency:
//   4-phase STFT grid query (quarter-hop offsets), 12 s stable / 6 s transition
//   window, best-tail alignment, fader-low local-AGC 3 s tail pass, ChargeBar
//   ("Music Battery") confirmation / mix-hold, 10 s silence auto-standby,
//   tag + cover extraction cached next to the DB, 30 fps post-AGC 48-band
//   spectrum, pre-AGC BeatTracker pulse/onset, peak level.
//
// macOS capture lives in engine_capture.mm; PCM injection writes the same
// 30 s RingBuffer so the entire pipeline can be exercised without a device,
// without microphone permission and without Swift.

#include "engine_mac.h"
#include "engine_capture.h"

#include "../src/audio/beat_tracker.h"
#include "../src/audio/resampler.h"
#include "../src/audio/ring_buffer.h"
#include "../src/audio/spectrum.h"
#include "../src/engine/i_match_engine.h"
#include "../src/engine/indexer.h"
#include "../src/fp/align.h"
#include "../src/fp/fingerprint.h"
#include "../src/fp/fp_db.h"
#include "../src/fp/hashing.h"
#include "../src/fp/peaks.h"
#include "../src/fp/pipeline.h"
#include "../src/fp/stft.h"
#include "../src/util/audio_file.h"
#include "../src/util/path_util.h"
#include "../src/util/tags.h"
#include "../src/viz/viz_events.h" // VIZ_SPECTRUM_BINS (=64, shared constant)

// ---- optional beatlink integration: ProDJ Link reference-waveform match ----
// Windows master 5197ca2's VizController reads the in-process beatlink
// singletons (VirtualCdj / MetadataFinder / TimeFinder / WaveformFinder) to
// apply a per-band display gain from the CDJ's 3-band waveform preview.
// The macOS app links libbeatlink_macos.a (the ProDJ Link worker populates
// the same process-wide singletons), so the engine can read them directly.
// The standalone smoke build (run_smoke.sh) has no beatlink headers on its
// include path: the real provider is compiled out and the test override
// vj_engine_test_set_reference() feeds the same low/mid/high reference values.
// Force off with -DVJ_ENGINE_WITH_BEATLINK=0, on with =1.
#ifndef VJ_ENGINE_WITH_BEATLINK
#  if defined(__has_include)
#    if __has_include(<beatlink/CdjStatus.hpp>) && \
        __has_include(<beatlink/VirtualCdj.hpp>) && \
        __has_include(<beatlink/data/MetadataFinder.hpp>) && \
        __has_include(<beatlink/data/TimeFinder.hpp>) && \
        __has_include(<beatlink/data/WaveformFinder.hpp>)
#      define VJ_ENGINE_WITH_BEATLINK 1
#    else
#      define VJ_ENGINE_WITH_BEATLINK 0
#    endif
#  else
#    define VJ_ENGINE_WITH_BEATLINK 0
#  endif
#endif
#if VJ_ENGINE_WITH_BEATLINK
#  include <beatlink/CdjStatus.hpp>
#  include <beatlink/VirtualCdj.hpp>
#  include <beatlink/data/MetadataFinder.hpp>
#  include <beatlink/data/TimeFinder.hpp>
#  include <beatlink/data/WaveformFinder.hpp>
#endif

#include <algorithm>
#include <cstdint>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

using namespace vj;

namespace {

// The visual page consumes 48 bins; the shared SpectrumAnalyzer produces
// VIZ_SPECTRUM_BINS (64).  We linearly resample 64 -> 48 at the snapshot edge
// so the shared analyzer (and the Windows build) stay untouched.
constexpr int kOutBins = 48;

// ---- ported from src/viz/viz_controller.cpp (keep in sync) ----------------
// Minimum evidence for a short tail slice to be allowed to BEAT the full
// window result.
constexpr int kMinSliceHashes = 80;
constexpr int kMinAlignedVotes = 10;
// STFT grid phase sweep: 4 query grids offset by 1/4 hop.
constexpr int kQueryPhases = 4;
// Silence auto-timeout / peak threshold (same as Windows worker).
constexpr float kSilencePeakThreshold = 1e-4f;

// Best-tail alignment: SQL lookup once on the full query, then align the
// full window and shorter tails (1.0 / 0.5 / 0.35 of the query), keeping the
// strongest input confidence.  Short slices must clear the hash-count and
// aligned-vote gates to override the full-window baseline.
FpResult alignBestTail(const std::vector<Fingerprint>& fps,
                       const std::vector<HashHit>& hits) {
    FpResult best;
    if (fps.empty()) return best;
    int maxOff = 0;
    for (const auto& f : fps) maxOff = (std::max)(maxOff, f.offset);
    const double framesPerSec =
        (double)fp_params::SAMPLE_RATE / fp_params::HOP_SIZE;

    const double tailFracs[] = {1.0, 0.5, 0.35};
    for (double frac : tailFracs) {
        const int cutoff = (int)(maxOff * (1.0 - frac));
        const double sliceSec = (maxOff - cutoff + 1) / framesPerSec;
        if (sliceSec < 2.0) continue;

        std::vector<Fingerprint> slice;
        slice.reserve(fps.size() / 4 + 1);
        for (const auto& f : fps)
            if (f.offset >= cutoff) slice.push_back(f);

        std::vector<HashHit> sliceHits;
        sliceHits.reserve(hits.size() / 4 + 1);
        for (const auto& h : hits)
            if (h.queryOffset >= cutoff) sliceHits.push_back(h);

        FpResult r = alignMatches(slice, sliceHits, (int)slice.size());
        if (!r.matched) continue;
        if (frac < 1.0 && ((int)slice.size() < kMinSliceHashes ||
                           r.alignedVotes < kMinAlignedVotes))
            continue;
        r.sliceSec = sliceSec;
        if (r.inputConfidence > best.inputConfidence) best = r;
    }
    return best;
}

// ---- tiny JSON writer ------------------------------------------------------

std::string sanitizeUtf8(const std::string& s) {
    static const char kReplacement[] = "\xEF\xBF\xBD"; // U+FFFD
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            out.push_back((char)c);
            ++i;
            continue;
        }
        size_t len = 0;
        unsigned int cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else { out += kReplacement; ++i; continue; }
        if (i + len > n) { out += kReplacement; break; }
        bool ok = true;
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (ok) {
            if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
                (cp >= 0xD800 && cp <= 0xDFFF))
                ok = false;
        }
        if (!ok) {
            out += kReplacement;
            ++i;
            continue;
        }
        out.append(s, i, len);
        i += len;
    }
    return out;
}

// JSON string literal (UTF-8 sanitised + control characters escaped).
std::string jstr(const std::string& raw) {
    const std::string s = sanitizeUtf8(raw);
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", (unsigned)c);
                    out += b;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string jbool(bool v) { return v ? "true" : "false"; }

std::string jnum(double v, int prec = 4) {
    if (!std::isfinite(v)) v = 0.0;
    if (v == 0.0) v = 0.0; // normalise -0.0
    char b[64];
    std::snprintf(b, sizeof(b), "%.*f", prec, v);
    return std::string(b);
}

std::string jint(long long v) { return std::to_string(v); }

char* dupString(const std::string& s) {
    char* p = (char*)std::malloc(s.size() + 1);
    if (!p) return nullptr;
    std::memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

// Short display name: clip to at most 22 Unicode code points, ellipsis "…".
std::string clipName(const std::string& name) {
    const std::string clean = sanitizeUtf8(name);
    size_t i = 0, count = 0, cut = 0;
    while (i < clean.size()) {
        const unsigned char c = (unsigned char)clean[i];
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (count == 21) { cut = i; break; }
        i += len;
        ++count;
    }
    if (i >= clean.size()) return clean;
    return clean.substr(0, cut ? cut : i) + "\xE2\x80\xA6";
}

void downsampleBins(const float* in, int inN, float* out, int outN) {
    for (int j = 0; j < outN; ++j) {
        const double x = (outN > 1)
            ? (double)j * (double)(inN - 1) / (double)(outN - 1)
            : 0.0;
        const int i0 = (int)x;
        const int i1 = (std::min)(i0 + 1, inN - 1);
        const double f = x - (double)i0;
        const float v = (float)((double)in[i0] * (1.0 - f) + (double)in[i1] * f);
        out[j] = std::clamp(v, 0.f, 1.f);
    }
}

const char* eventName(vj::MatchEvent e) {
    switch (e) {
        case vj::MatchEvent::None:      return "None";
        case vj::MatchEvent::NoMatch:   return "NoMatch";
        case vj::MatchEvent::Noise:     return "Noise";
        case vj::MatchEvent::Tentative: return "Tentative";
        case vj::MatchEvent::MixHold:   return "MixHold";
        case vj::MatchEvent::Confirmed: return "Confirmed";
    }
    return "None";
}

// ASCII whitespace trim (the QString::trimmed() equivalent for the fields the
// console hands over; UTF-8 multibyte content is preserved untouched).
std::string trimAscii(const std::string& in) {
    size_t a = 0, b = in.size();
    auto isws = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    while (a < b && isws((unsigned char)in[a])) ++a;
    while (b > a && isws((unsigned char)in[b - 1])) --b;
    return in.substr(a, b - a);
}

// ---- DB helpers (short-lived connections; safe while the indexer writes) ---

int countSongsAt(const std::string& dbPath) {
    if (dbPath.empty()) return -1;
    std::error_code ec;
    if (!fs::exists(vj::pathutil::fromUtf8(dbPath), ec)) return -1;
    vj::FpDb db;
    if (!db.open(dbPath)) return -1;
    const int n = (int)db.listSongs().size();
    db.close();
    return n;
}

} // namespace

// ===========================================================================
// Per-session snapshot state (guarded by VjEngine::snapMtx)
// ===========================================================================

namespace {

struct CandidateSnap {
    int songId = -1;
    std::string songName;
    int votes = 0;
    int bars = 0;
};

struct BatterySnap {
    int curId = -1;
    int curBar = 0;
    int candId = -1;
    int candBar = 0;
    int ev = 0;        // MatchEvent enum: None=0, NoMatch=1, Noise=2, Tentative=3, MixHold=4, Confirmed=5
    double conf = 0.0;
};

struct SessionSnap {
    bool running = false;
    std::string status = "standby"; // standby | listening | matching | mixing
    bool captureActive = false;
    bool injectOnly = false;
    std::string error;
    float peak = 0.f;          // DISPLAY peak (Windows 5197ca2 formula)
    float samplePeak = 0.f;    // raw 0..1 peak of the latest 2048-sample window
    float beat = 0.f;
    bool onset = false;
    float bins[kOutBins] = {};                 // 48 display bands (downsampled 64)
    float displayBins[VIZ_SPECTRUM_BINS] = {}; // 64 display bands (read_level)
    bool hasTrack = false;
    std::string title;
    std::string artist;
    std::string album;
    std::string coverPath;
    int trackId = -1;
    std::string songName;
    std::string key;          // ProDJ link opaque identity key ("" otherwise)
    std::string trackSource;  // "" | "fingerprint" | "link"
    double conf = 0.0;
    std::string event = "None";
    int votes = 0;
    double offsetSec = 0.0;
    bool localAgc = false;
    bool refActive = false;        // reference-waveform display gain active
    float refLow = 1.f;            // per-band display gain (low / mid / high)
    float refMid = 1.f;
    float refHigh = 1.f;
    std::string refSig;            // "P1#<rekordboxId> ..." signature
    CandidateSnap candidate;
    BatterySnap battery;
    bool dbLoaded = false;
    int songCount = 0;
    std::string deviceId;
    std::string deviceName;
    int sampleRate = 44100;
    uint64_t ticks = 0;
    uint64_t matchTicks = 0;
    double sessionSec = 0.0;
    uint64_t captureBlocks = 0;
    uint64_t injectedSamples = 0;
};

} // namespace

// ===========================================================================
// VjEngine
// ===========================================================================

struct VjEngine {
    // ---- config ----
    std::string dbPath;
    std::string dataDir; // reserved / informational
    int indexWorkers = 0;

    // ---- logging ----
    std::mutex logMtx;
    std::deque<std::string> logQueue;

    // ---- index state ----
    mutable std::mutex indexMtx;
    std::thread indexThread;
    std::atomic<bool> indexBusy{false};
    std::atomic<bool> indexCancel{false};
    bool indexCancelRequested = false; // guarded by indexMtx
    int indexDone = 0;                 // guarded by indexMtx
    int indexTotal = 0;                // guarded by indexMtx
    std::string indexInfo;             // guarded by indexMtx
    std::string indexError;            // guarded by indexMtx
    bool hasIndexResult = false;       // guarded by indexMtx
    int resOk = 0, resSkipped = 0, resFailed = 0;
    bool resCancelled = false;
    std::string lastDbPath;            // guarded by indexMtx
    int cachedSongCount = -1;          // guarded by indexMtx

    // ---- session state ----
    std::mutex snapMtx;
    SessionSnap snap;
    std::thread sessionThread;
    std::atomic<bool> sessionRunning{false};
    std::atomic<bool> sessionStop{false};

    std::mutex injectMtx;
    std::shared_ptr<vj::RingBuffer> injectRing;
    vj::MonoResampler injectResampler;
    int injectResamplerRate = 0;

    std::atomic<uint64_t> audioWriteCount{0};
    std::atomic<uint64_t> injectedSamples{0};
    std::atomic<uint64_t> captureBlocks{0};
    std::atomic<uint64_t> resetAudioFlag{0};

    // ---- ProDJ Link metadata fallback (Windows VizController parity) ----
    struct LinkFallback {
        bool valid = false;
        std::string title, artist, album, coverPath, key;
    };
    mutable std::mutex linkMtx;
    LinkFallback linkFallback;              // guarded by linkMtx
    std::atomic<bool> linkAudioHold{false}; // clear_link_fallback(allow_audio_hold)
    std::atomic<bool> linkPaused{false};    // set_link_paused()

    // ---- reference-waveform test override (vj_engine_test_set_reference) ----
    std::mutex refMtx;
    bool testRefActive = false;
    float testRefLow = 0.f;
    float testRefMid = 0.f;
    float testRefHigh = 0.f;
    std::string testRefSig;

    void logLine(const std::string& s);
    void runIndex(std::string dir, std::string dbPath);
    void runSession(std::string dbPath, std::string deviceId, int flags);
};

namespace {

std::string resolveDbPath(VjEngine* e, const char* db_path) {
    if (db_path && *db_path) return std::string(db_path);
    std::lock_guard<std::mutex> lk(e->indexMtx);
    if (!e->lastDbPath.empty()) return e->lastDbPath;
    return e->dbPath;
}

} // namespace

void VjEngine::logLine(const std::string& s) {
    {
        std::lock_guard<std::mutex> lk(logMtx);
        if (logQueue.size() >= 500) logQueue.pop_front();
        logQueue.push_back(s);
    }
    std::fprintf(stderr, "[vj_engine] %s\n", s.c_str());
}

// ===========================================================================
// Index worker
// ===========================================================================

void VjEngine::runIndex(std::string dir, std::string dbPath) {
    vj::IndexResult summary;
    std::string error;
    std::string finalInfo;
    bool cancelled = false;

    std::error_code ec;
    const fs::path root = vj::pathutil::fromUtf8(dir);
    const bool dirOk = fs::exists(root, ec) && fs::is_directory(root, ec);

    if (!dirOk) {
        error = "music directory does not exist or is not a directory: " + dir;
    } else {
        vj::FpDb db;
        if (!db.open(dbPath)) {
            error = "cannot open fingerprint database: " + dbPath;
        } else {
            vj::Indexer indexer;
            auto cb = [this](const vj::IndexProgress& p) {
                {
                    std::lock_guard<std::mutex> lk(indexMtx);
                    indexDone = p.done;
                    indexTotal = p.total;
                    indexInfo = p.info;
                }
                logLine("[index] " + p.info);
            };
            try {
                summary = indexer.indexDirectory(dir, db, indexWorkers, cb,
                                                 &indexCancel);
                cancelled = indexCancel.load(std::memory_order_acquire);
            } catch (const std::exception& e) {
                error = std::string("indexing failed: ") + e.what();
            } catch (...) {
                error = "indexing failed: unknown error";
            }
            if (error.empty()) {
                if (cancelled) {
                    finalInfo = "Analysis cancelled: ok=" +
                                std::to_string(summary.indexedOk) +
                                " skipped=" + std::to_string(summary.skipped) +
                                " failed=" + std::to_string(summary.failed);
                } else {
                    finalInfo = "Analysis complete: ok=" +
                                std::to_string(summary.indexedOk) +
                                " skipped=" + std::to_string(summary.skipped) +
                                " failed=" + std::to_string(summary.failed);
                }
            }
            db.close();
        }
    }
    if (!error.empty()) finalInfo = "Analysis failed: " + error;

    const int songCount = error.empty() ? countSongsAt(dbPath) : -1;
    {
        std::lock_guard<std::mutex> lk(indexMtx);
        indexInfo = finalInfo;
        indexError = error;
        hasIndexResult = true;
        resOk = summary.indexedOk;
        resSkipped = summary.skipped;
        resFailed = summary.failed;
        resCancelled = cancelled;
        indexCancelRequested = false;
        if (error.empty() && !cancelled) indexDone = indexTotal;
        cachedSongCount = songCount;
    }
    logLine("[index] " + finalInfo);
    indexBusy.store(false, std::memory_order_release);
}

// ===========================================================================
// Session worker — port of VizController::workerFunc (Qt-free)
// ===========================================================================

void VjEngine::runSession(std::string dbPath, std::string deviceId, int flags) {
    using clock = std::chrono::steady_clock;
    const bool injectOnly = (flags & VJ_ENGINE_SESSION_INJECT_ONLY) != 0;

    auto log = [this](const std::string& s) { logLine(s); };

    // ---- DB (optional: empty/missing DB => standby-only, spectrum still runs)
    vj::FpDb db;
    const bool hasDb = !dbPath.empty() && db.open(dbPath);
    int songCount = 0;
    if (hasDb) songCount = (int)db.listSongs().size();
    if (!hasDb && !dbPath.empty()) {
        log("Cannot open DB " + dbPath + " — continuing without track matching.");
    } else if (!hasDb) {
        log("No DB selected — running in standby-only mode.");
    } else if (songCount == 0) {
        log("DB has no indexed songs — no track matching, but viz still starts.");
    }

    auto ring = std::make_shared<vj::RingBuffer>((size_t)fp_params::SAMPLE_RATE * 30);
    {
        std::lock_guard<std::mutex> lk(injectMtx);
        injectRing = ring;
        injectResamplerRate = 0;
    }

    audioWriteCount.store(0, std::memory_order_relaxed);
    injectedSamples.store(0, std::memory_order_relaxed);
    captureBlocks.store(0, std::memory_order_relaxed);
    resetAudioFlag.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(snapMtx);
        snap = SessionSnap{};
        snap.running = true;
        snap.injectOnly = injectOnly;
        snap.dbLoaded = hasDb;
        snap.songCount = songCount;
        snap.deviceId = deviceId;
        snap.sampleRate = fp_params::SAMPLE_RATE;
        snap.status = "standby";
    }

    // ---- capture sink: resample device-rate mono -> 44.1 kHz -> ring ------
    struct CapSink final : vjmac::CaptureSink {
        VjEngine* eng = nullptr;
        vj::RingBuffer* ring = nullptr;
        vj::MonoResampler resampler;
        int rate = 0;

        void onCaptureBlock(const float* mono, size_t frames, int sampleRate) override {
            if (!ring || !mono || frames == 0 || sampleRate <= 0) return;
            if (rate != sampleRate) {
                resampler.reset(sampleRate);
                rate = sampleRate;
            }
            std::vector<float> out;
            out.reserve(frames * 2 + 8);
            resampler.process(mono, frames, out);
            if (!out.empty()) ring->write(out.data(), out.size());
            eng->captureBlocks.fetch_add(1, std::memory_order_relaxed);
            eng->audioWriteCount.fetch_add(1, std::memory_order_relaxed);
        }

        void onCaptureError(const std::string& message) override {
            {
                std::lock_guard<std::mutex> lk(eng->snapMtx);
                eng->snap.captureActive = false;
                eng->snap.error = message;
            }
            eng->logLine("ERROR: " + message);
        }
    };

    CapSink capSink;
    capSink.eng = this;
    capSink.ring = ring.get();

    vjmac::AudioCapture capture;
    bool captureOk = false;
    if (!injectOnly) {
        std::string err;
        captureOk = capture.start(deviceId, &capSink, &err);
        {
            std::lock_guard<std::mutex> lk(snapMtx);
            snap.captureActive = captureOk;
            snap.error = captureOk ? std::string() : err;
            if (captureOk) {
                snap.deviceName = capture.deviceName();
                if (!capture.deviceUid().empty()) snap.deviceId = capture.deviceUid();
            }
        }
        if (captureOk) {
            char b[512];
            std::snprintf(b, sizeof(b),
                          "Capture started: '%s' (%d Hz, %d ch) — downmix + resample to 44100 Hz.",
                          capture.deviceName().c_str(), (int)capture.sampleRate(),
                          capture.channels());
            log(b);
        } else {
            log("ERROR: audio capture unavailable: " + err +
                " — running without capture; PCM injection still available.");
        }
    } else {
        log("Session started in inject-only mode (no CoreAudio device opened).");
    }

    // ---- shared recognition / visualization objects ------------------------
    vj::SpectrumAnalyzer analyzer(fp_params::SAMPLE_RATE);
    vj::BeatTracker beatTracker;
    auto matchEngine = vj::createMatchEngine(vj::MatchParams{});

    // Windows 5197ca2 SpectrumAnalyzer: `bins` are the NEW 64 log display
    // bands (post-AGC), rawBins are the legacy Mel bands pre-AGC (BeatTracker),
    // logRawBins are the log bands pre-AGC (reference-waveform matching).
    std::vector<float> bins(VIZ_SPECTRUM_BINS, 0.f);
    std::vector<float> rawBins(VIZ_SPECTRUM_BINS, 0.f);
    std::vector<float> logRawBins(VIZ_SPECTRUM_BINS, 0.f);
    std::vector<float> refDisplayBins(VIZ_SPECTRUM_BINS, 0.f);
    float refGain[3] = {1.f, 1.f, 1.f};
    bool refWasActive = false;
    std::string lastRefLog;
    std::vector<float> display64(VIZ_SPECTRUM_BINS, 0.f);
    std::vector<float> bins48(kOutBins, 0.f);

    constexpr size_t windowSamplesStable = (size_t)fp_params::SAMPLE_RATE * 12;
    constexpr size_t windowSamplesTransition = (size_t)fp_params::SAMPLE_RATE * 6;
    constexpr size_t kMaxPhaseOff =
        (size_t)fp_params::HOP_SIZE * (kQueryPhases - 1) / kQueryPhases;
    std::vector<int16_t> i16(windowSamplesStable + kMaxPhaseOff);

    const auto tStart = clock::now();
    auto nextTick = clock::now();
    auto nextSpectrum = clock::now();
    auto lastBeatTick = clock::now();

    bool wasSilent = true;
    int transitionTickIdx = 0;
    const auto silenceTimeout = std::chrono::seconds(10);
    auto lastAudioTime = clock::now();
    auto lastAudible = clock::now();   // last 2048-window frame with real audio energy
    auto lastAudioWriteTime = clock::now();
    uint64_t lastWriteCount = 0;
    uint64_t lastResetFlag = 0;
    // Audio-energy hold for pause/scratch must not treat line-input noise as a
    // performance: ~-50 dBFS floor for that decision (Windows audibleHoldPeak).
    const float audibleHoldPeak = 0.003f;

    // ProDJ Link fallback display state (worker-local, mirrors Windows).
    bool linkShowing = false;
    std::string linkKeyShown;
    std::string linkLoggedKey;

    // Two peaks, mirroring the Windows worker's two sources:
    //   lastPeak    = peak of the latest 2048-sample FFT window -> onSpectrum
    //                 peak -> snapshot."peak" / level meter / visuals.
    //   lastRecPeak = peak over the latest 0.5 s of ring audio -> the analogue
    //                 of WASAPI capture's 0.5 s block peak (cap.peakLevel()),
    //                 used for silence detection and query AGC gain.  Using
    //                 the 46 ms spectrum peak for the gain would pump the AGC
    //                 up to 30x in short gaps and shred query hashes.
    float lastPeak = 0.f;         // raw 2048-window sample peak
    float lastRecPeak = 0.f;      // 0.5 s ring peak (WASAPI block-peak analogue)
    float lastDisplayPeak = 0.f;  // display peak -> snapshot."peak"
    float lastBeat = 0.f;
    bool lastOnset = false;
    bool lastRefActive = false;
    float lastRefLow = 1.f, lastRefMid = 1.f, lastRefHigh = 1.f;
    std::string lastRefSig;

    auto setStatus = [this](const char* s) {
        std::lock_guard<std::mutex> lk(snapMtx);
        if (snap.status != s) snap.status = s;
    };

    // ---- track metadata + cover extraction (cached per song) --------------
    fs::path coverDir;
    int lastCoverSong = -1;
    struct TrackMeta {
        std::string title, artist, album, coverPath, songName;
    };
    TrackMeta cachedTrack;

    auto buildTrackMeta = [&](int songId) -> TrackMeta {
        TrackMeta t;
        vj::SongInfo info = hasDb ? db.getSong(songId) : vj::SongInfo{};
        t.songName = info.songName;
        t.title = info.songName;
        if (songId != lastCoverSong) {
            lastCoverSong = songId;
            vj::AudioTags tags = vj::readAudioTags(info.filePath);
            if (!tags.title.empty()) t.title = tags.title;
            if (!tags.artist.empty()) t.artist = tags.artist;
            if (!tags.album.empty()) t.album = tags.album;
            if (!tags.coverData.empty() && !dbPath.empty()) {
                if (coverDir.empty()) {
                    coverDir = vj::pathutil::fromUtf8(dbPath).parent_path() /
                               ".VJVision_covers";
                }
                std::error_code cec;
                fs::create_directories(coverDir, cec);
                const std::string ext =
                    tags.coverExt.empty() ? std::string("jpg") : tags.coverExt;
                const fs::path cf = coverDir /
                    ("song_" + std::to_string(songId) + "." + ext);
                const std::string cfUtf8 = vj::pathutil::toUtf8(cf);
                FILE* fp = vj::pathutil::fopenUtf8(cfUtf8, "wb");
                if (fp) {
                    std::fwrite(tags.coverData.data(), 1, tags.coverData.size(), fp);
                    std::fclose(fp);
                    t.coverPath = cfUtf8;
                }
            }
            cachedTrack = t;
        } else {
            t.title = cachedTrack.title;
            t.artist = cachedTrack.artist;
            t.album = cachedTrack.album;
            t.coverPath = cachedTrack.coverPath;
            t.songName = cachedTrack.songName;
        }
        return t;
    };

    // Log throttling for Tentative/MixHold (same as Windows).
    int lastTentativeSong = -2;
    clock::time_point lastTentLog{};

    // ---- main worker loop --------------------------------------------------
    while (!sessionStop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const auto now = clock::now();

        // "Audio is fresh" = a capture block or an injection chunk arrived in
        // the last 1.5 s.  Real capture writes every ~10 ms; an injected clip
        // stays live for 1.5 s after its last chunk, then reads as silence
        // (so a stale ring can never pin a track forever / survive a lost
        // device).  This generalises the Windows worker's cap.deviceLost().
        const uint64_t writes = audioWriteCount.load(std::memory_order_relaxed);
        if (writes != lastWriteCount) {
            lastWriteCount = writes;
            lastAudioWriteTime = now;
        }
        const bool audioFresh =
            (now - lastAudioWriteTime) < std::chrono::milliseconds(1500);

        // ---- test hook: reset ring/engine to a fresh standby state ---------
        const uint64_t rst = resetAudioFlag.load(std::memory_order_relaxed);
        if (rst != lastResetFlag) {
            lastResetFlag = rst;
            matchEngine->reset();
            analyzer.reset();
            beatTracker.reset();
            std::fill(bins.begin(), bins.end(), 0.f);
            std::fill(rawBins.begin(), rawBins.end(), 0.f);
            std::fill(logRawBins.begin(), logRawBins.end(), 0.f);
            std::fill(refDisplayBins.begin(), refDisplayBins.end(), 0.f);
            std::fill(display64.begin(), display64.end(), 0.f);
            std::fill(bins48.begin(), bins48.end(), 0.f);
            lastPeak = 0.f;
            lastRecPeak = 0.f;
            lastDisplayPeak = 0.f;
            lastBeat = 0.f;
            lastOnset = false;
            lastRefActive = false;
            lastRefLow = lastRefMid = lastRefHigh = 1.f;
            lastRefSig.clear();
            refGain[0] = refGain[1] = refGain[2] = 1.f;
            refWasActive = false;
            lastRefLog.clear();
            lastAudioTime = now;
            lastAudible = now;
            lastCoverSong = -1;
            cachedTrack = TrackMeta{};
            wasSilent = true;
            lastTentativeSong = -2;
            transitionTickIdx = 0;
            nextTick = now;
            // test hook: forget worker-local link display state; a still-valid
            // fallback is re-shown at the top of the next loop iteration.
            linkShowing = false;
            linkKeyShown.clear();
            linkLoggedKey.clear();
            {
                std::lock_guard<std::mutex> lk(snapMtx);
                snap.hasTrack = false;
                snap.trackId = -1;
                snap.title.clear();
                snap.artist.clear();
                snap.album.clear();
                snap.coverPath.clear();
                snap.songName.clear();
                snap.key.clear();
                snap.trackSource.clear();
                snap.conf = 0.0;
                snap.votes = 0;
                snap.offsetSec = 0.0;
                snap.localAgc = false;
                snap.event = "None";
                snap.status = "standby";
                snap.candidate = CandidateSnap{};
                snap.battery = BatterySnap{};
                snap.peak = 0.f;
                snap.samplePeak = 0.f;
                snap.beat = 0.f;
                snap.onset = false;
                snap.refActive = false;
                snap.refLow = snap.refMid = snap.refHigh = 1.f;
                snap.refSig.clear();
                std::memcpy(snap.bins, bins48.data(), sizeof(float) * kOutBins);
                std::memcpy(snap.displayBins, display64.data(), sizeof(float) * VIZ_SPECTRUM_BINS);
            }
        }

        // ---- ProDJ Link fallback track (shown only while no fingerprint
        //      track is locked) — port of Windows VizController::workerFunc --
        {
            VjEngine::LinkFallback lf;
            {
                std::lock_guard<std::mutex> lk(linkMtx);
                lf = linkFallback;
            }
            const bool linkValid = lf.valid && !lf.title.empty();
            const bool softPaused = linkPaused.load(std::memory_order_relaxed);
            const bool linkActive = linkValid && !softPaused;
            const bool fpLocked = matchEngine->currentSongId() >= 0;
            if (linkActive && !fpLocked) {
                if (!linkShowing || lf.key != linkKeyShown) {
                    {
                        std::lock_guard<std::mutex> lk(snapMtx);
                        snap.hasTrack = true;
                        snap.trackId = -1;
                        snap.title = lf.title;
                        snap.artist = lf.artist;
                        snap.album = lf.album;
                        snap.coverPath = lf.coverPath;
                        snap.songName.clear();
                        snap.key = lf.key;
                        snap.trackSource = "link";
                        snap.conf = 0.0;
                    }
                    linkShowing = true;
                    linkKeyShown = lf.key;
                    setStatus("listening");
                    if (linkLoggedKey != lf.key) {
                        linkLoggedKey = lf.key;
                        log("ProDJ Link track: '" + lf.title + "' / " + lf.artist +
                            (lf.coverPath.empty() ? " [no cover]" : " [cover]"));
                    }
                }
            } else if (linkShowing && (!linkActive || fpLocked)) {
                // Scratch / touch-jog: the CDJ reports paused while the audio is
                // still live. Keep the last ProDJ track until sound has been gone
                // for 1.4 s; a fingerprint lock overrides the fallback at once.
                if (!fpLocked &&
                    (softPaused || linkAudioHold.load(std::memory_order_relaxed)) &&
                    now - lastAudible < std::chrono::milliseconds(1400)) {
                    // keep linkShowing / linkKeyShown; status stays "listening"
                } else {
                    linkShowing = false;
                    linkKeyShown.clear();
                    linkLoggedKey.clear();
                    if (!fpLocked) {
                        {
                            std::lock_guard<std::mutex> lk(snapMtx);
                            snap.hasTrack = false;
                            snap.trackId = -1;
                            snap.trackSource.clear();
                            snap.key.clear();
                            snap.status = "standby";
                        }
                        log("ProDJ Link track cleared (paused, silent >1.4 s).");
                    }
                }
            }
        }

        // ---- spectrum @ ~30 fps --------------------------------------------
        if (now >= nextSpectrum) {
            nextSpectrum = now + std::chrono::milliseconds(33);
            float beatDt = std::chrono::duration<float>(now - lastBeatTick).count();
            beatDt = std::min(0.25f, std::max(0.005f, beatDt));
            lastBeatTick = now;

            bool refActiveNow = false;
            float displayPeak = 0.f;

            if (!audioFresh) {
                // No audio source writing (capture lost / injection stopped):
                // equivalent to the Windows deviceLost / silent branch.
                refWasActive = false;
                lastRefLog.clear();
                std::fill(bins.begin(), bins.end(), 0.f);
                std::fill(rawBins.begin(), rawBins.end(), 0.f);
                std::fill(logRawBins.begin(), logRawBins.end(), 0.f);
                std::fill(refDisplayBins.begin(), refDisplayBins.end(), 0.f);
                std::fill(display64.begin(), display64.end(), 0.f);
                std::fill(bins48.begin(), bins48.end(), 0.f);
                beatTracker.process(rawBins.data(), VIZ_SPECTRUM_BINS, beatDt, true);
                lastPeak = 0.f;
                lastRecPeak = 0.f;
                lastDisplayPeak = 0.f;
                lastRefActive = false;
                lastRefLow = lastRefMid = lastRefHigh = 1.f;
                lastRefSig.clear();
                if (!linkShowing) setStatus("standby");
            } else {
                auto win = ring->readLatest(vj::SpectrumAnalyzer::FFT_SIZE);
                float pk = 0.f;
                for (float s : win) {
                    const float a = s < 0.f ? -s : s;
                    if (a > pk) pk = a;
                }
                // 0.5 s ring peak = WASAPI capture's block-peak analogue; used
                // by the recognition cadence (not by the display peak below).
                auto recWin = ring->readLatest((size_t)fp_params::SAMPLE_RATE / 2);
                float rpk = 0.f;
                for (float s : recWin) {
                    const float a = s < 0.f ? -s : s;
                    if (a > rpk) rpk = a;
                }
                lastRecPeak = rpk;

                if (pk > kSilencePeakThreshold) {
                    if (pk > audibleHoldPeak) lastAudible = now;
                    // NEW SpectrumAnalyzer (5197ca2): outBins = 64 log bands
                    // post-AGC; rawOut = legacy Mel pre-AGC for BeatTracker;
                    // logRawOut = log bands pre-AGC for reference matching.
                    analyzer.analyze(win.data(), win.size(), bins.data(),
                                     rawBins.data(), logRawBins.data());
                    beatTracker.process(rawBins.data(), VIZ_SPECTRUM_BINS, beatDt, false);

                    // ---- ProDJ Link reference-waveform display matching -----
                    // The CDJ's 3-band waveform preview is a track-relative
                    // envelope. Match the live recording to the preview at the
                    // current play position and apply a per-band (low/mid/high)
                    // display gain (compensates low output volume / EQ without
                    // touching recognition or claiming an absolute dBFS value).
                    // Playing decks are summed so two-track mixes stay matched.
                    float ref[3] = {0.f, 0.f, 0.f};
                    int activeRefs = 0;
                    std::string refSig;

                    // 1) test override (standalone smoke / fault injection)
                    {
                        std::lock_guard<std::mutex> lk(refMtx);
                        if (testRefActive) {
                            ref[0] = std::clamp(testRefLow, 0.f, 1.f);
                            ref[1] = std::clamp(testRefMid, 0.f, 1.f);
                            ref[2] = std::clamp(testRefHigh, 0.f, 1.f);
                            activeRefs = 1;
                            refSig = testRefSig;
                        }
                    }
                    // 2) production provider: the in-process beatlink
                    //    singletons populated by the ProDJ Link worker
                    //    (link_mac): same calls as Windows 5197ca2.
#if VJ_ENGINE_WITH_BEATLINK
                    if (activeRefs == 0) {
                        try {
                            auto& vc = beatlink::VirtualCdj::getInstance();
                            if (vc.isRunning()) {
                                auto& mf = beatlink::data::MetadataFinder::getInstance();
                                auto& tf = beatlink::data::TimeFinder::getInstance();
                                auto& wf = beatlink::data::WaveformFinder::getInstance();
                                for (int n = 1; n <= 6; ++n) {
                                    auto st = std::dynamic_pointer_cast<beatlink::CdjStatus>(
                                        vc.getLatestStatusFor(n));
                                    if (!st || !st->isPlaying()) continue;
                                    auto wp = wf.getLatestPreviewFor(n);
                                    auto md = mf.getLatestMetadataFor(n);
                                    if (!wp || !md ||
                                        wp->getStyle() !=
                                            beatlink::data::WaveformStyle::THREE_BAND)
                                        continue;
                                    const int dur = md->getDuration();
                                    const int segs = wp->getSegmentCount();
                                    if (dur <= 0 || segs <= 0) continue;
                                    const int64_t ms = tf.getTimeFor(n);
                                    if (ms < 0) continue;
                                    const int idx = std::clamp(
                                        static_cast<int>((double)ms * segs / (dur * 1000.0)),
                                        0, segs - 1);
                                    const float low = static_cast<float>(wp->segmentHeight(
                                        idx, beatlink::data::ThreeBandLayer::LOW));
                                    const float midCum = static_cast<float>(wp->segmentHeight(
                                        idx, beatlink::data::ThreeBandLayer::MID));
                                    const float highCum = static_cast<float>(wp->segmentHeight(
                                        idx, beatlink::data::ThreeBandLayer::HIGH));
                                    const float maxH = static_cast<float>(
                                        std::max(1, wp->getMaxHeight()));
                                    ref[0] += std::max(0.f, low) / maxH;
                                    ref[1] += std::max(0.f, midCum - low) / maxH;
                                    ref[2] += std::max(0.f, highCum - midCum) / maxH;
                                    activeRefs++;
                                    refSig += "P" + std::to_string(n) + "#" +
                                              std::to_string(md->getTrackReference().getRekordboxId()) +
                                              " ";
                                }
                            }
                        } catch (...) {}
                    }
#endif
                    if (activeRefs > 0 && pk > kSilencePeakThreshold) {
                        float energy[3] = {0.f, 0.f, 0.f};
                        int counts[3] = {0, 0, 0};
                        for (int i = 0; i < VIZ_SPECTRUM_BINS; ++i) {
                            // log-band low/mid/high split for reference-waveform
                            // display matching (≈30–200 Hz / 200 Hz–2 kHz / 2–16 kHz)
                            const int b = i <= 18 ? 0 : (i <= 42 ? 1 : 2);
                            energy[b] += logRawBins[i] * logRawBins[i];
                            counts[b]++;
                        }
                        float targetGain[3];
                        for (int b = 0; b < 3; ++b) {
                            const float rms = std::sqrt(energy[b] / std::max(1, counts[b]));
                            const float target = std::clamp(
                                0.10f + 1.55f * std::clamp(ref[b], 0.f, 1.f), 0.08f, 0.95f);
                            targetGain[b] = std::clamp(target / std::max(rms, 0.002f), 0.35f, 64.0f);
                        }
                        if (!refWasActive) {
                            for (int b = 0; b < 3; ++b) refGain[b] = targetGain[b];
                        } else {
                            for (int b = 0; b < 3; ++b) {
                                const float a = targetGain[b] > refGain[b] ? 0.16f : 0.07f;
                                refGain[b] += (targetGain[b] - refGain[b]) * a;
                            }
                        }
                        refWasActive = true;
                        // Apply reference gain without clipping individual bands,
                        // then scale the whole frame so its loudest band lands at
                        // 0.90 (preserves low/mid/high balance and relative tops).
                        float refMax = 0.f;
                        for (int i = 0; i < VIZ_SPECTRUM_BINS; ++i) {
                            const int b = i <= 18 ? 0 : (i <= 42 ? 1 : 2);
                            refDisplayBins[i] = logRawBins[i] * refGain[b];
                            refMax = std::max(refMax, refDisplayBins[i]);
                        }
                        const float refHead = refMax > 0.90f ? 0.90f / refMax : 1.f;
                        for (int i = 0; i < VIZ_SPECTRUM_BINS; ++i)
                            refDisplayBins[i] = std::clamp(refDisplayBins[i] * refHead, 0.f, 1.f);
                        if (refSig != lastRefLog) {
                            lastRefLog = refSig;
                            std::string trimmedSig = refSig;
                            while (!trimmedSig.empty() && trimmedSig.back() == ' ')
                                trimmedSig.pop_back();
                            char rbuf[320];
                            std::snprintf(rbuf, sizeof(rbuf),
                                          "reference waveform matched: %s(gain L%.2f M%.2f H%.2f)",
                                          trimmedSig.c_str(), refGain[0], refGain[1], refGain[2]);
                            log(rbuf);
                        }
                        refActiveNow = true;
                    } else {
                        // No playing deck / no test reference: back to the plain
                        // log display bins.  The snapshot's reference gains read
                        // 1.0 while inactive (the internal refGain state is
                        // re-seeded from targetGain when a reference returns).
                        refWasActive = false;
                        lastRefLog.clear();
                        lastRefLow = lastRefMid = lastRefHigh = 1.f;
                        lastRefSig.clear();
                    }

                    // Display level (Windows 5197ca2): raw peak mapped to a
                    // -56..0 dBFS scale, OR-ed with post-AGC log-band liveness
                    // so quiet line inputs still show a live meter.
                    float bandMax = 0.f;
                    for (float b : bins) bandMax = std::max(bandMax, b);
                    const float db = 20.f * std::log10(std::max(pk, 1e-7f));
                    const float dbLevel = std::clamp((db + 56.f) / 56.f, 0.f, 1.f);
                    displayPeak = std::clamp(
                        std::max(dbLevel, 0.08f + 0.92f * bandMax), 0.f, 1.f);

                    const float* outBins = refActiveNow ? refDisplayBins.data() : bins.data();
                    downsampleBins(outBins, VIZ_SPECTRUM_BINS, bins48.data(), kOutBins);
                    std::memcpy(display64.data(), outBins, sizeof(float) * VIZ_SPECTRUM_BINS);
                    lastPeak = pk; // raw 2048-window peak (diagnostic samplePeak)
                    lastDisplayPeak = displayPeak;
                    lastRefActive = refActiveNow;
                    if (refActiveNow) {
                        lastRefLow = refGain[0];
                        lastRefMid = refGain[1];
                        lastRefHigh = refGain[2];
                        lastRefSig = refSig;
                    } else {
                        // gains read 1.0 while no reference is active (the
                        // internal refGain is re-seeded on the next activation)
                        lastRefLow = lastRefMid = lastRefHigh = 1.f;
                        lastRefSig.clear();
                    }
                    if (matchEngine->currentSongId() < 0) setStatus("listening");
                } else {
                    refWasActive = false;
                    lastRefLog.clear();
                    std::fill(bins.begin(), bins.end(), 0.f);
                    std::fill(rawBins.begin(), rawBins.end(), 0.f);
                    std::fill(logRawBins.begin(), logRawBins.end(), 0.f);
                    std::fill(refDisplayBins.begin(), refDisplayBins.end(), 0.f);
                    std::fill(display64.begin(), display64.end(), 0.f);
                    std::fill(bins48.begin(), bins48.end(), 0.f);
                    beatTracker.process(rawBins.data(), VIZ_SPECTRUM_BINS, beatDt, true);
                    lastPeak = 0.f;
                    lastDisplayPeak = 0.f;
                    lastRefActive = false;
                    lastRefLow = lastRefMid = lastRefHigh = 1.f;
                    lastRefSig.clear();
                }
            }
            lastBeat = beatTracker.beat();
            lastOnset = beatTracker.onset();

            const double nowSec = std::chrono::duration<double>(now - tStart).count();
            {
                std::lock_guard<std::mutex> lk(snapMtx);
                snap.peak = lastDisplayPeak;
                snap.samplePeak = std::min(lastPeak, 1.f);
                snap.beat = lastBeat;
                snap.onset = lastOnset;
                std::memcpy(snap.bins, bins48.data(), sizeof(float) * kOutBins);
                std::memcpy(snap.displayBins, display64.data(),
                            sizeof(float) * VIZ_SPECTRUM_BINS);
                snap.refActive = lastRefActive;
                snap.refLow = lastRefLow;
                snap.refMid = lastRefMid;
                snap.refHigh = lastRefHigh;
                snap.refSig = lastRefSig;
                snap.ticks++;
                snap.sessionSec = nowSec;
                snap.captureBlocks = captureBlocks.load(std::memory_order_relaxed);
                snap.injectedSamples = injectedSamples.load(std::memory_order_relaxed);
            }
        }

        // ---- recognition cadence -------------------------------------------
        //   no track locked yet ........ 0.5 s (fast first-track pickup)
        //   stable confirmed track ..... 2 s (steady, low CPU)
        //   transition (mix / FX) ...... 0.5 s until the bar fills back
        // Silent -> audible edge fires recognition immediately.
        // Recognition energy / AGC / silence use the 0.5 s window peak, as
        // the Windows worker used cap.peakLevel() (block peak).
        const float peak = lastRecPeak;
        const bool isSilent = peak < kSilencePeakThreshold;
        if (wasSilent && !isSilent) nextTick = now;
        wasSilent = isSilent;

        if (now < nextTick) continue;
        const bool trackLocked = matchEngine->currentSongId() >= 0;
        const bool transitioning = matchEngine->transitionActive();
        nextTick = now + ((trackLocked && !transitioning)
                              ? std::chrono::seconds(2)
                              : std::chrono::milliseconds(500));

        const double nowSec = std::chrono::duration<double>(now - tStart).count();

        // Publish one engine tick to the snapshot (battery/candidate/event).
        auto publishTick = [&](const vj::MatchTick& mt, const vj::FpResult& result,
                               bool silent) {
            const bool hasCand = (mt.event == vj::MatchEvent::Tentative ||
                                  mt.event == vj::MatchEvent::MixHold);
            std::string candName;
            if (hasCand && hasDb) candName = db.getSong(mt.songId).songName;
            std::lock_guard<std::mutex> lk(snapMtx);
            snap.event = eventName(mt.event);
            // A ProDJ Link fallback track carries confidence 0 on Windows; do
            // not let background fingerprint ticks leak a non-zero conf onto
            // its snapshot while it is the displayed track.
            snap.conf = linkShowing ? 0.0 : mt.confidence;
            snap.votes = silent ? 0 : result.alignedVotes;
            snap.offsetSec = silent ? 0.0 : result.offsetSec;
            snap.localAgc = silent ? false : result.localAgc;
            snap.candidate.songId = hasCand ? mt.songId : -1;
            snap.candidate.songName = hasCand ? candName : std::string();
            snap.candidate.votes = hasCand ? mt.streakVotes : 0;
            snap.candidate.bars = hasCand ? mt.streakVotes : 0;
            snap.battery.curId = mt.curSongId;
            snap.battery.curBar = mt.curVotes;
            snap.battery.candId = hasCand ? mt.songId : -1;
            snap.battery.candBar = hasCand ? mt.streakVotes : 0;
            snap.battery.ev = (int)mt.event;
            snap.battery.conf = silent ? 0.0 : mt.confidence;
            snap.matchTicks++;
            snap.sessionSec = nowSec;
        };

        // ---- silent path: 10 s auto-standby ---------------------------------
        if (peak < kSilencePeakThreshold) {
            vj::FpResult empty;
            vj::MatchTick mtSilent = matchEngine->tick(empty, nowSec);
            publishTick(mtSilent, empty, true);
            if (lastAudioTime + silenceTimeout <= now) {
                lastAudioTime = now; // fire once per timeout window
                matchEngine->reset();
                // Windows 5197ca2: while a ProDJ Link fallback is displayed the
                // timeout only releases the fingerprint lock — the link track
                // stays on screen (it is re-asserted at the loop top once the
                // fallback is valid and not paused).
                if (!linkShowing) {
                    {
                        std::lock_guard<std::mutex> lk(snapMtx);
                        snap.hasTrack = false;
                        snap.trackId = -1;
                        snap.trackSource.clear();
                        snap.key.clear();
                        snap.status = "standby";
                        snap.event = "None";
                        snap.conf = 0.0;
                        snap.votes = 0;
                        snap.offsetSec = 0.0;
                        snap.localAgc = false;
                        snap.candidate = CandidateSnap{};
                        snap.battery = BatterySnap{};
                    }
                    // Title/artist/album/coverPath intentionally preserved for
                    // the visual fade-out, exactly like the Windows worker.
                    log("Silence timeout → standby (engine reset, title preserved during fade).");
                }
                wasSilent = true;
            }
            continue;
        }
        lastAudioTime = now;

        // ---- fingerprint matching (DB only; standby-only mode skips this) ---
        vj::FpResult result;
        size_t fpsCount = 0;
        const size_t windowSamples =
            transitioning ? windowSamplesTransition : windowSamplesStable;

        if (hasDb) {
            int phaseOff[kQueryPhases];
            for (int p = 0; p < kQueryPhases; ++p)
                phaseOff[p] = p * fp_params::HOP_SIZE / kQueryPhases;

            const size_t readSamples = windowSamples + kMaxPhaseOff;
            auto snapWin = ring->readLatest(readSamples);
            // Normalize against the latest 2048-sample window peak (the live
            // analogue of the capture block's local 0.5 s peak on Windows).
            const float gain = (std::min)(30.f, 0.95f / peak);
            for (size_t i = 0; i < readSamples; ++i) {
                float v = snapWin[i] * gain;
                if (v > 1.f) v = 1.f;
                if (v < -1.f) v = -1.f;
                i16[i] = (int16_t)(v * 32767.f);
            }

            // 4-phase baseline scan: peaks per phase, hashes, best alignment.
            std::vector<vj::Peak> phasePeaks[kQueryPhases];
            const double winSec =
                (double)windowSamples / fp_params::SAMPLE_RATE;
            for (int p = 0; p < kQueryPhases; ++p) {
                const int po = phaseOff[p];
                vj::Spectrogram spec = vj::computeSpectrogram(
                    i16.data() + po, windowSamples, fp_params::SAMPLE_RATE);
                phasePeaks[p] = vj::extractPeaks(spec);
                auto fps = vj::generateHashes(phasePeaks[p]);
                fpsCount = (std::max)(fpsCount, fps.size());
                if (fps.empty()) continue;
                auto hits = db.lookupHashes(fps);
                vj::FpResult r = alignBestTail(fps, hits);
                if (!r.matched) continue;
                // Invariant mapping between the DB file clock and the live
                // clock: delta = (dbPos - livePos) + windowStart.
                r.offsetSec += winSec - nowSec;
                if (!result.matched || r.alignedVotes > result.alignedVotes ||
                    (r.alignedVotes == result.alignedVotes &&
                     r.inputConfidence > result.inputConfidence))
                    result = r;
            }

            // --- fader-low AGC tail pass (transitions only, every other tick) ---
            if (transitioning) ++transitionTickIdx;
            if (transitioning && (transitionTickIdx % 2 == 0)) {
                constexpr size_t kAgcSamples = (size_t)fp_params::SAMPLE_RATE * 3;
                auto tail = ring->readLatest(kAgcSamples + kMaxPhaseOff);
                float tailPeak = 0.f;
                for (float s : tail) {
                    const float a = s < 0.f ? -s : s;
                    if (a > tailPeak) tailPeak = a;
                }
                if (tailPeak >= kSilencePeakThreshold) {
                    const float tailGain = (std::min)(50.f, 0.95f / tailPeak);
                    std::vector<int16_t> t16(kAgcSamples + kMaxPhaseOff);
                    for (size_t i = 0; i < t16.size(); ++i) {
                        float v = tail[i] * tailGain;
                        if (v > 1.f) v = 1.f;
                        if (v < -1.f) v = -1.f;
                        t16[i] = (int16_t)(v * 32767.f);
                    }
                    for (int po : phaseOff) {
                        vj::Spectrogram spec = vj::computeSpectrogram(
                            t16.data() + po, kAgcSamples, fp_params::SAMPLE_RATE);
                        auto tpeaks = vj::extractPeaks(spec);
                        auto tfps = vj::generateHashes(tpeaks);
                        if ((int)tfps.size() < kMinSliceHashes) continue;
                        auto thits = db.lookupHashes(tfps);
                        vj::FpResult tr = vj::alignMatches(tfps, thits, (int)tfps.size());
                        if (tr.matched && tr.alignedVotes >= kMinAlignedVotes) {
                            tr.sliceSec = 3.0;
                            tr.localAgc = true;
                            tr.offsetSec += 3.0 - nowSec;
                            if (tr.inputConfidence > result.inputConfidence)
                                result = tr;
                        }
                    }
                }
            }
        }

        vj::MatchTick mt = matchEngine->tick(result, nowSec);
        publishTick(mt, result, false);

        // Debug tick line (stderr only, same shape as the Windows worker).
        {
            const char* evName = eventName(mt.event);
            std::fprintf(stderr,
                         "[viz] tick event=%-10s conf=%.4f songId=%d fps=%zu win=%zus%s"
                         " votes=%d slice=%.1fs off=%.2f%s bar cur=%d/10 cand=%d/10\n",
                         evName, mt.confidence, mt.songId, fpsCount,
                         windowSamples / (size_t)fp_params::SAMPLE_RATE,
                         transitioning ? " [transition]" : "",
                         result.alignedVotes, result.sliceSec, result.offsetSec,
                         result.localAgc ? " [agc]" : "",
                         mt.curVotes, mt.streakVotes);
        }

        if (mt.event == vj::MatchEvent::Confirmed) {
            // Only a CONFIRMED switch updates the displayed track.
            TrackMeta t = buildTrackMeta(mt.songId);
            // The fingerprint lock supersedes a ProDJ Link fallback immediately
            // (no 1.4 s hold): forget the worker-local link display state now,
            // so publishTick's conf for the confirming tick is the real match
            // confidence rather than the link-fallback 0.
            linkShowing = false;
            linkKeyShown.clear();
            linkLoggedKey.clear();
            {
                std::lock_guard<std::mutex> lk(snapMtx);
                snap.hasTrack = true;
                snap.trackId = mt.songId;
                snap.title = t.title;
                snap.artist = t.artist;
                snap.album = t.album;
                snap.coverPath = t.coverPath;
                snap.songName = t.songName;
                snap.key.clear();
                snap.trackSource = "fingerprint";
                snap.status = "matching";
                snap.conf = mt.confidence;
            }
            char evTag[96];
            std::snprintf(evTag, sizeof(evTag), " [bar %dv]", mt.evidenceVotes);
            char buf[768];
            std::snprintf(buf, sizeof(buf),
                          "CONFIRMED: '%s' conf=%.3f votes=%d slice=%.1fs%s%s",
                          t.title.c_str(), mt.confidence, result.alignedVotes,
                          result.sliceSec, evTag,
                          t.coverPath.empty() ? "" : "  [cover]");
            log(buf);
        } else if (mt.event == vj::MatchEvent::Tentative ||
                   mt.event == vj::MatchEvent::MixHold) {
            const bool firstTrack = (mt.event == vj::MatchEvent::Tentative);
            if (!firstTrack) setStatus("mixing");
            const bool newCandidate = (mt.songId != lastTentativeSong);
            const bool dueForProgress =
                (now - lastTentLog) >= std::chrono::seconds(3);
            if (newCandidate || dueForProgress) {
                lastTentativeSong = mt.songId;
                lastTentLog = now;
                vj::SongInfo info = hasDb ? db.getSong(mt.songId) : vj::SongInfo{};
                std::fprintf(stderr,
                             "[viz] candidate bar filling (%s): '%s' conf=%.3f "
                             "votes=%d slice=%.1fs%s\n",
                             firstTrack ? "standby" : "display held",
                             info.songName.c_str(), mt.confidence,
                             result.alignedVotes, result.sliceSec,
                             result.localAgc ? " [agc]" : "");
                char barTail[192];
                std::snprintf(barTail, sizeof(barTail),
                              " bar cand=%d/10 (%dt) cur=%d/10 (%s)",
                              mt.streakVotes, mt.streakTicks, mt.curVotes,
                              firstTrack ? "standby, no display change"
                                         : "holding previous song");
                char buf[768];
                std::snprintf(buf, sizeof(buf),
                              "%s%s: '%s' conf=%.3f votes=%d slice=%.1fs%s%s",
                              firstTrack ? "candidate" : "mix",
                              newCandidate ? "" : " …",
                              info.songName.c_str(), mt.confidence,
                              result.alignedVotes, result.sliceSec,
                              result.localAgc ? " [agc]" : "", barTail);
                log(buf);
            }
        }
        if (mt.event != vj::MatchEvent::Tentative &&
            mt.event != vj::MatchEvent::MixHold) {
            lastTentativeSong = -2;
        }
    }

    // ---- teardown ----------------------------------------------------------
    capture.stop();
    {
        std::lock_guard<std::mutex> lk(injectMtx);
        injectRing.reset();
        injectResamplerRate = 0;
    }
    db.close();
    {
        std::lock_guard<std::mutex> lk(snapMtx);
        snap.running = false;
        snap.captureActive = false;
        snap.status = "standby";
        snap.peak = 0.f;
        snap.samplePeak = 0.f;
        snap.beat = 0.f;
        snap.onset = false;
        snap.refActive = false;
        snap.refLow = snap.refMid = snap.refHigh = 1.f;
        snap.refSig.clear();
        std::fill(std::begin(snap.bins), std::end(snap.bins), 0.f);
        std::fill(std::begin(snap.displayBins), std::end(snap.displayBins), 0.f);
    }
    sessionRunning.store(false, std::memory_order_release);
    log("Session stopped.");
}

// ===========================================================================
// C API
// ===========================================================================

extern "C" {

const char* vj_engine_version(void) {
    return "3.0.0-macos.audio-core.parity5197";
}

VjEngine* vj_engine_create(const VjEngineConfig* config) {
    try {
        VjEngine* e = new VjEngine();
        if (config) {
            if (config->db_path && *config->db_path) e->dbPath = config->db_path;
            if (config->data_dir && *config->data_dir) e->dataDir = config->data_dir;
            e->indexWorkers = config->index_workers;
            e->lastDbPath = e->dbPath;
        }
        return e;
    } catch (...) {
        return nullptr;
    }
}

void vj_engine_destroy(VjEngine* e) {
    if (!e) return;
    if (e->indexBusy.load(std::memory_order_acquire)) {
        e->indexCancel.store(true, std::memory_order_release);
    }
    if (e->indexThread.joinable()) e->indexThread.join();
    e->sessionStop.store(true, std::memory_order_release);
    if (e->sessionThread.joinable()) e->sessionThread.join();
    delete e;
}

void vj_engine_free_string(char* s) { std::free(s); }

char* vj_engine_list_devices_json(void) {
    std::string o = "[";
    try {
        const auto devs = vjmac::listInputDevices();
        for (size_t i = 0; i < devs.size(); ++i) {
            const auto& d = devs[i];
            if (i) o += ",";
            o += "{";
            o += "\"index\":" + jint(d.index);
            o += ",\"id\":" + jstr(d.id);
            o += ",\"name\":" + jstr(d.name);
            o += ",\"shortName\":" + jstr(clipName(d.name));
            o += ",\"isLoopback\":false";
            o += ",\"isDefault\":" + jbool(d.isDefault);
            o += ",\"channels\":" + jint(d.channels);
            o += ",\"sampleRate\":" + jnum(d.sampleRate, 0);
            o += "}";
        }
    } catch (...) {
    }
    o += "]";
    return dupString(o);
}

int vj_engine_mic_authorization_status(void) {
    try {
        return vjmac::micAuthorizationStatus();
    } catch (...) {
        return -1;
    }
}

int vj_engine_request_mic_access(double timeout_s) {
    try {
        return vjmac::requestMicAccess(timeout_s) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ---- index -----------------------------------------------------------------

int vj_engine_index_start(VjEngine* e, const char* dir, const char* db_path) {
    if (!e || !dir || !*dir) return 0;
    bool expected = false;
    if (!e->indexBusy.compare_exchange_strong(expected, true,
                                              std::memory_order_acq_rel))
        return 0;
    if (e->indexThread.joinable()) e->indexThread.join();

    std::string db;
    {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        db = (db_path && *db_path) ? std::string(db_path)
                                   : (!e->lastDbPath.empty() ? e->lastDbPath : e->dbPath);
    }
    if (db.empty()) {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        e->indexDone = 0;
        e->indexTotal = 0;
        e->indexInfo = "Analysis failed: no database path configured";
        e->indexError = "no database path configured (pass db_path or set VjEngineConfig.db_path)";
        e->hasIndexResult = true;
        e->resOk = e->resSkipped = e->resFailed = 0;
        e->resCancelled = false;
        e->indexCancelRequested = false;
        e->indexBusy.store(false, std::memory_order_release);
        e->logLine("[index] ERROR: " + e->indexError);
        return 0;
    }

    const std::string d(dir);
    e->indexCancel.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        e->indexDone = 0;
        e->indexTotal = 0;
        e->indexInfo = "Starting analysis…";
        e->indexError.clear();
        e->hasIndexResult = false;
        e->resOk = e->resSkipped = e->resFailed = 0;
        e->resCancelled = false;
        e->indexCancelRequested = false;
        e->lastDbPath = db;
        e->cachedSongCount = countSongsAt(db);
    }
    e->logLine("[index] Starting analysis: dir='" + d + "' db='" + db + "'");
    try {
        e->indexThread = std::thread([e, d, db] { e->runIndex(d, db); });
    } catch (const std::exception& ex) {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        e->indexInfo = std::string("Analysis failed: ") + ex.what();
        e->indexError = ex.what();
        e->hasIndexResult = true;
        e->indexCancelRequested = false;
        e->indexBusy.store(false, std::memory_order_release);
        return 0;
    }
    return 1;
}

int vj_engine_index_cancel(VjEngine* e) {
    if (!e) return 0;
    if (!e->indexBusy.load(std::memory_order_acquire)) return 0;
    {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        if (!e->indexBusy.load(std::memory_order_acquire)) return 0;
        e->indexCancelRequested = true;
    }
    e->indexCancel.store(true, std::memory_order_release);
    return 1;
}

char* vj_engine_index_snapshot_json(VjEngine* e) {
    if (!e) return dupString("{}");
    std::lock_guard<std::mutex> lk(e->indexMtx);
    const bool busy = e->indexBusy.load(std::memory_order_acquire);
    const std::string dbPath =
        e->lastDbPath.empty() ? e->dbPath : e->lastDbPath;
    bool dbExists = false;
    if (!dbPath.empty()) {
        std::error_code ec;
        dbExists = fs::exists(vj::pathutil::fromUtf8(dbPath), ec);
    }
    int songCount = -1;
    if (dbExists) {
        if (busy) {
            songCount = (e->cachedSongCount < 0) ? 0 : e->cachedSongCount;
        } else {
            songCount = countSongsAt(dbPath);
        }
    }

    std::string o;
    o.reserve(512);
    o += "{";
    o += "\"busy\":" + jbool(busy);
    o += ",\"cancelling\":" + jbool(busy && e->indexCancelRequested);
    o += ",\"done\":" + jint(e->indexDone);
    o += ",\"total\":" + jint(e->indexTotal);
    o += ",\"info\":" + jstr(e->indexInfo);
    o += ",\"error\":" + jstr(e->indexError);
    o += ",\"result\":";
    if (e->hasIndexResult) {
        o += "{\"ok\":" + jint(e->resOk);
        o += ",\"skipped\":" + jint(e->resSkipped);
        o += ",\"failed\":" + jint(e->resFailed);
        o += ",\"cancelled\":" + jbool(e->resCancelled) + "}";
    } else {
        o += "null";
    }
    o += ",\"songCount\":" + jint(songCount);
    o += ",\"dbPath\":" + jstr(dbPath);
    o += ",\"dbExists\":" + jbool(dbExists);
    o += "}";
    return dupString(o);
}

// ---- DB helpers ------------------------------------------------------------

int vj_engine_db_song_count(VjEngine* e, const char* db_path) {
    if (!e) return -1;
    const std::string p = resolveDbPath(e, db_path);
    if (p.empty()) return -1;
    return countSongsAt(p);
}

char* vj_engine_db_songs_json(VjEngine* e, const char* db_path, int limit) {
    if (!e) return dupString("[]");
    const std::string p = resolveDbPath(e, db_path);
    if (p.empty()) return dupString("[]");
    std::error_code ec;
    if (!fs::exists(vj::pathutil::fromUtf8(p), ec)) return dupString("[]");
    vj::FpDb db;
    if (!db.open(p)) return dupString("[]");
    const auto songs = db.listSongs();
    db.close();
    std::string o = "[";
    int n = 0;
    for (const auto& s : songs) {
        if (limit > 0 && n >= limit) break;
        if (n++) o += ",";
        o += "{\"songId\":" + jint(s.songId);
        o += ",\"songName\":" + jstr(s.songName);
        o += ",\"filePath\":" + jstr(s.filePath);
        o += ",\"totalHashes\":" + jint(s.totalHashes);
        o += "}";
    }
    o += "]";
    return dupString(o);
}

int vj_engine_db_clear(VjEngine* e, const char* db_path) {
    if (!e) return 0;
    if (e->indexBusy.load(std::memory_order_acquire)) return 0;
    if (e->indexThread.joinable()) e->indexThread.join();
    const std::string p = resolveDbPath(e, db_path);
    if (p.empty()) return 0;
    std::error_code ec;
    const bool exists = fs::exists(vj::pathutil::fromUtf8(p), ec);
    if (exists) {
        vj::FpDb db;
        if (!db.open(p)) return 0;
        db.clear();
        db.close();
    }
    {
        std::lock_guard<std::mutex> lk(e->indexMtx);
        e->hasIndexResult = false;
        e->resOk = e->resSkipped = e->resFailed = 0;
        e->resCancelled = false;
        e->indexDone = 0;
        e->indexTotal = 0;
        e->indexInfo.clear();
        e->indexError.clear();
        e->indexCancelRequested = false;
        e->lastDbPath = p;
        e->cachedSongCount = exists ? 0 : -1;
    }
    e->logLine("[db] cleared " + p);
    return 1;
}

// ---- session ---------------------------------------------------------------

int vj_engine_session_start(VjEngine* e, const char* db_path, const char* device_id) {
    return vj_engine_session_start_ex(e, db_path, device_id, VJ_ENGINE_SESSION_CAPTURE);
}

int vj_engine_session_start_ex(VjEngine* e, const char* db_path,
                               const char* device_id, int flags) {
    if (!e) return 0;
    if ((flags & ~VJ_ENGINE_SESSION_INJECT_ONLY) != 0) return 0;
    bool expected = false;
    if (!e->sessionRunning.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel))
        return 0;
    if (e->sessionThread.joinable()) e->sessionThread.join();

    e->sessionStop.store(false, std::memory_order_release);
    const std::string db =
        (db_path && *db_path) ? std::string(db_path) : e->dbPath;
    const std::string dev = device_id ? std::string(device_id) : std::string();
    {
        std::lock_guard<std::mutex> lk(e->snapMtx);
        e->snap = SessionSnap{};
        e->snap.running = true;
        e->snap.injectOnly = (flags & VJ_ENGINE_SESSION_INJECT_ONLY) != 0;
        e->snap.deviceId = dev;
    }
    try {
        e->sessionThread = std::thread([e, db, dev, flags] {
            try {
                e->runSession(db, dev, flags);
            } catch (const std::exception& ex) {
                e->logLine(std::string("ERROR: session worker crashed: ") + ex.what());
                e->sessionRunning.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> lk(e->snapMtx);
                e->snap.running = false;
                e->snap.captureActive = false;
                e->snap.error = std::string("session worker failed: ") + ex.what();
            } catch (...) {
                e->logLine("ERROR: session worker crashed: unknown error");
                e->sessionRunning.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> lk(e->snapMtx);
                e->snap.running = false;
                e->snap.captureActive = false;
                e->snap.error = "session worker failed: unknown error";
            }
        });
    } catch (...) {
        e->sessionRunning.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(e->snapMtx);
        e->snap.running = false;
        e->snap.error = "cannot create session worker thread";
        return 0;
    }
    return 1;
}

int vj_engine_session_stop(VjEngine* e) {
    if (!e) return 1;
    e->sessionStop.store(true, std::memory_order_release);
    if (e->sessionThread.joinable()) e->sessionThread.join();
    e->sessionRunning.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(e->snapMtx);
        e->snap.running = false;
        e->snap.captureActive = false;
    }
    {
        std::lock_guard<std::mutex> lk(e->injectMtx);
        e->injectRing.reset();
        e->injectResamplerRate = 0;
    }
    return 1;
}

int vj_engine_session_running(VjEngine* e) {
    return (e && e->sessionRunning.load(std::memory_order_acquire)) ? 1 : 0;
}

char* vj_engine_viz_snapshot_json(VjEngine* e) {
    if (!e) return dupString("{}");
    SessionSnap s;
    {
        std::lock_guard<std::mutex> lk(e->snapMtx);
        s = e->snap;
    }
    std::string o;
    o.reserve(2048);
    o += "{";
    o += "\"running\":" + jbool(s.running);
    o += ",\"status\":" + jstr(s.status);
    o += ",\"captureActive\":" + jbool(s.captureActive);
    o += ",\"injectOnly\":" + jbool(s.injectOnly);
    o += ",\"error\":" + jstr(s.error);
    o += ",\"peak\":" + jnum(s.peak, 4);
    o += ",\"samplePeak\":" + jnum(s.samplePeak, 4);
    o += ",\"beat\":" + jnum(s.beat, 4);
    o += ",\"onset\":" + jbool(s.onset);
    o += ",\"bins\":[";
    for (int i = 0; i < kOutBins; ++i) {
        if (i) o += ",";
        o += jnum(s.bins[i], 4);
    }
    o += "]";
    o += ",\"hasTrack\":" + jbool(s.hasTrack);
    o += ",\"title\":" + jstr(s.title);
    o += ",\"artist\":" + jstr(s.artist);
    o += ",\"album\":" + jstr(s.album);
    o += ",\"coverPath\":" + jstr(s.coverPath);
    o += ",\"trackId\":" + jint(s.trackId);
    o += ",\"songName\":" + jstr(s.songName);
    o += ",\"key\":" + jstr(s.key);
    o += ",\"trackSource\":" + jstr(s.trackSource);
    o += ",\"conf\":" + jnum(s.conf, 4);
    o += ",\"event\":" + jstr(s.event);
    o += ",\"votes\":" + jint(s.votes);
    o += ",\"offsetSec\":" + jnum(s.offsetSec, 3);
    o += ",\"localAgc\":" + jbool(s.localAgc);
    o += ",\"refActive\":" + jbool(s.refActive);
    o += ",\"reference\":{";
    o += "\"active\":" + jbool(s.refActive);
    o += ",\"low\":" + jnum(s.refLow, 4);
    o += ",\"mid\":" + jnum(s.refMid, 4);
    o += ",\"high\":" + jnum(s.refHigh, 4);
    o += ",\"sig\":" + jstr(s.refSig);
    o += "}";
    o += ",\"candidate\":{";
    o += "\"songId\":" + jint(s.candidate.songId);
    o += ",\"songName\":" + jstr(s.candidate.songName);
    o += ",\"votes\":" + jint(s.candidate.votes);
    o += ",\"bars\":" + jint(s.candidate.bars);
    o += "}";
    o += ",\"battery\":{";
    o += "\"curId\":" + jint(s.battery.curId);
    o += ",\"curBar\":" + jint(s.battery.curBar);
    o += ",\"candId\":" + jint(s.battery.candId);
    o += ",\"candBar\":" + jint(s.battery.candBar);
    o += ",\"ev\":" + jint(s.battery.ev);
    o += ",\"conf\":" + jnum(s.battery.conf, 4);
    o += "}";
    o += ",\"dbLoaded\":" + jbool(s.dbLoaded);
    o += ",\"songCount\":" + jint(s.songCount);
    o += ",\"deviceId\":" + jstr(s.deviceId);
    o += ",\"deviceName\":" + jstr(s.deviceName);
    o += ",\"sampleRate\":" + jint(s.sampleRate);
    o += ",\"ticks\":" + jint((long long)s.ticks);
    o += ",\"matchTicks\":" + jint((long long)s.matchTicks);
    o += ",\"sessionSec\":" + jnum(s.sessionSec, 2);
    o += ",\"captureBlocks\":" + jint((long long)s.captureBlocks);
    o += ",\"injectedSamples\":" + jint((long long)s.injectedSamples);
    o += "}";
    return dupString(o);
}

// ---- PCM injection ---------------------------------------------------------

namespace {

size_t injectPcmImpl(VjEngine* e, const float* f32, const int16_t* s16,
                     size_t frames, int channels, int sample_rate) {
    if (!e || frames == 0 || channels <= 0 || channels > 64 ||
        sample_rate <= 0 || sample_rate > 384000)
        return 0;
    if (!f32 && !s16) return 0;

    std::lock_guard<std::mutex> lk(e->injectMtx);
    if (!e->injectRing) return 0;

    std::vector<float> mono(frames);
    const float invCh = 1.f / (float)channels;
    for (size_t i = 0; i < frames; ++i) {
        float acc = 0.f;
        const size_t base = i * (size_t)channels;
        if (f32) {
            for (int c = 0; c < channels; ++c) acc += f32[base + (size_t)c];
        } else {
            for (int c = 0; c < channels; ++c)
                acc += (float)s16[base + (size_t)c] / 32768.f;
        }
        mono[i] = acc * invCh;
    }

    std::vector<float> out;
    if (sample_rate != fp_params::SAMPLE_RATE) {
        if (e->injectResamplerRate != sample_rate) {
            e->injectResampler.reset(sample_rate);
            e->injectResamplerRate = sample_rate;
        }
        out.reserve((size_t)((double)frames * fp_params::SAMPLE_RATE /
                             (double)sample_rate) + 8);
        e->injectResampler.process(mono.data(), mono.size(), out);
    } else {
        out.swap(mono);
    }
    if (!out.empty()) e->injectRing->write(out.data(), out.size());

    e->injectedSamples.fetch_add((uint64_t)frames, std::memory_order_relaxed);
    e->audioWriteCount.fetch_add(1, std::memory_order_relaxed);
    return frames;
}

} // namespace

size_t vj_engine_inject_pcm_f32(VjEngine* e, const float* interleaved,
                                size_t frames, int channels, int sample_rate) {
    try {
        return injectPcmImpl(e, interleaved, nullptr, frames, channels, sample_rate);
    } catch (...) {
        return 0;
    }
}

size_t vj_engine_inject_pcm_s16(VjEngine* e, const int16_t* interleaved,
                                size_t frames, int channels, int sample_rate) {
    try {
        return injectPcmImpl(e, nullptr, interleaved, frames, channels, sample_rate);
    } catch (...) {
        return 0;
    }
}

int vj_engine_session_reset_audio(VjEngine* e) {
    if (!e) return 0;
    std::lock_guard<std::mutex> lk(e->injectMtx);
    if (!e->injectRing) return 0;
    e->injectRing->clear();
    e->injectResamplerRate = 0;
    e->resetAudioFlag.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// ---- ProDJ Link metadata fallback -----------------------------------------

int vj_engine_set_link_fallback(VjEngine* e, const char* title, const char* artist,
                                const char* album, const char* cover_path,
                                const char* key) {
    if (!e) return 0;
    const std::string t = trimAscii(title ? title : "");
    const std::string ar = trimAscii(artist ? artist : "");
    const std::string al = trimAscii(album ? album : "");
    const std::string cp = cover_path ? cover_path : "";
    const std::string k = key ? key : "";
    // Windows setLinkFallback: clears the audio-hold and paused flags first.
    e->linkAudioHold.store(false, std::memory_order_release);
    e->linkPaused.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(e->linkMtx);
    if (t.empty()) {
        e->linkFallback = VjEngine::LinkFallback{};
        return 1;
    }
    e->linkFallback.valid = true;
    e->linkFallback.title = t;
    e->linkFallback.artist = ar;
    e->linkFallback.album = al;
    e->linkFallback.coverPath = cp;
    e->linkFallback.key = k;
    return 1;
}

int vj_engine_clear_link_fallback(VjEngine* e, int allow_audio_hold) {
    if (!e) return 0;
    // Windows clearLinkFallback: hold flag = allowAudioHold, paused = false.
    e->linkAudioHold.store(allow_audio_hold != 0, std::memory_order_release);
    e->linkPaused.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(e->linkMtx);
    e->linkFallback = VjEngine::LinkFallback{};
    return 1;
}

int vj_engine_set_link_paused(VjEngine* e, int paused) {
    if (!e) return 0;
    e->linkPaused.store(paused != 0, std::memory_order_release);
    return 1;
}

// ---- lightweight realtime level read ---------------------------------------

int vj_engine_read_level(VjEngine* e, float* out_bins, int bin_capacity,
                         float* out_peak) {
    if (!e || !e->sessionRunning.load(std::memory_order_acquire)) {
        if (out_peak) *out_peak = 0.f;
        if (out_bins && bin_capacity > 0) {
            const int n = std::min(bin_capacity, VIZ_SPECTRUM_BINS);
            for (int i = 0; i < n; ++i) out_bins[i] = 0.f;
        }
        return 0;
    }
    float peak = 0.f;
    float bins[VIZ_SPECTRUM_BINS];
    {
        std::lock_guard<std::mutex> lk(e->snapMtx);
        peak = e->snap.peak;
        std::memcpy(bins, e->snap.displayBins, sizeof(float) * VIZ_SPECTRUM_BINS);
    }
    if (out_peak) *out_peak = peak;
    if (out_bins && bin_capacity > 0) {
        const int n = std::min(bin_capacity, VIZ_SPECTRUM_BINS);
        std::memcpy(out_bins, bins, sizeof(float) * (size_t)n);
    }
    return 1;
}

// ---- reference-waveform test override --------------------------------------

int vj_engine_test_set_reference(VjEngine* e, int active,
                                 float low, float mid, float high,
                                 const char* sig) {
    if (!e) return 0;
    std::lock_guard<std::mutex> lk(e->refMtx);
    e->testRefActive = active != 0;
    e->testRefLow = low;
    e->testRefMid = mid;
    e->testRefHigh = high;
    e->testRefSig = sig ? sig : "";
    return 1;
}

// ---- logs ------------------------------------------------------------------

char* vj_engine_drain_logs_json(VjEngine* e) {
    if (!e) return dupString("[]");
    std::deque<std::string> take;
    {
        std::lock_guard<std::mutex> lk(e->logMtx);
        take.swap(e->logQueue);
    }
    std::string o = "[";
    bool first = true;
    for (const auto& l : take) {
        if (!first) o += ",";
        first = false;
        o += jstr(l);
    }
    o += "]";
    return dupString(o);
}

} // extern "C"
