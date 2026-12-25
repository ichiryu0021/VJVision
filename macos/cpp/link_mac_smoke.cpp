// link_mac_smoke.cpp — Swift-free CLI self-test for the VJVision macOS ProDJ
// Link service (vj_link_* C API).  Prints the snapshot timeline, measures the
// empty-LAN fast-fail latency and the listening-state publish cadence, and can
// dump the final full JSON snapshot for inspection.
//
// Build: macos/scripts/build_beatlink_macos.sh  → macos/build/beatlink-macos/bin/link_smoke
// Run:   macos/build/beatlink-macos/bin/link_smoke --seconds 8 --json-out /tmp/link.json
//        macos/build/beatlink-macos/bin/link_smoke --seconds 6 --fault-inject no-devices --expect-error
//        macos/build/beatlink-macos/bin/link_smoke --warm-cycle --warmup-ms 2000 --seconds 8
//
// Exit codes: 0 success | 1 usage/internal | 2 error snapshot | 3 timeout
//             (with --expect-error: 0 when the ~3 s fast-fail error arrives,
//              3 when it does not)

#include "link_mac.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <execinfo.h>
#include <cstring>
#include <string>
#include <thread>

namespace {

// If any thread calls std::terminate (e.g. a joinable std::thread destructor),
// print a symbolised backtrace instead of a bare "libc++abi: terminating".
void terminateWithBacktrace() {
    void* frames[96];
    const int n = backtrace(frames, 96);
    std::fprintf(stderr, "link_smoke: std::terminate called — backtrace (%d frames):\n", n);
    backtrace_symbols_fd(frames, n, 2);
    std::fflush(stderr);
    std::abort();
}

}  // namespace

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Tiny JSON scanner: value start for a top-level or nested key, and the raw
// value slice.  This is only a smoke-test helper, not a general JSON parser.
size_t findKey(const std::string& json, const std::string& key, size_t from = 0) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = from;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        size_t i = pos + needle.size();
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\n')) ++i;
        if (i < json.size() && json[i] == ':') {
            i += 1;
            while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\n')) ++i;
            return i;
        }
        pos += needle.size();
    }
    return std::string::npos;
}

std::string rawValue(const std::string& json, const std::string& key, size_t from = 0) {
    const size_t i = findKey(json, key, from);
    if (i == std::string::npos) return std::string();
    if (json[i] == '"') {
        size_t j = i + 1;
        bool esc = false;
        for (; j < json.size(); ++j) {
            if (esc) {
                esc = false;
                continue;
            }
            if (json[j] == '\\') {
                esc = true;
                continue;
            }
            if (json[j] == '"') break;
        }
        return json.substr(i + 1, (j > i + 1 ? j - i - 1 : 0));
    }
    size_t j = i;
    while (j < json.size() && json[j] != ',' && json[j] != '}' && json[j] != ']') ++j;
    return json.substr(i, j - i);
}

std::string unescapeBasic(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char c = s[++i];
            if (c == 'n') out.push_back('\n');
            else if (c == 't') out.push_back('\t');
            else if (c == 'r') out.push_back('\r');
            else out.push_back(c);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string truncate(const std::string& s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "…";
}

// Extract the six player objects from the "players" array.
std::string playersSlice(const std::string& json) {
    const size_t i = findKey(json, "players");
    if (i == std::string::npos || i >= json.size() || json[i] != '[') return std::string();
    size_t j = i + 1;
    int depth = 1;
    bool inStr = false;
    bool esc = false;
    for (; j < json.size(); ++j) {
        const char c = json[j];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') inStr = true;
        else if (c == '[') ++depth;
        else if (c == ']') {
            --depth;
            if (depth == 0) break;
        }
    }
    return json.substr(i, j < json.size() ? j - i + 1 : std::string::npos);
}

int countOnline(const std::string& json) {
    const std::string arr = playersSlice(json);
    int online = 0;
    size_t p = 0;
    while ((p = arr.find("\"online\":true", p)) != std::string::npos) {
        ++online;
        p += 14;
    }
    return online;
}

void printPlayers(const std::string& json) {
    const std::string arr = playersSlice(json);
    if (arr.empty()) {
        std::printf("players=<missing>");
        return;
    }
    size_t pos = 1;  // skip '['
    int onlineCount = 0;
    for (int n = 1; n <= 6; ++n) {
        if (pos >= arr.size()) break;
        while (pos < arr.size() && (arr[pos] == ',' || arr[pos] == ' ' || arr[pos] == '\n')) ++pos;
        if (pos >= arr.size() || arr[pos] != '{') break;
        size_t end = pos;
        int depth = 0;
        bool inStr = false, esc = false;
        for (; end < arr.size(); ++end) {
            const char c = arr[end];
            if (inStr) {
                if (esc) esc = false;
                else if (c == '\\') esc = true;
                else if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') inStr = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0) {
                    ++end;
                    break;
                }
            }
        }
        const std::string obj = arr.substr(pos, end - pos);
        pos = end;
        if (rawValue(obj, "online") != "true") continue;
        ++onlineCount;
        const std::string num = rawValue(obj, "number");
        const std::string state = unescapeBasic(rawValue(obj, "state"));
        const std::string title = unescapeBasic(rawValue(obj, "title"));
        const std::string artist = unescapeBasic(rawValue(obj, "artist"));
        const std::string bpm = rawValue(obj, "bpm");
        const std::string eff = rawValue(obj, "effectiveBpm");
        const std::string pitchText = unescapeBasic(rawValue(obj, "pitchText"));
        const std::string trackId = rawValue(obj, "trackId");
        const std::string source = unescapeBasic(rawValue(obj, "source"));
        const std::string played = rawValue(obj, "timePlayedMs");
        const std::string duration = rawValue(obj, "durationMs");
        const std::string art = unescapeBasic(rawValue(obj, "artDataUrl"));
        std::string artInfo = "none";
        if (!art.empty()) {
            const size_t comma = art.find(',');
            artInfo = "yes[" + (comma == std::string::npos ? std::string("?") : art.substr(0, comma)) +
                      " +" + std::to_string(art.size() > comma ? art.size() - comma - 1 : 0) + "b]";
        }
        std::printf(" P%s %s \"%s\" / \"%s\" bpm=%s eff=%s pitch=%s id=%s src=%s %s/%sms art=%s",
                    num.c_str(), state.c_str(), truncate(title, 46).c_str(),
                    truncate(artist, 32).c_str(), bpm.c_str(), eff.c_str(),
                    pitchText.c_str(), trackId.c_str(), source.c_str(),
                    played.c_str(), duration.c_str(), artInfo.c_str());
    }
    if (onlineCount == 0) std::printf(" online=none");
}

struct Options {
    double seconds = 6.0;
    int pollMs = 100;
    std::string name = "VJVision";
    int number = 0;
    std::string faultInject;
    std::string jsonOut;
    bool expectError = false;
    bool dumpJson = false;
    bool showAll = false;
    // Warm-worker test (Windows master 5197ca2 warmUp / keep-warm parity).
    double warmupMs = 0.0;        // normal mode: vj_link_warmup + wait before start
    bool warmCycle = false;       // dedicated warm-cycle self-test, see runWarmCycle()
    int warmRestartDelayMs = 600; // gap between explicit stop and warm restart
};

void usage(const char* argv0) {
    std::printf(
        "usage: %s [--seconds N] [--poll-ms MS] [--name NAME] [--number N]\n"
        "          [--fault-inject no-devices] [--expect-error] [--json-out PATH]\n"
        "          [--dump-json] [--all] [--warmup-ms MS] [--warm-cycle]\n"
        "          [--warm-restart-delay-ms MS]\n"
        "\n"
        "  --seconds N        how long to observe / per-phase listen timeout (default 6)\n"
        "  --poll-ms MS       snapshot poll interval (default 100)\n"
        "  --name NAME        virtual CDJ device name (default VJVision)\n"
        "  --number N         preferred virtual CDJ number (0 = auto 4-or-6)\n"
        "  --fault-inject X   test hook: 'no-devices' forces the empty-LAN fast-fail path\n"
        "  --expect-error     exit 0 if an error snapshot arrives (fast-fail test)\n"
        "  --json-out PATH    write the final full snapshot JSON to PATH\n"
        "  --dump-json        print the final full snapshot JSON to stdout\n"
        "  --all              print a line for every poll, not just when seq changes\n"
        "  --warmup-ms MS     normal mode: call vj_link_warmup() and wait MS before start\n"
        "  --warm-cycle       run the warm-worker self-test: warmup -> start -> listening ->\n"
        "                     LINK-off/on while warm (no restart) -> stop (warm kept) ->\n"
        "                     warm restart -> destroy; exit 0 only if all checks pass\n"
        "  --warm-restart-delay-ms MS  gap between stop and warm restart (default 600)\n",
        argv0);
}

}  // namespace

// ── Warm-cycle self-test (Windows master 5197ca2 warmUp / keep-warm parity) ──
// Exercises the AppModel wiring end to end:
//   create -> vj_link_warmup (passive) -> vj_link_start (warm worker) ->
//   listening -> "LINK off/on" without stop (worker stays warm, no restart) ->
//   explicit vj_link_stop (worker joins, warm listeners kept) ->
//   warm restart (no LAN re-discovery) -> vj_link_stop -> vj_link_destroy.
// Exit 0 only when every check passes.  Two short VirtualCdj claims at most.
int runWarmCycle(const Options& opt);

int runWarmCycle(const Options& opt) {
    const double warmupMs = opt.warmupMs > 0.0 ? opt.warmupMs : 1500.0;
    std::printf("link_smoke --warm-cycle: name=\"%s\" preferredNumber=%d seconds=%.1f warmupMs=%.0f restartDelayMs=%d\n",
                opt.name.c_str(), opt.number, opt.seconds, warmupMs, opt.warmRestartDelayMs);
    std::fflush(stdout);

    VJLinkService* svc = vj_link_create();
    if (!svc) {
        std::fprintf(stderr, "link_smoke: vj_link_create failed\n");
        return 1;
    }
    bool ok = true;

    auto snap = [&]() -> std::string {
        char* s = vj_link_snapshot(svc);
        std::string j = s ? s : "";
        vj_link_free_string(s);
        return j;
    };
    auto flagLine = [&](const char* tag, double ms) {
        std::printf("[%s] t=%.0fms running=%d warm=%d available=%d\n", tag, ms,
                    vj_link_running(svc) ? 1 : 0, vj_link_warm(svc) ? 1 : 0,
                    vj_link_available(svc) ? 1 : 0);
        std::fflush(stdout);
    };
    // Poll until listening (or error / timeout).  Prints snapshot changes.
    auto waitListening = [&](const char* tag, double timeoutMs, long long& lastSeq,
                             double& listenAtMs, std::string& lastJson) -> bool {
        const Clock::time_point start = Clock::now();
        listenAtMs = -1.0;
        while (std::chrono::duration<double, std::milli>(Clock::now() - start).count() < timeoutMs) {
            lastJson = snap();
            const long long seq = std::atoll(rawValue(lastJson, "seq").c_str());
            if (seq != lastSeq) {
                lastSeq = seq;
                const double t = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                std::printf("[%s %7.1fms] seq=%lld enabled=%s listening=%s node=%s error=\"%s\"",
                            tag, t, seq, rawValue(lastJson, "enabled").c_str(),
                            rawValue(lastJson, "listening").c_str(),
                            rawValue(lastJson, "node").c_str(),
                            truncate(unescapeBasic(rawValue(lastJson, "error")), 60).c_str());
                if (rawValue(lastJson, "listening") == "true") printPlayers(lastJson);
                std::printf("\n");
                std::fflush(stdout);
            }
            if (rawValue(lastJson, "listening") == "true") {
                listenAtMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                return true;
            }
            if (!rawValue(lastJson, "error").empty()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(opt.pollMs));
        }
        return false;
    };

    const Clock::time_point t0 = Clock::now();

    // 1) Passive warm-up: only DeviceFinder + ConnectionManager.  No worker yet.
    vj_link_warmup(svc);
    std::printf("[warmup] vj_link_warmup() called: warm=%d running=%d available=%d\n",
                vj_link_warm(svc) ? 1 : 0, vj_link_running(svc) ? 1 : 0, vj_link_available(svc) ? 1 : 0);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(warmupMs)));
    flagLine("warmup after wait", msSince(t0));
    {
        const std::string j = snap();
        std::printf("[warmup] snapshot: seq=%s enabled=%s listening=%s (must stay stopped: passive only)\n",
                    rawValue(j, "seq").c_str(), rawValue(j, "enabled").c_str(),
                    rawValue(j, "listening").c_str());
        if (vj_link_running(svc) || vj_link_available(svc) || rawValue(j, "listening") == "true" ||
            rawValue(j, "enabled") == "true") {
            ok = false;
            std::printf("[warmup] CHECK FAILED: passive warmup must not start a worker\n");
        }
        if (!vj_link_warm(svc)) {
            ok = false;
            std::printf("[warmup] CHECK FAILED: vj_link_warm() should be true\n");
        }
    }

    // 2) Warm start: DeviceFinder already has the devices, so only the claim
    //    staircase remains (~1.5 s at 120 ms spacing).
    const Clock::time_point ts = Clock::now();
    const bool started = vj_link_start(svc, opt.name.c_str(), opt.number);
    const double startCallMs = std::chrono::duration<double, std::milli>(Clock::now() - ts).count();
    std::printf("[start] vj_link_start=%d returned in %.2f ms (non-blocking); running=%d warm=%d available=%d\n",
                started ? 1 : 0, startCallMs, vj_link_running(svc) ? 1 : 0, vj_link_warm(svc) ? 1 : 0,
                vj_link_available(svc) ? 1 : 0);
    std::fflush(stdout);
    long long lastSeq = -1;
    double listenAtMs = -1.0;
    std::string lastJson;
    const bool listening = waitListening("warm-start", opt.seconds * 1000.0, lastSeq, listenAtMs, lastJson);
    if (!started || !listening) {
        std::printf("== warm-cycle: FAIL (warm start did not reach listening: %s)\n",
                    truncate(unescapeBasic(rawValue(lastJson, "error")), 120).c_str());
        vj_link_stop(svc);
        vj_link_destroy(svc);
        return 2;
    }
    std::printf("[listening] warm start reached listening in %.0f ms; available=%d running=%d warm=%d online=%d\n",
                listenAtMs, vj_link_available(svc) ? 1 : 0, vj_link_running(svc) ? 1 : 0,
                vj_link_warm(svc) ? 1 : 0, countOnline(lastJson));
    if (!vj_link_available(svc) || !vj_link_running(svc) || !vj_link_warm(svc)) ok = false;

    // 3) LINK toggle OFF then ON the AppModel way: worker is NOT stopped, so
    //    VirtualCdj stays joined and snapshots keep publishing.
    const long long seqBefore = std::atoll(rawValue(lastJson, "seq").c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    const std::string jWarm = snap();
    const long long seqAfter = std::atoll(rawValue(jWarm, "seq").c_str());
    std::printf("[toggle off/on warm] hidden for 1000 ms, worker untouched: listening=%s seq %lld→%lld running=%d available=%d\n",
                rawValue(jWarm, "listening").c_str(), seqBefore, seqAfter,
                vj_link_running(svc) ? 1 : 0, vj_link_available(svc) ? 1 : 0);
    if (rawValue(jWarm, "listening") != "true" || seqAfter <= seqBefore || !vj_link_available(svc)) ok = false;
    const Clock::time_point ti = Clock::now();
    const bool idem = vj_link_start(svc, opt.name.c_str(), opt.number);
    const double idemMs = std::chrono::duration<double, std::milli>(Clock::now() - ti).count();
    const std::string jIdem = snap();
    std::printf("[toggle ON adopt] vj_link_start again → %d in %.3f ms (idempotent, no VirtualCdj restart): listening=%s available=%d\n",
                idem ? 1 : 0, idemMs, rawValue(jIdem, "listening").c_str(),
                vj_link_available(svc) ? 1 : 0);
    if (!idem || rawValue(jIdem, "listening") != "true" || !vj_link_available(svc) || idemMs > 100.0) ok = false;

    if (!opt.jsonOut.empty()) {
        std::FILE* f = std::fopen(opt.jsonOut.c_str(), "wb");
        if (f) {
            std::fwrite(jIdem.data(), 1, jIdem.size(), f);
            std::fputc('\n', f);
            std::fclose(f);
            std::printf("== full snapshot JSON (%zu bytes) written to %s\n", jIdem.size(), opt.jsonOut.c_str());
        }
    }

    // 4) Explicit stop: worker joins, warm listeners stay up.
    const Clock::time_point tstop = Clock::now();
    vj_link_stop(svc);
    const double stopMs = std::chrono::duration<double, std::milli>(Clock::now() - tstop).count();
    const std::string jStopped = snap();
    std::printf("[stop] join=%.0f ms; running=%d available=%d warm=%d snapshot enabled=%s listening=%s error.empty=%d\n",
                stopMs, vj_link_running(svc) ? 1 : 0, vj_link_available(svc) ? 1 : 0,
                vj_link_warm(svc) ? 1 : 0, rawValue(jStopped, "enabled").c_str(),
                rawValue(jStopped, "listening").c_str(), rawValue(jStopped, "error").empty() ? 1 : 0);
    if (vj_link_running(svc) || vj_link_available(svc) || !vj_link_warm(svc) ||
        rawValue(jStopped, "enabled") != "false" || rawValue(jStopped, "listening") != "false" ||
        !rawValue(jStopped, "error").empty()) {
        ok = false;
        std::printf("[stop] CHECK FAILED\n");
    }

    // 5) Warm restart after explicit stop: DeviceFinder was kept warm, so this
    //    measures only claim time (no ~3 s discovery / no 15×200 ms probe).
    std::this_thread::sleep_for(std::chrono::milliseconds(opt.warmRestartDelayMs));
    const Clock::time_point t2 = Clock::now();
    const bool started2 = vj_link_start(svc, opt.name.c_str(), opt.number);
    long long lastSeq2 = -1;
    double relistenMs = -1.0;
    std::string lastJson2;
    bool listening2 = false;
    if (started2) listening2 = waitListening("warm-restart", opt.seconds * 1000.0, lastSeq2, relistenMs, lastJson2);
    std::printf("[warm restart] after stop + %d ms gap: vj_link_start=%d listening=%d in %.0f ms; available=%d online=%d\n",
                opt.warmRestartDelayMs, started2 ? 1 : 0, listening2 ? 1 : 0, relistenMs,
                vj_link_available(svc) ? 1 : 0, countOnline(lastJson2));
    if (!started2 || !listening2 || !vj_link_available(svc)) ok = false;

    // 6) Stop + destroy: destroy releases the warm listeners (clean exit).
    const Clock::time_point tstop2 = Clock::now();
    vj_link_stop(svc);
    const double stop2Ms = std::chrono::duration<double, std::milli>(Clock::now() - tstop2).count();
    std::printf("[stop] join=%.0f ms; running=%d available=%d warm=%d\n", stop2Ms,
                vj_link_running(svc) ? 1 : 0, vj_link_available(svc) ? 1 : 0, vj_link_warm(svc) ? 1 : 0);
    vj_link_destroy(svc);
    std::printf("== warm-cycle result: %s (PASS requires: passive warmup stayed stopped, warm start listening, "
                "warm toggle kept seq/listening & idempotent start, stop kept warm, warm restart listening, clean destroy)\n",
                ok ? "PASS" : "FAIL");
    return ok ? 0 : 4;
}

int main(int argc, char** argv) {
    std::set_terminate(terminateWithBacktrace);
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "link_smoke: %s requires a value\n", what);
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--seconds") opt.seconds = std::atof(next("--seconds"));
        else if (a == "--poll-ms") opt.pollMs = std::atoi(next("--poll-ms"));
        else if (a == "--name") opt.name = next("--name");
        else if (a == "--number") opt.number = std::atoi(next("--number"));
        else if (a == "--fault-inject") opt.faultInject = next("--fault-inject");
        else if (a == "--expect-error") opt.expectError = true;
        else if (a == "--json-out") opt.jsonOut = next("--json-out");
        else if (a == "--dump-json") opt.dumpJson = true;
        else if (a == "--all") opt.showAll = true;
        else if (a == "--warmup-ms") opt.warmupMs = std::atof(next("--warmup-ms"));
        else if (a == "--warm-cycle") opt.warmCycle = true;
        else if (a == "--warm-restart-delay-ms") opt.warmRestartDelayMs = std::atoi(next("--warm-restart-delay-ms"));
        else if (a == "--help" || a == "-h") {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "link_smoke: unknown argument: %s\n", a.c_str());
            usage(argv[0]);
            return 1;
        }
    }
    if (opt.seconds <= 0 || opt.pollMs <= 0) {
        std::fprintf(stderr, "link_smoke: --seconds and --poll-ms must be positive\n");
        return 1;
    }
    if (!opt.faultInject.empty()) {
        setenv("VJ_LINK_FAULT_INJECT", opt.faultInject.c_str(), 1);
    }

    if (opt.warmCycle) {
        return runWarmCycle(opt);
    }

    std::printf("link_smoke: name=\"%s\" preferredNumber=%d seconds=%.1f pollMs=%d\n",
                opt.name.c_str(), opt.number, opt.seconds, opt.pollMs);
    std::fflush(stdout);

    VJLinkService* svc = vj_link_create();
    if (!svc) {
        std::fprintf(stderr, "link_smoke: vj_link_create failed\n");
        return 1;
    }

    // Snapshot before start: clean stopped state.
    {
        char* pre = vj_link_snapshot(svc);
        const std::string preStr = pre ? pre : "";
        std::printf("[  pre-start] seq=%s enabled=%s listening=%s running=%s\n",
                    rawValue(preStr, "seq").c_str(),
                    rawValue(preStr, "enabled").c_str(),
                    rawValue(preStr, "listening").c_str(),
                    vj_link_running(svc) ? "true" : "false");
        vj_link_free_string(pre);
    }

    if (opt.warmupMs > 0.0) {
        vj_link_warmup(svc);
        std::printf("[  warmup ] vj_link_warmup() called: warm=%d running=%d available=%d; waiting %.0f ms (passive, no packets)\n",
                    vj_link_warm(svc) ? 1 : 0, vj_link_running(svc) ? 1 : 0,
                    vj_link_available(svc) ? 1 : 0, opt.warmupMs);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(opt.warmupMs)));
        std::printf("[  warmup ] after wait: warm=%d running=%d available=%d\n",
                    vj_link_warm(svc) ? 1 : 0, vj_link_running(svc) ? 1 : 0,
                    vj_link_available(svc) ? 1 : 0);
    }

    const Clock::time_point t0 = Clock::now();
    if (!vj_link_start(svc, opt.name.c_str(), opt.number)) {
        std::fprintf(stderr, "link_smoke: vj_link_start returned false\n");
        vj_link_destroy(svc);
        return 1;
    }
    // Snapshot immediately after start (must already report enabled=true / listening=false).
    {
        char* s = vj_link_snapshot(svc);
        const std::string j = s ? s : "";
        std::printf("[%7.1fms] immediate: seq=%s enabled=%s listening=%s running=%s warm=%s available=%s\n",
                    msSince(t0), rawValue(j, "seq").c_str(), rawValue(j, "enabled").c_str(),
                    rawValue(j, "listening").c_str(), vj_link_running(svc) ? "true" : "false",
                    vj_link_warm(svc) ? "true" : "false", vj_link_available(svc) ? "true" : "false");
        std::fflush(stdout);
        vj_link_free_string(s);
    }

    std::string finalJson;
    long long lastSeq = -1;
    int polls = 0;
    int seqChanges = 0;
    bool sawListening = false;
    bool sawError = false;
    double listeningAtMs = -1.0;
    double errorAtMs = -1.0;
    double firstListeningSeqTimeMs = -1.0;
    long long firstListeningSeq = -1;
    long long lastListeningSeq = -1;
    double lastListeningSeqTimeMs = -1.0;
    int maxOnline = 0;

    while (true) {
        const double elapsed = msSince(t0);
        if (elapsed >= opt.seconds * 1000.0) break;

        char* snap = vj_link_snapshot(svc);
        std::string json = snap ? snap : "";
        vj_link_free_string(snap);
        if (json.empty()) {
            std::fprintf(stderr, "link_smoke: vj_link_snapshot returned NULL/empty\n");
            break;
        }
        finalJson = json;
        ++polls;
        const long long seq = std::atoll(rawValue(json, "seq").c_str());
        const std::string enabled = rawValue(json, "enabled");
        const std::string listening = rawValue(json, "listening");
        const std::string error = unescapeBasic(rawValue(json, "error"));
        const std::string node = rawValue(json, "node");

        if (seq != lastSeq) {
            lastSeq = seq;
            ++seqChanges;
            const double t = msSince(t0);
            if (listening == "true") {
                if (!sawListening) {
                    sawListening = true;
                    listeningAtMs = t;
                }
                if (firstListeningSeq < 0) {
                    firstListeningSeq = seq;
                    firstListeningSeqTimeMs = t;
                }
                lastListeningSeq = seq;
                lastListeningSeqTimeMs = t;
            }
            if (!error.empty() && !sawError) {
                sawError = true;
                errorAtMs = t;
            }
            std::printf("[%7.1fms] seq=%lld enabled=%s listening=%s node=%s error=\"%s\"",
                        t, seq, enabled.c_str(), listening.c_str(), node.c_str(),
                        truncate(error, 80).c_str());
            if (listening == "true") printPlayers(json);
            std::printf("\n");
            std::fflush(stdout);
            if (listening == "true") {
                const int online = countOnline(json);
                if (online > maxOnline) maxOnline = online;
            }
        } else if (opt.showAll) {
            std::printf("[%7.1fms] (unchanged) seq=%lld listening=%s\n", msSince(t0), seq,
                        listening.c_str());
            std::fflush(stdout);
        }

        if (sawError) break;  // terminal error snapshot: worker has exited
        std::this_thread::sleep_for(std::chrono::milliseconds(opt.pollMs));
    }

    const bool runningAfter = vj_link_running(svc);
    // Grab one last snapshot (after a small grace period when an error ended the loop).
    if (sawError) {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        char* s = vj_link_snapshot(svc);
        if (s) {
            finalJson = s;
            vj_link_free_string(s);
        }
    }

    // Clean stop (idempotent) and verify the stopped snapshot.
    const Clock::time_point stopStart = Clock::now();
    vj_link_stop(svc);
    const double stopJoinMs = std::chrono::duration<double, std::milli>(Clock::now() - stopStart).count();
    {
        char* s = vj_link_snapshot(svc);
        const std::string stopped = s ? s : "";
        std::printf("[   stop  ] join=%.1fms running=%s seq=%s enabled=%s listening=%s error=\"%s\"\n",
                    stopJoinMs, vj_link_running(svc) ? "true" : "false",
                    rawValue(stopped, "seq").c_str(), rawValue(stopped, "enabled").c_str(),
                    rawValue(stopped, "listening").c_str(),
                    truncate(unescapeBasic(rawValue(stopped, "error")), 80).c_str());
        if (!opt.jsonOut.empty() && finalJson.empty()) finalJson = stopped;
        vj_link_free_string(s);
    }

    if (!opt.jsonOut.empty()) {
        std::FILE* f = std::fopen(opt.jsonOut.c_str(), "wb");
        if (f) {
            const std::string& toWrite = finalJson;
            std::fwrite(toWrite.data(), 1, toWrite.size(), f);
            std::fputc('\n', f);
            std::fclose(f);
            std::printf("== full snapshot JSON (%zu bytes) written to %s\n", toWrite.size(),
                        opt.jsonOut.c_str());
        } else {
            std::fprintf(stderr, "link_smoke: cannot write %s\n", opt.jsonOut.c_str());
        }
    }
    if (opt.dumpJson && !finalJson.empty()) {
        std::printf("== full snapshot JSON ==\n%s\n", finalJson.c_str());
    }

    std::printf("== result: listening=%s error=\"%s\" online_players=%d polls=%d seq_changes=%d\n",
                sawListening ? "true" : "false",
                sawError ? truncate(unescapeBasic(rawValue(finalJson, "error")), 100).c_str() : "",
                maxOnline, polls, seqChanges);
    if (sawListening) {
        std::printf("== listening after %.0f ms; worker running at loop end=%s\n",
                    listeningAtMs, runningAfter ? "true" : "false");
        if (firstListeningSeq >= 0 && lastListeningSeq > firstListeningSeq &&
            lastListeningSeqTimeMs > firstListeningSeqTimeMs) {
            const double hz = static_cast<double>(lastListeningSeq - firstListeningSeq) * 1000.0 /
                              (lastListeningSeqTimeMs - firstListeningSeqTimeMs);
            std::printf("== publish cadence: seq %lld→%lld over %.0f ms = %.2f Hz (target 4 Hz)\n",
                        firstListeningSeq, lastListeningSeq,
                        lastListeningSeqTimeMs - firstListeningSeqTimeMs, hz);
        }
    }
    if (sawError) {
        std::printf("== fast-fail error after %.0f ms: %s\n", errorAtMs,
                    truncate(unescapeBasic(rawValue(finalJson, "error")), 200).c_str());
        const bool enabledFalse = rawValue(finalJson, "enabled") == "false";
        const bool listeningFalse = rawValue(finalJson, "listening") == "false";
        std::printf("== error snapshot: enabled=%s listening=%s node=\"%s\" online_players=%d\n",
                    enabledFalse ? "false" : "true", listeningFalse ? "false" : "true",
                    rawValue(finalJson, "node").c_str(), countOnline(finalJson));
    }

    vj_link_destroy(svc);

    if (opt.expectError) {
        return sawError ? 0 : 3;
    }
    if (sawError) return 2;
    if (!sawListening) return 3;
    return 0;
}
