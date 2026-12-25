// VJVision 3.0 — macOS audio engine smoke test (no Swift, no Qt, no CMake).
//
// Exercises, end to end, the pure-C API declared in macos/cpp/engine_mac.h:
//
//   1. synthetic WAV generation (mono 44.1k, ID3v2.3 title/artist/album + PNG
//      cover embedded in an `id3 ` RIFF chunk) and reading it back through
//      the shared loadAudioFile()/readAudioTags() path;
//   2. asynchronous library indexing through the C API (vj_engine_index_start)
//      -> poll snapshot -> result {ok,skipped,failed,cancelled}, song count,
//      song list, skip-on-reindex, cancel-with-partial-commit, clear;
//   3. offline index -> query hit through the shared fingerprint code
//      (fingerprintSignal -> FpDb::lookupHashes -> alignMatches);
//   4. SpectrumAnalyzer non-zero 64-bin output + 48-bin snapshot resampling;
//   5. BeatTracker pulse/onset response to a synthetic 128 BPM kick pattern;
//   6. recognition session with PCM injection (no microphone required):
//        A. capture-mode session with an invalid device UID -> graceful
//           "device not found" error, running=true, captureActive=false, and
//           PCM injection STILL produces spectrum/beat/recognition;
//        B. inject-only session -> inject track A -> ChargeBar confirmed,
//           tags + cover cached -> stop injecting -> 10 s silence auto-standby
//           (title preserved, hasTrack=false) -> inject track B -> track
//           switch -> vj_engine_session_reset_audio() -> clean standby ->
//           stop; inject after stop returns 0;
//   7. (when present) the lead's fixtures macos/tests/fixtures/{01,02,query}
//      are indexed through the C API and the 12 s query excerpt is matched
//      against the resulting DB (offline query + injected recognition).
//
// Build & run:  macos/cpp/tests/run_smoke.sh
// Options:      --keep        keep the temp directory (prints its path)
//               --no-fixtures do not look for/build the lead fixtures DB
//               --capture     also try the real default input device (may
//                             show a microphone permission prompt; skipped by
//                             default to keep the test non-interactive)
//               --fixtures <dir>  alternate fixtures directory
//
// Exit code 0 = all checks passed, 1 = at least one failed.

#include "engine_mac.h"

#include "../src/audio/beat_tracker.h"
#include "../src/audio/spectrum.h"
#include "../src/fp/align.h"
#include "../src/fp/fingerprint.h"
#include "../src/fp/fp_db.h"
#include "../src/fp/pipeline.h"
#include "../src/util/audio_file.h"
#include "../src/util/tags.h"
#include "../src/viz/viz_events.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace vj;
static constexpr double kPi = 3.14159265358979323846;

// ===========================================================================
// Tiny strict JSON parser (validates every snapshot the C API returns and
// lets the test read fields without any third-party dependency).
// ===========================================================================

struct JValue {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JValue> arr;
    std::map<std::string, JValue> obj;

    const JValue* find(const std::string& k) const {
        if (type != Object) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    bool has(const std::string& k) const { return find(k) != nullptr; }
    std::string getStr(const std::string& k, const std::string& def = "") const {
        const JValue* v = find(k);
        return (v && v->type == String) ? v->str : def;
    }
    double getNum(const std::string& k, double def = 0.0) const {
        const JValue* v = find(k);
        return (v && v->type == Number) ? v->num : def;
    }
    int getInt(const std::string& k, int def = 0) const {
        const JValue* v = find(k);
        return (v && v->type == Number) ? (int)std::llround(v->num) : def;
    }
    bool getBool(const std::string& k, bool def = false) const {
        const JValue* v = find(k);
        return (v && v->type == Bool) ? v->b : def;
    }
};

class JParser {
public:
    explicit JParser(const std::string& s) : s_(s) {}

    bool parse(JValue& out, std::string& err) {
        skipWs();
        if (!parseValue(out, err)) return false;
        skipWs();
        if (p_ != s_.size()) {
            err = "trailing characters at offset " + std::to_string(p_);
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t p_ = 0;

    void skipWs() {
        while (p_ < s_.size() &&
               (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r'))
            ++p_;
    }
    bool fail(std::string& err, const std::string& what) {
        err = what + " at offset " + std::to_string(p_);
        return false;
    }
    bool parseValue(JValue& out, std::string& err) {
        skipWs();
        if (p_ >= s_.size()) return fail(err, "unexpected end of input");
        const char c = s_[p_];
        if (c == '{') return parseObject(out, err);
        if (c == '[') return parseArray(out, err);
        if (c == '"') {
            out.type = JValue::String;
            return parseString(out.str, err);
        }
        if (c == 't') return literal(out, "true", JValue::Bool, true, err);
        if (c == 'f') return literal(out, "false", JValue::Bool, false, err);
        if (c == 'n') return literal(out, "null", JValue::Null, false, err);
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out, err);
        return fail(err, std::string("unexpected character '") + c + "'");
    }
    bool literal(JValue& out, const char* lit, JValue::Type t, bool bv, std::string& err) {
        const size_t n = std::strlen(lit);
        if (s_.compare(p_, n, lit) != 0) return fail(err, std::string("bad literal, expected ") + lit);
        p_ += n;
        out.type = t;
        out.b = bv;
        return true;
    }
    bool parseNumber(JValue& out, std::string& err) {
        const size_t start = p_;
        if (s_[p_] == '-') ++p_;
        if (p_ >= s_.size() || s_[p_] < '0' || s_[p_] > '9') return fail(err, "bad number");
        if (s_[p_] == '0') {
            ++p_;
        } else {
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        }
        if (p_ < s_.size() && s_[p_] == '.') {
            ++p_;
            if (p_ >= s_.size() || s_[p_] < '0' || s_[p_] > '9') return fail(err, "bad fraction");
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        }
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            ++p_;
            if (p_ < s_.size() && (s_[p_] == '+' || s_[p_] == '-')) ++p_;
            if (p_ >= s_.size() || s_[p_] < '0' || s_[p_] > '9') return fail(err, "bad exponent");
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        }
        const std::string tok = s_.substr(start, p_ - start);
        char* end = nullptr;
        const double v = std::strtod(tok.c_str(), &end);
        if (!end || *end != 0 || !std::isfinite(v)) return fail(err, "bad number token");
        out.type = JValue::Number;
        out.num = v;
        return true;
    }
    static void appendUtf8(std::string& out, unsigned int cp) {
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool readHex4(unsigned int& v, std::string& err) {
        if (p_ + 4 > s_.size()) return fail(err, "short \\u escape");
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[p_ + i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned int)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned int)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (unsigned int)(c - 'A' + 10);
            else return fail(err, "bad hex digit in \\u escape");
        }
        p_ += 4;
        return true;
    }
    bool parseString(std::string& out, std::string& err) {
        if (p_ >= s_.size() || s_[p_] != '"') return fail(err, "expected string");
        ++p_;
        out.clear();
        while (p_ < s_.size()) {
            const unsigned char c = (unsigned char)s_[p_++];
            if (c == '"') return true;
            if (c < 0x20) return fail(err, "raw control character in string");
            if (c != '\\') {
                out.push_back((char)c);
                continue;
            }
            if (p_ >= s_.size()) return fail(err, "unterminated escape");
            const char e = s_[p_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    unsigned int cp = 0;
                    if (!readHex4(cp, err)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (p_ + 2 > s_.size() || s_[p_] != '\\' || s_[p_ + 1] != 'u')
                            return fail(err, "unpaired high surrogate");
                        p_ += 2;
                        unsigned int lo = 0;
                        if (!readHex4(lo, err)) return false;
                        if (lo < 0xDC00 || lo > 0xDFFF) return fail(err, "bad low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail(err, "unpaired low surrogate");
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return fail(err, std::string("bad escape \\") + e);
            }
        }
        return fail(err, "unterminated string");
    }
    bool parseArray(JValue& out, std::string& err) {
        out.type = JValue::Array;
        out.arr.clear();
        ++p_; // '['
        skipWs();
        if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
        while (true) {
            JValue v;
            if (!parseValue(v, err)) return false;
            out.arr.push_back(std::move(v));
            skipWs();
            if (p_ >= s_.size()) return fail(err, "unterminated array");
            if (s_[p_] == ',') { ++p_; continue; }
            if (s_[p_] == ']') { ++p_; return true; }
            return fail(err, "expected ',' or ']' in array");
        }
    }
    bool parseObject(JValue& out, std::string& err) {
        out.type = JValue::Object;
        out.obj.clear();
        ++p_; // '{'
        skipWs();
        if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
        while (true) {
            skipWs();
            std::string key;
            if (!parseString(key, err)) return false;
            skipWs();
            if (p_ >= s_.size() || s_[p_] != ':') return fail(err, "expected ':'");
            ++p_;
            JValue v;
            if (!parseValue(v, err)) return false;
            if (out.obj.count(key)) return fail(err, "duplicate key " + key);
            out.obj.emplace(std::move(key), std::move(v));
            skipWs();
            if (p_ >= s_.size()) return fail(err, "unterminated object");
            if (s_[p_] == ',') { ++p_; continue; }
            if (s_[p_] == '}') { ++p_; return true; }
            return fail(err, "expected ',' or '}' in object");
        }
    }
};

static bool parseJson(const char* text, JValue& out, std::string& err) {
    if (!text) { err = "null pointer"; return false; }
    const std::string doc(text);
    JParser p(doc);
    return p.parse(out, err);
}

// ===========================================================================
// Test harness
// ===========================================================================

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& name, const std::string& detail = "") {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s%s\n", name.c_str(),
                    detail.empty() ? "" : (" — " + detail).c_str());
    } else {
        ++g_fail;
        std::printf("[FAIL] %s%s\n", name.c_str(),
                    detail.empty() ? "" : (" — " + detail).c_str());
    }
    std::fflush(stdout);
}

static void info(const std::string& s) {
    std::printf("[info] %s\n", s.c_str());
    std::fflush(stdout);
}

static void section(const char* title) {
    std::printf("\n=== %s ===\n", title);
    std::fflush(stdout);
}

static double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

static std::string fmtMs(double ms) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.1f ms", ms);
    return b;
}

// ===========================================================================
// Synthetic audio: WAV writer with ID3v2.3 tags + PNG cover, track synth,
// 128 BPM kick pattern for the beat tracker.
// ===========================================================================

static void putU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back((uint8_t)(v & 0xFF));
    b.push_back((uint8_t)((v >> 8) & 0xFF));
}
static void putU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v & 0xFF));
    b.push_back((uint8_t)((v >> 8) & 0xFF));
    b.push_back((uint8_t)((v >> 16) & 0xFF));
    b.push_back((uint8_t)((v >> 24) & 0xFF));
}
static void putBE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)((v >> 24) & 0xFF));
    b.push_back((uint8_t)((v >> 16) & 0xFF));
    b.push_back((uint8_t)((v >> 8) & 0xFF));
    b.push_back((uint8_t)(v & 0xFF));
}

// A tiny 16x16 gradient PNG (valid, 501 bytes) used as embedded cover art.
static const uint8_t kCoverPng[] = {
    0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
    0x00,0x00,0x00,0x10,0x00,0x00,0x00,0x10,0x08,0x02,0x00,0x00,0x00,0x90,0x91,0x68,
    0x36,0x00,0x00,0x01,0xbc,0x49,0x44,0x41,0x54,0x78,0xda,0x15,0xd2,0xa1,0xb1,0x85,
    0x30,0x14,0x04,0xd0,0xdf,0x01,0x1d,0xa0,0x31,0x18,0x74,0x34,0x06,0x83,0x8e,0xc6,
    0x60,0xd0,0xd1,0x31,0x18,0x74,0x34,0x06,0x83,0x3e,0x1a,0x43,0x07,0x74,0x40,0x27,
    0x9f,0x77,0xfd,0x99,0xd9,0xd9,0xbd,0x7f,0x7f,0x8d,0xaa,0x51,0x37,0xda,0x46,0x68,
    0x0c,0x8d,0xd8,0x98,0x1b,0xa9,0xb1,0x36,0x4a,0xe3,0x68,0x68,0xdc,0x8d,0xa7,0xf1,
    0x36,0xfe,0xfe,0x3a,0x55,0xa7,0xee,0xb4,0x9d,0xd0,0x19,0x3a,0xb1,0x33,0x77,0x52,
    0x67,0xed,0x94,0xce,0xd1,0xd1,0xb9,0x3b,0x4f,0xe7,0xed,0x3e,0x10,0x54,0x41,0x1d,
    0xb4,0x41,0x08,0x86,0x20,0x06,0x73,0x90,0x82,0x35,0x28,0xc1,0x11,0x08,0xee,0xe0,
    0x09,0xde,0xf0,0x81,0x5e,0xd5,0xab,0x7b,0x6d,0x2f,0xf4,0x86,0x5e,0xec,0xcd,0xbd,
    0xd4,0x5b,0x7b,0xa5,0x77,0xf4,0xf4,0xee,0xde,0xd3,0x7b,0xfb,0x0f,0x8c,0xaa,0x51,
    0x3d,0x6a,0x47,0x61,0x34,0x8c,0xe2,0x68,0x1e,0xa5,0xd1,0x3a,0x2a,0xa3,0x63,0x64,
    0x74,0x8f,0x9e,0xd1,0x3b,0x7e,0x20,0xaa,0xa2,0x3a,0x6a,0xa3,0x10,0x0d,0x51,0x8c,
    0xe6,0x28,0x45,0x6b,0x54,0xa2,0x23,0x12,0xdd,0xd1,0x13,0xbd,0xf1,0x03,0x93,0x6a,
    0x52,0x4f,0xda,0x49,0x98,0x0c,0x93,0x38,0x99,0x27,0x69,0xb2,0x4e,0xca,0xe4,0x98,
    0x98,0xdc,0x93,0x67,0xf2,0x4e,0x1f,0x58,0x54,0x8b,0x7a,0xd1,0x2e,0xc2,0x62,0x58,
    0xc4,0xc5,0xbc,0x48,0x8b,0x75,0x51,0x16,0xc7,0xc2,0xe2,0x5e,0x3c,0x8b,0x77,0xf9,
    0x40,0x52,0x25,0x75,0xd2,0x26,0x21,0x19,0x92,0x98,0xcc,0x49,0x4a,0xd6,0xa4,0x24,
    0x47,0x22,0xb9,0x93,0x27,0x79,0xd3,0x07,0xb2,0x2a,0xab,0xb3,0x36,0x0b,0xd9,0x90,
    0xc5,0x6c,0xce,0x52,0xb6,0x66,0x25,0x3b,0x32,0xd9,0x9d,0x3d,0xd9,0x9b,0x3f,0xb0,
    0xa9,0x36,0xf5,0xa6,0xdd,0x84,0xcd,0xb0,0x89,0x9b,0x79,0x93,0x36,0xeb,0xa6,0x6c,
    0x8e,0x8d,0xcd,0xbd,0x79,0x36,0xef,0xf6,0x81,0xa2,0x2a,0xea,0xa2,0x2d,0x42,0x31,
    0x14,0xb1,0x98,0x8b,0x54,0xac,0x45,0x29,0x8e,0x42,0x71,0x17,0x4f,0xf1,0x96,0x0f,
    0xec,0xaa,0x5d,0xbd,0x6b,0x77,0x61,0x37,0xec,0xe2,0x6e,0xde,0xa5,0xdd,0xba,0x2b,
    0xbb,0x63,0x67,0x77,0xef,0x9e,0xdd,0xbb,0x7f,0xe0,0x54,0x9d,0xea,0x53,0x7b,0x0a,
    0xa7,0xe1,0x14,0x4f,0xf3,0x29,0x9d,0xd6,0x53,0x39,0x1d,0x27,0xa7,0xfb,0xf4,0x9c,
    0xde,0xf3,0x03,0x54,0xd4,0xb4,0xbf,0x97,0x31,0xfc,0x56,0x32,0xff,0x8a,0xb1,0xfe,
    0xb2,0x38,0xfc,0xee,0xe6,0xe1,0xf5,0x81,0x4b,0x75,0xa9,0x2f,0xed,0x25,0x5c,0x86,
    0x4b,0xbc,0xcc,0x97,0x74,0x59,0x2f,0xe5,0x72,0x5c,0x5c,0xee,0xcb,0x73,0x79,0x2f,
    0xff,0x74,0xbd,0x97,0x90,0x3b,0x18,0xc9,0x1a,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,
    0x44,0xae,0x42,0x60,0x82
};

static std::vector<uint8_t> id3TextFrame(const char* id, const std::string& utf8) {
    std::vector<uint8_t> body;
    body.push_back(0x03); // UTF-8
    body.insert(body.end(), utf8.begin(), utf8.end());
    std::vector<uint8_t> f;
    f.insert(f.end(), id, id + 4);
    putBE32(f, (uint32_t)body.size());
    f.push_back(0);
    f.push_back(0);
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

static std::vector<uint8_t> id3ApicFrame(const uint8_t* png, size_t n) {
    std::vector<uint8_t> body;
    body.push_back(0x03); // UTF-8 description
    const char* mime = "image/png";
    body.insert(body.end(), mime, mime + std::strlen(mime));
    body.push_back(0x00);
    body.push_back(0x03); // front cover
    body.push_back(0x00); // empty description terminator
    body.insert(body.end(), png, png + n);
    std::vector<uint8_t> f;
    const char* id = "APIC";
    f.insert(f.end(), id, id + 4);
    putBE32(f, (uint32_t)body.size());
    f.push_back(0);
    f.push_back(0);
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

static std::vector<uint8_t> makeId3v23(const std::string& title,
                                       const std::string& artist,
                                       const std::string& album,
                                       bool withCover) {
    std::vector<uint8_t> frames;
    auto add = [&](const std::vector<uint8_t>& f) {
        frames.insert(frames.end(), f.begin(), f.end());
    };
    add(id3TextFrame("TIT2", title));
    add(id3TextFrame("TPE1", artist));
    add(id3TextFrame("TALB", album));
    if (withCover) add(id3ApicFrame(kCoverPng, sizeof(kCoverPng)));

    std::vector<uint8_t> tag;
    tag.insert(tag.end(), {'I', 'D', '3'});
    tag.push_back(3); // v2.3
    tag.push_back(0);
    tag.push_back(0);
    const uint32_t sz = (uint32_t)frames.size();
    tag.push_back((uint8_t)((sz >> 21) & 0x7F));
    tag.push_back((uint8_t)((sz >> 14) & 0x7F));
    tag.push_back((uint8_t)((sz >> 7) & 0x7F));
    tag.push_back((uint8_t)(sz & 0x7F));
    tag.insert(tag.end(), frames.begin(), frames.end());
    return tag;
}

// Writes a mono 16-bit WAV.  When `id3` is non-null an `id3 ` chunk is placed
// before `data` so the shared RIFF/ID3 reader finds the tag within its 2 MB
// metadata scan window regardless of audio length.
static bool writeWav(const std::string& path, const std::vector<int16_t>& samples,
                     int rate, const std::vector<uint8_t>* id3) {
    std::vector<uint8_t> b;
    b.insert(b.end(), {'R', 'I', 'F', 'F'});
    const size_t riffSizePos = b.size();
    putU32(b, 0); // patched below
    b.insert(b.end(), {'W', 'A', 'V', 'E'});
    b.insert(b.end(), {'f', 'm', 't', ' '});
    putU32(b, 16);
    putU16(b, 1); // PCM
    putU16(b, 1); // mono
    putU32(b, (uint32_t)rate);
    putU32(b, (uint32_t)(rate * 2));
    putU16(b, 2);
    putU16(b, 16);
    if (id3 && !id3->empty()) {
        b.insert(b.end(), {'i', 'd', '3', ' '});
        putU32(b, (uint32_t)id3->size());
        b.insert(b.end(), id3->begin(), id3->end());
        if (id3->size() & 1) b.push_back(0);
    }
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    putU32(b, (uint32_t)(samples.size() * 2));
    for (int16_t s : samples) putU16(b, (uint16_t)s);
    if (samples.size() & 1) b.push_back(0);
    const uint32_t riffSize = (uint32_t)(b.size() - 8);
    b[riffSizePos + 0] = (uint8_t)(riffSize & 0xFF);
    b[riffSizePos + 1] = (uint8_t)((riffSize >> 8) & 0xFF);
    b[riffSizePos + 2] = (uint8_t)((riffSize >> 16) & 0xFF);
    b[riffSizePos + 3] = (uint8_t)((riffSize >> 24) & 0xFF);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const size_t wrote = std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
    return wrote == b.size();
}

// Deterministic multi-tone/noise burst synthesizer (same idea as the lead's
// generate_fixtures.py: 2-3 separated tones per short burst, sin^2 envelope,
// small gap; rich, unique spectral peaks for the STFT/peak/hash pipeline).
static std::vector<int16_t> synthTrack(uint32_t seed, double seconds, int rate = 44100) {
    std::mt19937 rng(seed);
    auto uni = [&](double a, double b) {
        return std::uniform_real_distribution<double>(a, b)(rng);
    };
    const size_t n = (size_t)(seconds * rate);
    std::vector<int16_t> out(n, 0);
    double t = 0.0;
    while (t < seconds) {
        const double dur = uni(0.22, 0.42);
        const size_t start = (size_t)(t * rate);
        if (start >= n) break;
        const size_t segN = std::min((size_t)(dur * rate), n - start);
        const int count = (uni(0.0, 1.0) < 0.5) ? 2 : 3;
        std::vector<double> freqs, amps, phases;
        for (int c = 0; c < count; ++c) {
            for (int attempt = 0; attempt < 60; ++attempt) {
                const double f = uni(180.0, 7600.0);
                bool ok = true;
                for (double old : freqs)
                    if (std::fabs(f - old) <= 520.0) { ok = false; break; }
                if (ok) {
                    freqs.push_back(f);
                    amps.push_back(uni(0.16, 0.35));
                    phases.push_back(uni(0.0, 2.0 * kPi));
                    break;
                }
            }
        }
        for (size_t i = 0; i < segN; ++i) {
            const double x = (double)i / (double)std::max<size_t>(1, segN - 1);
            const double env = std::pow(std::sin(kPi * x), 2.0);
            double v = 0.0;
            for (size_t k = 0; k < freqs.size(); ++k)
                v += amps[k] * std::sin(2.0 * kPi * freqs[k] * (double)i / rate + phases[k]);
            v += (uni(0.0, 1.0) - 0.5) * 0.018;
            v *= env * 0.92;
            v = std::max(-1.0, std::min(1.0, v));
            const int s = (int)(v * 32767.0);
            const int acc = (int)out[start + i] + s;
            out[start + i] = (int16_t)std::max(-32768, std::min(32767, acc));
        }
        t += dur + uni(0.045, 0.115);
    }
    return out;
}

// 128 BPM kick pattern: 55 Hz fundamental + harmonics + short click, exp decay.
static std::vector<float> synthKickTrack(double seconds, double bpm = 128.0,
                                         int rate = 44100) {
    std::vector<float> out((size_t)(seconds * rate), 0.f);
    std::mt19937 rng(0xC0FFEE);
    auto uni = [&](double a, double b) {
        return std::uniform_real_distribution<double>(a, b)(rng);
    };
    const double beatSec = 60.0 / bpm;
    for (double t = 0.35; t < seconds - 0.25; t += beatSec) {
        const size_t start = (size_t)(t * rate);
        const size_t n = (size_t)(0.16 * rate);
        for (size_t i = 0; i < n && start + i < out.size(); ++i) {
            const double tt = (double)i / rate;
            const double env = std::exp(-tt * 24.0);
            double s = 0.90 * std::sin(2.0 * kPi * 55.0 * tt) * env;
            s += 0.38 * std::sin(2.0 * kPi * 110.0 * tt) * env;
            s += 0.16 * std::sin(2.0 * kPi * 165.0 * tt) * env;
            if (i < 180) s += uni(-1.0, 1.0) * 0.30 * (1.0 - (double)i / 180.0);
            out[start + i] += (float)s;
        }
    }
    for (float& v : out) v = std::max(-1.f, std::min(1.f, v));
    return out;
}

// Multi-band test tone (82 Hz / 780 Hz / 5.2 kHz + slow AM): clearly audible,
// credits all three reference-waveform bands, and is NOT in the fingerprint
// DB, so injecting it never triggers a fingerprint lock.  Used for the ProDJ
// Link fallback hold / reference-waveform display-gain tests.
static std::vector<int16_t> synthMultiTone(double seconds, int rate = 44100) {
    const size_t n = (size_t)(seconds * rate);
    std::vector<int16_t> out(n);
    for (size_t i = 0; i < n; ++i) {
        const double t = (double)i / rate;
        const double env = 0.65 + 0.35 * std::sin(2.0 * kPi * 0.7 * t);
        double v = 0.20 * std::sin(2.0 * kPi * 82.0 * t) +
                   0.18 * std::sin(2.0 * kPi * 780.0 * t) +
                   0.14 * std::sin(2.0 * kPi * 5200.0 * t);
        v *= env;
        out[i] = (int16_t)(std::max(-1.0, std::min(1.0, v)) * 32767.0);
    }
    return out;
}

// ===========================================================================
// Snapshot schemas + polling helpers
// ===========================================================================

static const char* kEventNames[] = {"None", "NoMatch", "Noise", "Tentative",
                                    "MixHold", "Confirmed"};
static const char* kStatusNames[] = {"standby", "listening", "matching", "mixing"};

static bool inSet(const std::string& s, const char* const* set, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (s == set[i]) return true;
    return false;
}

static bool checkVizSchema(const JValue& v, std::string& err) {
    if (v.type != JValue::Object) { err = "not an object"; return false; }
    static const char* kKeys[] = {
        "running", "status", "captureActive", "injectOnly", "error", "peak",
        "samplePeak", "beat", "onset", "bins", "hasTrack", "title", "artist",
        "album", "coverPath", "trackId", "songName", "key", "trackSource",
        "conf", "event", "votes", "offsetSec", "localAgc", "refActive",
        "reference", "candidate", "battery", "dbLoaded", "songCount",
        "deviceId", "deviceName", "sampleRate", "ticks", "matchTicks",
        "sessionSec", "captureBlocks", "injectedSamples"};
    for (const char* k : kKeys)
        if (!v.has(k)) { err = std::string("missing key ") + k; return false; }
    for (const char* k : {"running", "captureActive", "injectOnly", "onset",
                          "hasTrack", "localAgc", "dbLoaded", "refActive"})
        if (v.find(k)->type != JValue::Bool) { err = std::string(k) + " not bool"; return false; }
    for (const char* k : {"status", "error", "title", "artist", "album",
                          "coverPath", "songName", "key", "trackSource",
                          "event", "deviceId", "deviceName"})
        if (v.find(k)->type != JValue::String) { err = std::string(k) + " not string"; return false; }
    if (!inSet(v.getStr("status"), kStatusNames, 4)) { err = "bad status: " + v.getStr("status"); return false; }
    if (!inSet(v.getStr("event"), kEventNames, 6)) { err = "bad event: " + v.getStr("event"); return false; }
    {
        const std::string ts = v.getStr("trackSource");
        if (!ts.empty() && ts != "fingerprint" && ts != "link") {
            err = "bad trackSource: " + ts;
            return false;
        }
    }
    for (const char* k : {"peak", "samplePeak", "beat", "conf", "votes",
                          "offsetSec", "sessionSec", "songCount", "sampleRate",
                          "ticks", "matchTicks", "captureBlocks",
                          "injectedSamples", "trackId"})
        if (v.find(k)->type != JValue::Number) { err = std::string(k) + " not number"; return false; }
    if (v.getNum("peak") < 0.0 || v.getNum("peak") > 1.0) { err = "peak out of range"; return false; }
    if (v.getNum("samplePeak") < 0.0 || v.getNum("samplePeak") > 1.0) { err = "samplePeak out of range"; return false; }
    if (v.getNum("beat") < 0.0 || v.getNum("beat") > 1.0) { err = "beat out of range"; return false; }
    {
        const JValue* ref = v.find("reference");
        if (!ref || ref->type != JValue::Object) { err = "reference not object"; return false; }
        for (const char* k : {"active"})
            if (!ref->has(k) || ref->find(k)->type != JValue::Bool) { err = std::string("reference.") + k + " missing"; return false; }
        for (const char* k : {"low", "mid", "high"})
            if (!ref->has(k) || ref->find(k)->type != JValue::Number) { err = std::string("reference.") + k + " missing"; return false; }
        if (!ref->has("sig") || ref->find("sig")->type != JValue::String) { err = "reference.sig missing"; return false; }
        if (ref->getBool("active") != v.getBool("refActive")) { err = "reference.active != refActive"; return false; }
        if (v.getBool("refActive")) {
            for (const char* k : {"low", "mid", "high"}) {
                const double g = ref->getNum(k);
                if (g < 0.34 || g > 64.01) { err = std::string("reference gain out of range: ") + k; return false; }
            }
        }
    }
    if (v.getNum("conf") < 0.0 || v.getNum("conf") > 1.0) { err = "conf out of range"; return false; }
    const JValue* bins = v.find("bins");
    if (!bins || bins->type != JValue::Array || bins->arr.size() != 48) {
        err = "bins must be an array of 48";
        return false;
    }
    for (const auto& b : bins->arr) {
        if (b.type != JValue::Number || b.num < 0.0 || b.num > 1.0) {
            err = "bin out of range/type";
            return false;
        }
    }
    for (const char* objKey : {"candidate", "battery"}) {
        const JValue* o = v.find(objKey);
        if (!o || o->type != JValue::Object) { err = std::string(objKey) + " not object"; return false; }
    }
    const JValue* cand = v.find("candidate");
    for (const char* k : {"songId", "votes", "bars"})
        if (!cand->has(k) || cand->find(k)->type != JValue::Number) { err = std::string("candidate.") + k + " missing"; return false; }
    if (!cand->has("songName") || cand->find("songName")->type != JValue::String) { err = "candidate.songName missing"; return false; }
    const JValue* bat = v.find("battery");
    for (const char* k : {"curId", "curBar", "candId", "candBar", "ev", "conf"})
        if (!bat->has(k) || bat->find(k)->type != JValue::Number) { err = std::string("battery.") + k + " missing"; return false; }
    if (bat->getInt("ev") < 0 || bat->getInt("ev") > 5) { err = "battery.ev out of range"; return false; }
    return true;
}

static bool checkIndexSchema(const JValue& v, std::string& err) {
    if (v.type != JValue::Object) { err = "not an object"; return false; }
    for (const char* k : {"busy", "cancelling", "done", "total", "info", "error",
                          "result", "songCount", "dbPath", "dbExists"})
        if (!v.has(k)) { err = std::string("missing key ") + k; return false; }
    for (const char* k : {"busy", "cancelling", "dbExists"})
        if (v.find(k)->type != JValue::Bool) { err = std::string(k) + " not bool"; return false; }
    for (const char* k : {"info", "error", "dbPath"})
        if (v.find(k)->type != JValue::String) { err = std::string(k) + " not string"; return false; }
    for (const char* k : {"done", "total", "songCount"})
        if (v.find(k)->type != JValue::Number) { err = std::string(k) + " not number"; return false; }
    const JValue* r = v.find("result");
    if (r->type == JValue::Object) {
        for (const char* k : {"ok", "skipped", "failed", "cancelled"})
            if (!r->has(k)) { err = std::string("result.") + k + " missing"; return false; }
        for (const char* k : {"ok", "skipped", "failed"})
            if (r->find(k)->type != JValue::Number) { err = std::string("result.") + k + " not number"; return false; }
        if (r->find("cancelled")->type != JValue::Bool) { err = "result.cancelled not bool"; return false; }
    } else if (r->type != JValue::Null) {
        err = "result neither object nor null";
        return false;
    }
    return true;
}

struct VizStats {
    double maxPeak = 0.0;
    double maxBeat = 0.0;
    bool sawOnset = false;
    int maxNonzeroBins = 0;
    double maxBin = 0.0;
    bool sawTentative = false;
    bool sawMixHold = false;
    bool sawMixing = false;
    bool sawMatching = false;
    bool sawListening = false;
    bool sawLinkSource = false;
    bool sawFingerprintSource = false;
    bool sawRefActive = false;
    double maxRefGain = 0.0;
    int linkFrames = 0;
    std::vector<int> activeBinIdx; // bin indices ever > 0.05 (variety check)
    double confAtConfirm = 0.0;
    int votesAtConfirm = 0;
    int schemaErrors = 0;
    std::string firstSchemaError;
    int samples = 0;

    void update(const JValue& v) {
        ++samples;
        std::string err;
        if (!checkVizSchema(v, err)) {
            ++schemaErrors;
            if (firstSchemaError.empty()) firstSchemaError = err;
            return;
        }
        maxPeak = std::max(maxPeak, v.getNum("peak"));
        maxBeat = std::max(maxBeat, v.getNum("beat"));
        if (v.getBool("onset")) sawOnset = true;
        const JValue* bins = v.find("bins");
        int nz = 0;
        for (size_t bi = 0; bi < bins->arr.size(); ++bi) {
            const double bn = bins->arr[bi].num;
            if (bn > 0.001) ++nz;
            maxBin = std::max(maxBin, bn);
            if (bn > 0.05 && std::find(activeBinIdx.begin(), activeBinIdx.end(), (int)bi) == activeBinIdx.end())
                activeBinIdx.push_back((int)bi);
        }
        maxNonzeroBins = std::max(maxNonzeroBins, nz);
        const std::string ev = v.getStr("event");
        if (ev == "Tentative") sawTentative = true;
        if (ev == "MixHold") sawMixHold = true;
        const std::string st = v.getStr("status");
        if (st == "mixing") sawMixing = true;
        if (st == "matching") sawMatching = true;
        if (st == "listening") sawListening = true;
        const std::string src = v.getStr("trackSource");
        if (src == "link") { sawLinkSource = true; ++linkFrames; }
        if (src == "fingerprint") sawFingerprintSource = true;
        if (v.getBool("refActive")) {
            sawRefActive = true;
            const JValue* ref = v.find("reference");
            if (ref) {
                maxRefGain = std::max(maxRefGain, ref->getNum("low"));
                maxRefGain = std::max(maxRefGain, ref->getNum("mid"));
                maxRefGain = std::max(maxRefGain, ref->getNum("high"));
            }
        }
    }
};

template <typename Pred>
static bool waitViz(VjEngine* e, int timeoutMs, Pred pred, JValue* lastOut,
                    VizStats* stats, int pollMs = 50) {
    const auto t0 = Clock::now();
    JValue v;
    std::string err;
    while (msSince(t0) < (double)timeoutMs) {
        char* raw = vj_engine_viz_snapshot_json(e);
        const bool ok = parseJson(raw, v, err);
        vj_engine_free_string(raw);
        if (!ok) {
            std::printf("[FAIL] invalid viz snapshot JSON: %s\n", err.c_str());
            ++g_fail;
            return false;
        }
        if (stats) stats->update(v);
        if (pred(v)) {
            if (lastOut) *lastOut = v;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(pollMs));
    }
    if (lastOut) *lastOut = v;
    return false;
}

static bool getViz(VjEngine* e, JValue& out, VizStats* stats = nullptr) {
    char* raw = vj_engine_viz_snapshot_json(e);
    std::string err;
    const bool ok = parseJson(raw, out, err);
    if (ok && stats) stats->update(out);
    if (!ok) std::printf("[FAIL] invalid viz snapshot JSON: %s\n", err.c_str());
    vj_engine_free_string(raw);
    return ok;
}

static bool getIndex(VjEngine* e, JValue& out, std::string& errOut) {
    char* raw = vj_engine_index_snapshot_json(e);
    const bool ok = parseJson(raw, out, errOut);
    vj_engine_free_string(raw);
    if (!ok) return false;
    return checkIndexSchema(out, errOut);
}

template <typename Pred>
static bool waitIndex(VjEngine* e, int timeoutMs, Pred pred, JValue* lastOut,
                      double* elapsedMs = nullptr) {
    const auto t0 = Clock::now();
    JValue v;
    std::string err;
    while (msSince(t0) < (double)timeoutMs) {
        if (!getIndex(e, v, err)) {
            std::printf("[FAIL] invalid index snapshot JSON: %s\n", err.c_str());
            ++g_fail;
            return false;
        }
        if (pred(v)) {
            if (elapsedMs) *elapsedMs = msSince(t0);
            if (lastOut) *lastOut = v;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    if (elapsedMs) *elapsedMs = msSince(t0);
    if (lastOut) *lastOut = v;
    return false;
}

// Inject `samples` (mono 44.1k int16) in 0.5 s chunks while polling the viz
// snapshot, until `pred` holds or timeout.  The whole buffer is looped, so
// every window in the ring is a real excerpt of the track.  `primeSeconds`
// is injected in one go first to fill the ring quickly (the test runs faster
// than real time; the ChargeBar re-anchor path handles the offset drift).
template <typename Pred>
static bool injectUntil(VjEngine* e, const std::vector<int16_t>& samples,
                        double primeSeconds, int timeoutMs, Pred pred,
                        JValue* lastOut, VizStats* stats, bool stereoFloat = false,
                        int chunkMs = 70) {
    const size_t chunkFrames = 22050; // 0.5 s @44.1k
    const size_t primeFrames =
        std::min(samples.size(), (size_t)(primeSeconds * 44100.0));
    auto injectChunk = [&](size_t pos, size_t n) -> bool {
        if (n == 0) return true;
        if (stereoFloat) {
            std::vector<float> inter(n * 2);
            for (size_t i = 0; i < n; ++i) {
                const float f = (float)samples[pos + i] / 32768.f;
                inter[2 * i] = f;
                inter[2 * i + 1] = f;
            }
            return vj_engine_inject_pcm_f32(e, inter.data(), n, 2, 44100) == n;
        }
        return vj_engine_inject_pcm_s16(e, samples.data() + pos, n, 1, 44100) == n;
    };

    if (primeFrames > 0) {
        if (!injectChunk(0, primeFrames)) {
            std::printf("[FAIL] prime injection rejected\n");
            ++g_fail;
            return false;
        }
    }
    size_t pos = primeFrames >= samples.size() ? 0 : primeFrames;
    const auto t0 = Clock::now();
    JValue v;
    std::string err;
    while (msSince(t0) < (double)timeoutMs) {
        const size_t n = std::min(chunkFrames, samples.size() - pos);
        if (!injectChunk(pos, n)) {
            std::printf("[FAIL] injection rejected at pos=%zu n=%zu\n", pos, n);
            ++g_fail;
            return false;
        }
        pos += n;
        if (pos >= samples.size()) pos = 0;

        const auto p0 = Clock::now();
        while (msSince(p0) < (double)chunkMs) {
            char* raw = vj_engine_viz_snapshot_json(e);
            const bool ok = parseJson(raw, v, err);
            vj_engine_free_string(raw);
            if (!ok) {
                std::printf("[FAIL] invalid viz snapshot JSON: %s\n", err.c_str());
                ++g_fail;
                return false;
            }
            if (stats) stats->update(v);
            if (pred(v)) {
                if (lastOut) *lastOut = v;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    }
    if (lastOut) *lastOut = v;
    return false;
}

// ===========================================================================
// Main
// ===========================================================================

static std::string jSummary(const JValue& v) {
    if (v.type != JValue::Object) return "(non-object)";
    return "busy=" + std::string(v.getBool("busy") ? "true" : "false") +
           " songCount=" + std::to_string(v.getInt("songCount")) +
           " dbExists=" + std::string(v.getBool("dbExists") ? "true" : "false");
}

static bool copyFile(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    return !ec;
}

int main(int argc, char** argv) {
    bool keep = false;
    bool useFixtures = true;
    bool tryCapture = false;
    std::string fixturesArg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--keep") keep = true;
        else if (a == "--no-fixtures") useFixtures = false;
        else if (a == "--capture") tryCapture = true;
        else if (a == "--fixtures" && i + 1 < argc) fixturesArg = argv[++i];
        else if (a == "--help" || a == "-h") {
            std::printf("usage: engine_smoke [--keep] [--no-fixtures] [--capture] [--fixtures <dir>]\n");
            return 0;
        }
    }

    const auto tAll = Clock::now();
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::printf("VJVision macOS audio engine smoke test\n");
    std::printf("engine version : %s\n", vj_engine_version());
    std::printf("cwd            : %s\n", fs::current_path().string().c_str());

    // ---- temp workspace ----------------------------------------------------
    const fs::path tmpRoot =
        fs::temp_directory_path() / ("vj_engine_smoke_" + std::to_string((long long)getpid()));
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot / "music", ec);
    const fs::path musicDir = tmpRoot / "music";
    const fs::path dbDir = tmpRoot / "db";
    fs::create_directories(dbDir, ec);
    const std::string mainDb = (dbDir / "main.db").string();
    const std::string cancelDb = (dbDir / "cancel.db").string();
    info("temp dir: " + tmpRoot.string());

    // ---- 1. generate / read synthetic WAVs ---------------------------------
    section("1. Synthetic WAV generation + shared decode/tag path");
    const auto tSynth0 = Clock::now();
    const auto trackA = synthTrack(0x51A7, 20.0);
    const auto trackB = synthTrack(0xBEEF, 18.0);
    std::vector<int16_t> query(trackA.begin() + 7 * 44100, trackA.begin() + 19 * 44100);
    const double synthMs = msSince(tSynth0);

    const auto id3A = makeId3v23("Test Track Alpha (smoke)", "Test Artist",
                                 "MacOS Engine Test", true);
    const fs::path wavA = musicDir / "01_signal_anchor.wav";
    const fs::path wavB = musicDir / "02_quiet_orb.wav";
    const fs::path wavQuery = tmpRoot / "query_anchor_12s.wav";
    check(writeWav(wavA.string(), trackA, 44100, &id3A), "write tagged WAV A (ID3 + PNG cover)",
          "20.0 s, " + std::to_string(fs::file_size(wavA)) + " bytes");
    check(writeWav(wavB.string(), trackB, 44100, nullptr), "write untagged WAV B",
          "18.0 s, " + std::to_string(fs::file_size(wavB)) + " bytes");
    check(writeWav(wavQuery.string(), query, 44100, nullptr), "write 12 s query excerpt",
          "12.0 s");
    info("synth time: " + fmtMs(synthMs));

    {
        auto a = vj::loadAudioFile(wavA.string());
        check(a.sampleRate == 44100 && a.monoSamples.size() == (size_t)20 * 44100,
              "loadAudioFile(WAV A) via shared wav.h/audio_file.cpp",
              std::to_string(a.monoSamples.size()) + " samples @" + std::to_string(a.sampleRate));
        const auto tags = vj::readAudioTags(wavA.string());
        check(tags.title == "Test Track Alpha (smoke)" && tags.artist == "Test Artist" &&
                  tags.album == "MacOS Engine Test",
              "readAudioTags(WAV ID3v2.3) title/artist/album",
              "'" + tags.title + "' / '" + tags.artist + "' / '" + tags.album + "'");
        check(tags.coverData.size() == sizeof(kCoverPng) && tags.coverExt == "png",
              "readAudioTags(WAV APIC cover)",
              std::to_string(tags.coverData.size()) + " bytes ext=" + tags.coverExt + " (expect 501 png)");
        const auto tagsB = vj::readAudioTags(wavB.string());
        check(tagsB.title.empty() && tagsB.artist.empty() && tagsB.coverData.empty(),
              "untagged WAV B yields empty tags (filename fallback expected)");
    }

    // ---- 2. devices / permission -------------------------------------------
    section("2. Device enumeration + microphone authorisation status");
    VjEngineConfig cfg{};
    cfg.struct_size = sizeof(VjEngineConfig);
    cfg.db_path = mainDb.c_str();
    cfg.data_dir = tmpRoot.c_str();
    cfg.index_workers = 2;
    VjEngine* e = vj_engine_create(&cfg);
    check(e != nullptr, "vj_engine_create returns non-NULL");
    if (!e) return 1;

    std::vector<std::string> deviceIds;
    {
        char* raw = vj_engine_list_devices_json();
        JValue devs;
        std::string err;
        const bool ok = parseJson(raw, devs, err);
        check(ok && devs.type == JValue::Array, "vj_engine_list_devices_json returns valid JSON array",
              ok ? std::to_string(devs.arr.size()) + " input device(s): " + std::string(raw) : err);
        if (ok && devs.type == JValue::Array) {
            bool fieldsOk = true;
            for (const auto& d : devs.arr) {
                if (d.type != JValue::Object || !d.has("id") || !d.has("name") ||
                    !d.has("index") || !d.has("isLoopback") ||
                    d.find("isLoopback")->type != JValue::Bool ||
                    d.getBool("isLoopback", true) != false) {
                    fieldsOk = false;
                } else {
                    deviceIds.push_back(d.getStr("id"));
                }
            }
            check(fieldsOk, "device objects have id/name/index/isLoopback=false (+shortName/isDefault/channels/sampleRate)");
        }
        vj_engine_free_string(raw);
    }
    const int auth = vj_engine_mic_authorization_status();
    check(auth >= 0 && auth <= 3, "mic authorisation status in 0..3",
          std::to_string(auth) + (auth == 0 ? " (notDetermined)" : auth == 3 ? " (authorized)" : " (denied/restricted)"));

    // ---- 3. asynchronous indexing through the C API -------------------------
    section("3. Async index: start -> poll snapshot -> result, skip, cancel, clear");
    {
        JValue v;
        std::string err;
        check(getIndex(e, v, err), "initial index snapshot is valid JSON",
              jSummary(v));
        check(!v.getBool("busy") && v.find("result")->type == JValue::Null &&
                  v.getStr("dbPath") == mainDb,
              "initial index state: busy=false, result=null, dbPath=config db_path",
              "dbPath=" + v.getStr("dbPath"));

        const auto t0 = Clock::now();
        check(vj_engine_index_start(e, musicDir.c_str(), mainDb.c_str()) == 1,
              "vj_engine_index_start returns 1 (started, non-blocking)");
        const double startMs = msSince(t0);
        info("index_start returned in " + fmtMs(startMs) + " (non-blocking)");
        check(startMs < 150.0, "index_start returned promptly (< 150 ms)", fmtMs(startMs));

        bool sawBusy = false;
        int maxDoneSeen = 0;
        const auto tw0 = Clock::now();
        while (msSince(tw0) < 90000.0) {
            if (!getIndex(e, v, err)) { check(false, "index snapshot JSON during run", err); break; }
            if (v.getBool("busy")) sawBusy = true;
            maxDoneSeen = std::max(maxDoneSeen, v.getInt("done"));
            if (!v.getBool("busy")) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const double indexMs = msSince(tw0);
        check(sawBusy, "busy=true observed while the index job ran");
        check(!v.getBool("busy"), "index job finished (busy=false)", "wall " + fmtMs(indexMs) + ", max done seen=" + std::to_string(maxDoneSeen));
        const JValue* r = v.find("result");
        check(r && r->type == JValue::Object, "index result object present");
        if (r && r->type == JValue::Object) {
            check(r->getInt("ok") == 2 && r->getInt("skipped") == 0 &&
                      r->getInt("failed") == 0 && r->getBool("cancelled") == false,
                  "first index result {ok:2, skipped:0, failed:0, cancelled:false}",
                  "ok=" + std::to_string(r->getInt("ok")) + " skipped=" + std::to_string(r->getInt("skipped")) +
                  " failed=" + std::to_string(r->getInt("failed")) + " cancelled=" + (r->getBool("cancelled") ? "true" : "false"));
        }
        check(v.getInt("done") == 2 && v.getInt("total") == 2,
              "final progress done=2 total=2", "done=" + std::to_string(v.getInt("done")) + " total=" + std::to_string(v.getInt("total")));
        check(v.getInt("songCount") == 2 && v.getBool("dbExists"),
              "index snapshot songCount=2, dbExists=true", v.getStr("info"));
        check(v.getStr("info").find("Analysis complete") != std::string::npos,
              "final info mentions Analysis complete", v.getStr("info"));
        info("index of 2 tracks: " + fmtMs(indexMs));
    }
    {
        // DB helpers
        check(vj_engine_db_song_count(e, mainDb.c_str()) == 2, "vj_engine_db_song_count -> 2");
        check(vj_engine_db_song_count(e, (dbDir / "missing.db").string().c_str()) == -1,
              "vj_engine_db_song_count(missing db) -> -1");
        char* raw = vj_engine_db_songs_json(e, mainDb.c_str(), 0);
        JValue songs;
        std::string err;
        const bool ok = parseJson(raw, songs, err);
        bool songsFieldsOk = ok && songs.type == JValue::Array && songs.arr.size() == 2;
        int sawAnchor = 0, sawOrb = 0;
        if (songsFieldsOk) {
            for (const auto& so : songs.arr) {
                const bool f = so.type == JValue::Object && so.has("songId") &&
                               so.has("songName") && so.has("filePath") &&
                               so.has("totalHashes") && so.getInt("songId") >= 1 &&
                               so.getInt("totalHashes") > 0;
                if (!f) songsFieldsOk = false;
                if (so.getStr("songName") == "01_signal_anchor") ++sawAnchor;
                if (so.getStr("songName") == "02_quiet_orb") ++sawOrb;
            }
        }
        check(songsFieldsOk && sawAnchor == 1 && sawOrb == 1,
              "vj_engine_db_songs_json -> 2 songs with songId/songName/filePath/totalHashes",
              ok ? raw : err);
        vj_engine_free_string(raw);
        raw = vj_engine_db_songs_json(e, mainDb.c_str(), 1);
        const bool ok1 = parseJson(raw, songs, err);
        check(ok1 && songs.type == JValue::Array && songs.arr.size() == 1,
              "vj_engine_db_songs_json(limit=1) -> 1 song");
        vj_engine_free_string(raw);
    }
    {
        // skip-on-reindex
        check(vj_engine_index_start(e, musicDir.c_str(), mainDb.c_str()) == 1, "second index_start accepted");
        JValue v;
        double waitMs = 0;
        const bool done = waitIndex(e, 30000, [](const JValue& s) { return !s.getBool("busy"); }, &v, &waitMs);
        check(done, "re-index finished", fmtMs(waitMs));
        const JValue* r = v.find("result");
        check(r && r->type == JValue::Object && r->getInt("ok") == 0 &&
                  r->getInt("skipped") == 2 && r->getInt("failed") == 0 &&
                  !r->getBool("cancelled"),
              "re-index skips both existing files {ok:0, skipped:2, failed:0}",
              r && r->type == JValue::Object ? ("ok=" + std::to_string(r->getInt("ok")) + " skipped=" + std::to_string(r->getInt("skipped"))) : "no result");
        check(vj_engine_db_song_count(e, mainDb.c_str()) == 2, "song count still 2 after re-index");
    }
    {
        // cancel: 3 copied files in a separate dir -> start then cancel quickly
        const fs::path cancelMusic = tmpRoot / "cancel_music";
        fs::create_directories(cancelMusic, ec);
        copyFile(wavA, cancelMusic / "ca_1.wav");
        copyFile(wavA, cancelMusic / "ca_2.wav");
        copyFile(wavB, cancelMusic / "cb_1.wav");
        check(vj_engine_index_start(e, cancelMusic.c_str(), cancelDb.c_str()) == 1,
              "index_start(cancel.db, 3 files) accepted");
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        const int cancelRet = vj_engine_index_cancel(e);
        check(cancelRet == 1, "vj_engine_index_cancel returns 1 while busy");
        JValue v;
        double waitMs = 0;
        const bool done = waitIndex(e, 60000, [](const JValue& s) { return !s.getBool("busy"); }, &v, &waitMs);
        check(done, "cancelled index job finished", fmtMs(waitMs));
        const JValue* r = v.find("result");
        check(r && r->type == JValue::Object && r->getBool("cancelled") == true,
              "index result reports cancelled=true",
              r && r->type == JValue::Object ? ("ok=" + std::to_string(r->getInt("ok")) + " skipped=" + std::to_string(r->getInt("skipped")) + " failed=" + std::to_string(r->getInt("failed"))) : "no result");
        check(vj_engine_index_cancel(e) == 0, "vj_engine_index_cancel on idle returns 0");

        // complete the cancelled DB: ok + skipped must add up to 3, no duplicates
        check(vj_engine_index_start(e, cancelMusic.c_str(), cancelDb.c_str()) == 1,
              "restart index on cancelled DB");
        waitIndex(e, 60000, [](const JValue& s) { return !s.getBool("busy"); }, &v, &waitMs);
        const JValue* r2 = v.find("result");
        const int ok2 = r2 ? r2->getInt("ok") : -1;
        const int sk2 = r2 ? r2->getInt("skipped") : -1;
        check(r2 && r2->type == JValue::Object && !r2->getBool("cancelled") && ok2 + sk2 == 3 && r2->getInt("failed") == 0,
              "re-index after cancel: ok+skipped == 3, failed=0",
              "ok=" + std::to_string(ok2) + " skipped=" + std::to_string(sk2));
        check(vj_engine_db_song_count(e, cancelDb.c_str()) == 3,
              "song count in cancel.db == 3 (no duplicates)", "count=" + std::to_string(vj_engine_db_song_count(e, cancelDb.c_str())));
        check(v.getInt("songCount") == 3, "index snapshot songCount == 3 for cancel.db");

        // clear database
        check(vj_engine_db_clear(e, cancelDb.c_str()) == 1, "vj_engine_db_clear returns 1");
        check(vj_engine_db_song_count(e, cancelDb.c_str()) == 0, "song count after clear == 0");
        char* raw = vj_engine_db_songs_json(e, cancelDb.c_str(), 0);
        JValue songs;
        std::string err;
        const bool ok = parseJson(raw, songs, err);
        check(ok && songs.type == JValue::Array && songs.arr.empty(), "db_songs after clear -> []");
        vj_engine_free_string(raw);
        JValue cv;
        if (getIndex(e, cv, err)) {
            check(!cv.getBool("busy") && cv.find("result")->type == JValue::Null &&
                      cv.getInt("songCount") == 0 && cv.getBool("dbExists"),
                  "index snapshot after clear: result=null, songCount=0, dbExists=true",
                  "songCount=" + std::to_string(cv.getInt("songCount")));
        }
    }

    // ---- 4. offline index -> query hit with shared fingerprint code ---------
    section("4. Offline fingerprint query (shared stft/peaks/hashing/fp_db/align)");
    {
        const auto t0 = Clock::now();
        const auto qa = vj::loadAudioFile(wavQuery.string());
        const auto fps = vj::fingerprintSignal(qa.monoSamples.data(), qa.monoSamples.size(), qa.sampleRate);
        vj::FpDb db;
        const bool open = db.open(mainDb);
        const auto hits = open ? db.lookupHashes(fps) : std::vector<vj::HashHit>{};
        const vj::FpResult r = vj::alignMatches(fps, hits, (int)fps.size());
        const auto songs = db.listSongs();
        std::string matchedName;
        for (const auto& s : songs) if (s.songId == r.songId) matchedName = s.songName;
        db.close();
        const double ms = msSince(t0);
        check(r.matched && matchedName == "01_signal_anchor" && r.alignedVotes >= 50,
              "12 s query aligns to 01_signal_anchor",
              "songId=" + std::to_string(r.songId) + " votes=" + std::to_string(r.alignedVotes) +
              " conf=" + std::to_string(r.inputConfidence).substr(0, 6) +
              " queryHashes=" + std::to_string(fps.size()) + " hits=" + std::to_string(hits.size()) +
              " (" + fmtMs(ms) + ")");
    }

    // ---- 5. SpectrumAnalyzer + BeatTracker unit response -------------------
    section("5. SpectrumAnalyzer non-zero bins + BeatTracker pulse/onset on 128 BPM kicks");
    {
        vj::SpectrumAnalyzer an(44100);
        std::vector<float> bins(VIZ_SPECTRUM_BINS, 0.f), raw(VIZ_SPECTRUM_BINS, 0.f),
                           logRaw(VIZ_SPECTRUM_BINS, 0.f);
        double maxV = 0.0, rawMax = 0.0, logRawMax = 0.0;
        int nonzero = 0;
        int frames = 0;
        int framesWithSignal = 0;
        std::vector<int> litIdx;
        std::vector<float> win(2048);
        for (size_t pos = 0; pos + 2048 <= trackA.size() && frames < 300; pos += 1455, ++frames) {
            for (size_t i = 0; i < 2048; ++i) win[i] = (float)trackA[pos + i] / 32768.f;
            // 5197ca2 signature: outBins = NEW log display bands (post-AGC),
            // rawOut = legacy Mel pre-AGC (BeatTracker), logRawOut = log pre-AGC
            // (reference waveform matching).
            an.analyze(win.data(), 2048, bins.data(), raw.data(), logRaw.data());
            for (int j = 0; j < VIZ_SPECTRUM_BINS; ++j) {
                rawMax = std::max(rawMax, (double)raw[j]);
                logRawMax = std::max(logRawMax, (double)logRaw[j]);
            }
            // This is the same 64->48 linear resampling the engine uses.
            bool frameLit = false;
            for (int j = 0; j < 48; ++j) {
                const double x = (double)j * 63.0 / 47.0;
                const int i0 = (int)x, i1 = std::min(i0 + 1, 63);
                const double f = x - i0;
                const float v = (float)(bins[i0] * (1.0 - f) + bins[i1] * f);
                maxV = std::max(maxV, (double)v);
                if (v > 0.01f) ++nonzero;
                if (v > 0.05f) {
                    frameLit = true;
                    if (std::find(litIdx.begin(), litIdx.end(), j) == litIdx.end()) litIdx.push_back(j);
                }
            }
            if (frameLit) ++framesWithSignal;
        }
        // New log display bands: post-AGC + headroom guard (loudest band <= 0.94),
        // legacy Mel rawOut and pre-AGC logRawOut both populated.
        check(maxV > 0.70 && maxV <= 0.945 && framesWithSignal >= frames / 2 &&
                  nonzero >= 100 && litIdx.size() >= 12,
              "SpectrumAnalyzer (5197ca2 log bands) produces non-zero, varied 64->48 display bins",
              "frames=" + std::to_string(frames) + " litFrames=" + std::to_string(framesWithSignal) +
              " max=" + std::to_string(maxV).substr(0, 5) + " nonzeroBins=" + std::to_string(nonzero) +
              " distinctBands=" + std::to_string(litIdx.size()));
        check(rawMax > 0.30 && logRawMax > 0.30 && rawMax <= 0.945 && logRawMax <= 0.945,
              "rawOut (legacy Mel, BeatTracker) and logRawOut (pre-AGC log, reference) both populated",
              "rawMax=" + std::to_string(rawMax).substr(0, 5) +
              " logRawMax=" + std::to_string(logRawMax).substr(0, 5));

        // BeatTracker on 128 BPM kick pattern, fed exactly like the worker:
        // 30 fps frames, SpectrumAnalyzer raw (pre-AGC) bins, dt=0.033 s.
        const auto kicks = synthKickTrack(10.0, 128.0);
        vj::SpectrumAnalyzer an2(44100);
        vj::BeatTracker bt;
        int onsets = 0;
        double maxBeat = 0.0;
        double firstOnsetSec = -1.0;
        size_t pos = 0;
        int frame = 0;
        const double expectBeats = (10.0 - 0.35 - 0.25) / (60.0 / 128.0);
        std::vector<double> onsetTimes;
        for (; pos + 2048 <= kicks.size(); pos += 1455, ++frame) {
            an2.analyze(&kicks[pos], 2048, bins.data(), raw.data(), logRaw.data());
            bt.process(raw.data(), VIZ_SPECTRUM_BINS, 0.033f, false);
            if (bt.onset()) {
                ++onsets;
                onsetTimes.push_back((double)pos / 44100.0);
                if (firstOnsetSec < 0) firstOnsetSec = (double)pos / 44100.0;
            }
            maxBeat = std::max(maxBeat, (double)bt.beat());
        }
        check(onsets >= (int)(expectBeats * 0.6) && maxBeat > 0.8,
              "BeatTracker fires on 128 BPM kicks",
              "onsets=" + std::to_string(onsets) + "/~" + std::to_string((int)expectBeats) +
              " maxBeat=" + std::to_string(maxBeat).substr(0, 5) + " firstOnset=" + std::to_string(firstOnsetSec).substr(0, 5) + "s");
        // Refractory / spacing sanity: no two onsets closer than ~100 ms.
        bool spacingOk = true;
        for (size_t i = 1; i < onsetTimes.size(); ++i)
            if (onsetTimes[i] - onsetTimes[i - 1] < 0.095) spacingOk = false;
        check(spacingOk, "BeatTracker onset spacing respects ~110 ms refractory");
        // Beat envelope decays: feed silent frames for 1 s and expect beat -> ~0.
        float afterSilence = 1.f;
        for (int i = 0; i < 33; ++i) {
            std::fill(raw.begin(), raw.end(), 0.f);
            bt.process(raw.data(), VIZ_SPECTRUM_BINS, 0.033f, true);
            afterSilence = bt.beat();
        }
        check(afterSilence < 0.15f, "BeatTracker beat envelope decays under silence",
              "after 1 s: " + std::to_string(afterSilence).substr(0, 5));
    }

    // ---- 6A. capture-mode session, invalid device -> graceful + injectable ---
    section("6A. Capture-mode session with bad device UID: graceful error, injection still works");
    {
        const std::string badUid = "no-such-input-device-uid-smoke";
        check(vj_engine_session_start_ex(e, mainDb.c_str(), badUid.c_str(),
                                         VJ_ENGINE_SESSION_CAPTURE) == 1,
              "session_start_ex(CAPTURE, bad UID) accepted (non-blocking)");
        check(vj_engine_session_running(e) == 1, "vj_engine_session_running() == 1");
        JValue v;
        VizStats st;
        const bool settled = waitViz(e, 4000, [](const JValue& s) {
            return s.getBool("running") && !s.getStr("error").empty();
        }, &v, &st);
        check(settled, "capture failure surfaced in snapshot (error non-empty)",
              "error='" + v.getStr("error") + "'");
        check(!v.getBool("captureActive") && !v.getBool("injectOnly") &&
                  v.getBool("running") && v.getBool("dbLoaded"),
              "snapshot: running=true, captureActive=false, injectOnly=false, dbLoaded=true");
        const std::string err = v.getStr("error");
        check(err.find("not found") != std::string::npos || err.find("unavailable") != std::string::npos,
              "error message is human readable (device not found/unavailable)", err);
        check(vj_engine_session_start_ex(e, mainDb.c_str(), badUid.c_str(),
                                         VJ_ENGINE_SESSION_CAPTURE) == 0,
              "second session_start while running returns 0");

        // inject track A anyway; spectrum/beat must respond in this degraded mode
        VizStats st2;
        JValue got;
        const bool sawSignal = injectUntil(e, trackA, 3.0, 3500,
            [](const JValue& s) {
                return s.getNum("peak") > 0.05 && s.getNum("beat") > 0.1 && s.getBool("onset");
            }, &got, &st2, false, 80);
        check(sawSignal, "PCM injection still feeds spectrum/beat in capture-failed session",
              "maxPeak=" + std::to_string(st2.maxPeak).substr(0, 5) +
              " maxBeat=" + std::to_string(st2.maxBeat).substr(0, 5) +
              " onset=" + (st2.sawOnset ? "true" : "false") +
              " nonzeroBins=" + std::to_string(st2.maxNonzeroBins) +
              " samples=" + std::to_string(st2.samples));
        check(st2.maxNonzeroBins >= 4 && st2.maxPeak > 0.05 && st2.maxBin > 0.2,
              "48-bin spectrum is non-zero in degraded session",
              "maxNonzeroBins=" + std::to_string(st2.maxNonzeroBins) +
              " maxBin=" + std::to_string(st2.maxBin).substr(0, 5));
        check(st2.schemaErrors == 0, "all polling snapshots matched the documented schema",
              st2.schemaErrors ? st2.firstSchemaError : std::to_string(st2.samples) + " snapshots");
        check(vj_engine_session_stop(e) == 1, "session_stop() returns 1");
        check(vj_engine_session_running(e) == 0, "session not running after stop");

        // real default capture when the host has no input device at all
        if (deviceIds.empty()) {
            check(vj_engine_session_start(e, mainDb.c_str(), nullptr) == 1,
                  "session_start(CAPTURE, default device) accepted when host has no input");
            JValue v2;
            VizStats st3;
            const bool settled2 = waitViz(e, 4000, [](const JValue& s) {
                return s.getBool("running") && !s.getStr("error").empty();
            }, &v2, &st3);
            check(settled2 && !v2.getBool("captureActive") && v2.getBool("running") &&
                      v2.getStr("error").find("no audio input device") != std::string::npos,
                  "no-input-device host: graceful snapshot error, running still true",
                  "error='" + v2.getStr("error") + "'");
            check(vj_engine_session_stop(e) == 1, "stop after default-capture failure");
        } else if (tryCapture) {
            info("--capture: trying real default input device (may prompt for microphone permission)");
            check(vj_engine_session_start(e, mainDb.c_str(), nullptr) == 1, "real capture session accepted");
            JValue v2;
            VizStats st3;
            waitViz(e, 36000, [](const JValue& s) {
                return s.getBool("captureActive") || !s.getStr("error").empty();
            }, &v2, &st3, 100);
            info(std::string("real capture: captureActive=") + (v2.getBool("captureActive") ? "true" : "false") +
                 " error='" + v2.getStr("error") + "' device='" + v2.getStr("deviceName") + "'");
            vj_engine_session_stop(e);
        } else {
            info("host has " + std::to_string(deviceIds.size()) +
                 " input device(s); real capture not attempted in default smoke (use --capture)");
        }
        check(vj_engine_session_stop(e) == 1, "session_stop() idempotent");
    }

    // ---- 6B. inject-only session: full recognition workflow -----------------
    section("6B. Inject-only recognition session: confirm A -> silence standby -> switch B -> reset -> stop");
    {
        check(vj_engine_session_start_ex(e, mainDb.c_str(), nullptr,
                                         VJ_ENGINE_SESSION_INJECT_ONLY) == 1,
              "session_start_ex(INJECT_ONLY) accepted");
        JValue v;
        VizStats boot;
        const bool up = waitViz(e, 3000, [](const JValue& s) {
            return s.getBool("running") && s.getBool("injectOnly") && s.getBool("dbLoaded");
        }, &v, &boot);
        check(up && v.getStr("error").empty() && !v.getBool("captureActive") && v.getInt("songCount") == 2,
              "inject-only snapshot: running, injectOnly, no error, dbLoaded, songCount=2",
              "device='" + v.getStr("deviceName") + "' error='" + v.getStr("error") + "'");
        check(vj_engine_db_song_count(e, mainDb.c_str()) == 2, "main DB still has 2 songs for recognition");

        // ---- inject track A until ChargeBar confirms ----
        VizStats stA;
        JValue confirmedA;
        const auto tA0 = Clock::now();
        const bool gotA = injectUntil(e, trackA, 8.0, 20000,
            [](const JValue& s) {
                return s.getBool("hasTrack") && s.getInt("trackId") >= 0 &&
                       s.getStr("event") == "Confirmed";
            }, &confirmedA, &stA, false, 80);
        const double confirmAMs = msSince(tA0);
        check(gotA, "Track A confirmed by ChargeBar from injected PCM", fmtMs(confirmAMs));
        if (gotA) {
            check(confirmedA.getBool("hasTrack") && confirmedA.getStr("title") == "Test Track Alpha (smoke)",
                  "title from embedded ID3 TIT2", "'" + confirmedA.getStr("title") + "'");
            check(confirmedA.getStr("artist") == "Test Artist" &&
                      confirmedA.getStr("album") == "MacOS Engine Test",
                  "artist/album from embedded ID3 TPE1/TALB",
                  "'" + confirmedA.getStr("artist") + "' / '" + confirmedA.getStr("album") + "'");
            check(confirmedA.getStr("songName") == "01_signal_anchor",
                  "songName is the DB song/file stem", confirmedA.getStr("songName"));
            const std::string coverPath = confirmedA.getStr("coverPath");
            std::error_code cec;
            const bool coverOk = !coverPath.empty() && fs::exists(coverPath, cec) &&
                                 fs::file_size(coverPath, cec) == sizeof(kCoverPng);
            check(coverOk, "cover extracted from APIC to <dbdir>/.VJVision_covers/song_<id>.png",
                  coverPath + " size=" + std::to_string(fs::exists(coverPath, cec) ? fs::file_size(coverPath, cec) : 0));
            check(coverPath.find(".VJVision_covers") != std::string::npos &&
                      coverPath.find("song_" + std::to_string(confirmedA.getInt("trackId")) + ".png") != std::string::npos,
                  "cover path naming matches Windows cache convention");
            check(confirmedA.getStr("status").find("matching") != std::string::npos,
                  "status=matching after confirmation", confirmedA.getStr("status"));
            check(confirmedA.getNum("conf") > 0.05 && confirmedA.getInt("votes") >= 10,
                  "snapshot carries conf/votes of the confirming tick",
                  "conf=" + std::to_string(confirmedA.getNum("conf")).substr(0, 6) +
                  " votes=" + std::to_string(confirmedA.getInt("votes")) +
                  " offsetSec=" + std::to_string(confirmedA.getNum("offsetSec")).substr(0, 6));
            check(confirmedA.getNum("peak") > 0.05 && confirmedA.getNum("beat") >= 0.0 &&
                      confirmedA.getInt("injectedSamples") > 0,
                  "audio telemetry present in confirming snapshot",
                  "peak=" + std::to_string(confirmedA.getNum("peak")).substr(0, 5) +
                  " beat=" + std::to_string(confirmedA.getNum("beat")).substr(0, 5) +
                  " injectedSamples=" + std::to_string(confirmedA.getInt("injectedSamples")));
            check(stA.sawTentative, "Tentative state observed before confirmation (ChargeBar bar filling)");
            check(stA.maxNonzeroBins >= 4 && stA.maxBin > 0.5 && stA.activeBinIdx.size() >= 10,
                  "48 bins populated & varied during playback",
                  "maxNonzeroBins=" + std::to_string(stA.maxNonzeroBins) +
                  " maxBin=" + std::to_string(stA.maxBin).substr(0, 5) +
                  " distinctActiveBands=" + std::to_string(stA.activeBinIdx.size()));
            check(stA.maxBeat > 0.5 && stA.sawOnset,
                  "BeatTracker pulse/onset present in session snapshots",
                  "maxBeat=" + std::to_string(stA.maxBeat).substr(0, 5) + " sawOnset=" + (stA.sawOnset ? "true" : "false"));
        }

        // ---- stop injecting -> 10 s silence auto-standby ----
        if (gotA) {
            const auto tSil0 = Clock::now();
            VizStats stSil;
            JValue standby;
            const bool back = waitViz(e, 16000, [](const JValue& s) {
                return !s.getBool("hasTrack") && s.getStr("status") == "standby";
            }, &standby, &stSil, 100);
            const double silMs = msSince(tSil0);
            check(back, "10 s silence timeout returns to standby (hasTrack=false, status=standby)",
                  fmtMs(silMs) + " after injection stopped");
            check(back && standby.getStr("title") == "Test Track Alpha (smoke)" &&
                      standby.getInt("trackId") == -1,
                  "title preserved during fade, trackId=-1 on standby",
                  "title='" + standby.getStr("title") + "' trackId=" + std::to_string(standby.getInt("trackId")));
            check(back && standby.getNum("peak") == 0.0 && standby.getNum("beat") < 0.1 &&
                      standby.getInt("votes") == 0 && standby.getStr("event") == "None",
                  "standby telemetry cleared (peak=0, beat decayed, votes=0, event=None)",
                  "beat=" + std::to_string(standby.getNum("beat")).substr(0, 5) +
                  " event=" + standby.getStr("event"));
            check(stSil.schemaErrors == 0, "all standby-phase snapshots matched schema",
                  stSil.schemaErrors ? stSil.firstSchemaError : std::to_string(stSil.samples) + " snapshots");
        }

        // ---- inject track B -> track switch ----
        if (gotA) {
            VizStats stB;
            JValue confirmedB;
            const auto tB0 = Clock::now();
            const bool gotB = injectUntil(e, trackB, 8.0, 20000,
                [](const JValue& s) {
                    return s.getBool("hasTrack") && s.getInt("trackId") >= 0 &&
                           s.getStr("event") == "Confirmed";
                }, &confirmedB, &stB, false, 80);
            const double confirmBMs = msSince(tB0);
            check(gotB, "Track B confirmed after standby (different DB song_id)", fmtMs(confirmBMs));
            if (gotB) {
                check(confirmedB.getInt("trackId") != confirmedA.getInt("trackId"),
                      "trackId switched to a different song",
                      std::to_string(confirmedA.getInt("trackId")) + " -> " + std::to_string(confirmedB.getInt("trackId")));
                check(confirmedB.getStr("title") == "02_quiet_orb" &&
                          confirmedB.getStr("artist").empty() &&
                          confirmedB.getStr("album").empty() &&
                          confirmedB.getStr("coverPath").empty(),
                      "untagged track falls back to filename stem, empty artist/album/cover",
                      "'" + confirmedB.getStr("title") + "'");
                check(confirmedB.getInt("trackId") >= 1, "trackId points to DB song id of 02_quiet_orb",
                      "trackId=" + std::to_string(confirmedB.getInt("trackId")));
            }
        }

        // ---- reset_audio test hook ----
        if (gotA) {
            check(vj_engine_session_reset_audio(e) == 1, "vj_engine_session_reset_audio returns 1");
            JValue rst;
            VizStats stR;
            const bool cleared = waitViz(e, 4000, [](const JValue& s) {
                if (!s.getBool("hasTrack") && s.getStr("status") == "standby") return true;
                return false;
            }, &rst, &stR, 40);
            check(cleared, "reset_audio clears to standby");
            const JValue* rstCand = rst.find("candidate");
            check(cleared && rst.getStr("title").empty() && rst.getInt("trackId") == -1 &&
                      rst.getNum("peak") == 0.0 && rstCand && rstCand->getStr("songName").empty() &&
                      rstCand->getInt("songId") == -1,
                  "reset_audio wipes track/candidate metadata & peak",
                  "title='" + rst.getStr("title") + "' trackId=" + std::to_string(rst.getInt("trackId")));
        }

        // ---- stop + post-stop behaviour ----
        check(vj_engine_session_stop(e) == 1, "session_stop returns 1");
        check(vj_engine_session_running(e) == 0, "session_running()==0 after stop");
        JValue off;
        check(getViz(e, off), "viz snapshot valid after stop");
        check(!off.getBool("running") && !off.getBool("captureActive") &&
                  off.getNum("peak") == 0.0 && off.getStr("status") == "standby",
              "post-stop snapshot: running=false, captureActive=false, peak=0, status=standby");
        check(vj_engine_inject_pcm_s16(e, query.data(), 1000, 1, 44100) == 0,
              "inject after stop returns 0 (accepted frames)");
        check(vj_engine_inject_pcm_f32(e, nullptr, 10, 1, 44100) == 0,
              "inject with NULL pointer returns 0");
        check(vj_engine_session_reset_audio(e) == 0, "reset_audio without session returns 0");
        check(vj_engine_session_stop(e) == 1, "session_stop idempotent after stop");
    }

    // ---- 6C. ProDJ Link metadata fallback + hold/pause semantics ------------
    section("6C. ProDJ Link fallback: show/trim, pause hold, allowAudioHold, clear (Windows parity)");
    {
        check(vj_engine_session_start_ex(e, mainDb.c_str(), nullptr, VJ_ENGINE_SESSION_INJECT_ONLY) == 1,
              "inject-only session started for link fallback tests");
        JValue v;
        VizStats st;
        check(waitViz(e, 3000, [](const JValue& s) { return s.getBool("running") && s.getBool("dbLoaded"); }, &v, &st),
              "session running/dbLoaded");

        // (a) set fallback -> shown immediately (no audio needed); fields trimmed
        check(vj_engine_set_link_fallback(e, "  CDJ FALLBACK TRACK  ", "  DJ Link  ", "  CDJ Album  ",
                                          "/tmp/vj_link_cover.jpg", "P2#123|CDJ FALLBACK TRACK") == 1,
              "vj_engine_set_link_fallback returns 1");
        VizStats stLink;
        JValue lv;
        const auto tLink0 = Clock::now();
        const bool shown = waitViz(e, 1500, [](const JValue& s) {
            return s.getBool("hasTrack") && s.getStr("trackSource") == "link";
        }, &lv, &stLink, 20);
        check(shown, "link fallback shown without any audio (hasTrack=true, trackSource=link)",
              fmtMs(msSince(tLink0)) + " title='" + lv.getStr("title") + "'");
        check(shown && lv.getStr("title") == "CDJ FALLBACK TRACK" && lv.getStr("artist") == "DJ Link" &&
                  lv.getStr("album") == "CDJ Album" &&
                  lv.getStr("coverPath") == "/tmp/vj_link_cover.jpg" &&
                  lv.getStr("key") == "P2#123|CDJ FALLBACK TRACK" &&
                  lv.getInt("trackId") == -1 && lv.getStr("songName").empty() &&
                  lv.getNum("conf") == 0.0 && lv.getStr("status") == "listening",
              "link snapshot: trimmed title/artist/album, coverPath/key echoed, trackId=-1, songName='', conf=0, status=listening",
              "title='" + lv.getStr("title") + "' artist='" + lv.getStr("artist") + "' key='" + lv.getStr("key") + "'");
        check(stLink.schemaErrors == 0, "link-phase snapshots matched schema",
              stLink.schemaErrors ? stLink.firstSchemaError : std::to_string(stLink.samples) + " snapshots");

        // (b) soft pause with no audible audio -> held briefly, then clears to
        //     standby (~1.4 s after the last audible frame / worker start).
        check(vj_engine_set_link_paused(e, 1) == 1, "vj_engine_set_link_paused(1) returns 1");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        JValue pv0;
        getViz(e, pv0, &stLink);
        check(pv0.getBool("hasTrack") && pv0.getStr("trackSource") == "link",
              "pause is not an immediate clear: link still shown 30 ms after set_link_paused(1)");
        JValue pv;
        VizStats stP;
        const auto tp0 = Clock::now();
        const bool pausedCleared = waitViz(e, 3500, [](const JValue& s) {
            return !s.getBool("hasTrack") && s.getStr("status") == "standby";
        }, &pv, &stP, 25);
        const double pausedClearMs = msSince(tp0);
        check(pausedCleared && pv.getStr("trackSource").empty() && pv.getInt("trackId") == -1 &&
                  pv.getStr("title") == "CDJ FALLBACK TRACK",
              "paused without audio: clears to standby after the hold window, title kept for fade",
              fmtMs(pausedClearMs) + " title='" + pv.getStr("title") + "'");
        check(pausedCleared && pausedClearMs <= 3000.0,
              "paused no-audio clear lands within the ~1.4 s hold window", fmtMs(pausedClearMs));
        check(vj_engine_set_link_paused(e, 0) == 1, "vj_engine_set_link_paused(0)");
        check(waitViz(e, 1000, [](const JValue& s) {
                  return s.getBool("hasTrack") && s.getStr("trackSource") == "link";
              }, &lv, &st, 20),
              "paused=0 re-shows the still-valid link fallback");

        // (c) soft pause WITH audible audio -> hold while sound is present,
        //     clear ~1.4 s after the sound stops.
        const auto tone = synthMultiTone(10.0);
        JValue tv;
        VizStats stTone;
        injectUntil(e, tone, 0.20, 700, [](const JValue&) { return false; }, &tv, &stTone, false, 70);
        check(vj_engine_set_link_paused(e, 1) == 1, "pause(1) while audible tone is playing");
        injectUntil(e, tone, 0.0, 700, [](const JValue&) { return false; }, &tv, &stTone, false, 70);
        getViz(e, tv, &stTone);
        check(tv.getBool("hasTrack") && tv.getStr("trackSource") == "link" &&
                  tv.getStr("title") == "CDJ FALLBACK TRACK",
              "paused + audible audio (within 1.4 s): link track is HELD",
              "hasTrack=" + std::string(tv.getBool("hasTrack") ? "true" : "false") +
              " src=" + tv.getStr("trackSource"));
        const auto tc0 = Clock::now();
        JValue cv;
        VizStats stC;
        const bool heldCleared = waitViz(e, 6000, [](const JValue& s) {
            return !s.getBool("hasTrack") && s.getStr("status") == "standby";
        }, &cv, &stC, 40);
        const double heldClearMs = msSince(tc0);
        check(heldCleared, "paused hold: link track clears after audio stops", fmtMs(heldClearMs));
        check(heldCleared && heldClearMs >= 1800.0 && heldClearMs <= 5200.0,
              "paused hold clear timing = audioFresh(1.5 s) + hold(1.4 s) window", fmtMs(heldClearMs));
        vj_engine_set_link_paused(e, 0);
        waitViz(e, 1000, [](const JValue& s) { return s.getBool("hasTrack") && s.getStr("trackSource") == "link"; }, &lv, &st, 20);

        // (d) clear_link_fallback(0) with no audio -> immediate clear (title fade kept)
        check(vj_engine_clear_link_fallback(e, 0) == 1, "vj_engine_clear_link_fallback(0) returns 1");
        JValue clv;
        VizStats stCl;
        const auto td0 = Clock::now();
        const bool clearedNow = waitViz(e, 1000, [](const JValue& s) {
            return !s.getBool("hasTrack") && s.getStr("status") == "standby";
        }, &clv, &stCl, 20);
        check(clearedNow && msSince(td0) < 500.0 && clv.getStr("trackSource").empty() &&
                  clv.getStr("key").empty() && clv.getInt("trackId") == -1 &&
                  clv.getStr("title") == "CDJ FALLBACK TRACK",
              "clear_link_fallback(0): immediate standby, trackSource/key cleared, title kept for fade",
              fmtMs(msSince(td0)));

        // (e) clear_link_fallback(allow_audio_hold=1): a shown link track survives
        //     while audio energy is still audible, then clears after it stops.
        check(vj_engine_set_link_fallback(e, "CDJ HOLD TRACK", "Hold Artist", "", "", "P3#321") == 1 &&
                  waitViz(e, 1000, [](const JValue& s) { return s.getBool("hasTrack") && s.getStr("trackSource") == "link"; }, &lv, &st, 20),
              "fallback re-shown before allowAudioHold test");
        injectUntil(e, tone, 0.20, 650, [](const JValue&) { return false; }, &tv, &stTone, false, 70);
        check(vj_engine_clear_link_fallback(e, 1) == 1, "clear_link_fallback(allow_audio_hold=1) while audible");
        injectUntil(e, tone, 0.0, 700, [](const JValue&) { return false; }, &tv, &stTone, false, 70);
        getViz(e, tv, &stTone);
        check(tv.getBool("hasTrack") && tv.getStr("trackSource") == "link" &&
                  tv.getStr("title") == "CDJ HOLD TRACK",
              "allow_audio_hold=1: link track held while audio is still audible",
              "hasTrack=" + std::string(tv.getBool("hasTrack") ? "true" : "false"));
        const auto te0 = Clock::now();
        JValue ev;
        VizStats stE;
        const bool holdCleared = waitViz(e, 6000, [](const JValue& s) {
            return !s.getBool("hasTrack") && s.getStr("status") == "standby";
        }, &ev, &stE, 40);
        check(holdCleared, "allowAudioHold: clears after audio stops", fmtMs(msSince(te0)));

        // (f) empty title clears the fallback (Windows setter semantics)
        check(vj_engine_set_link_fallback(e, "TEST LINK TRACK", "A", "B", "", "K1") == 1 &&
                  waitViz(e, 1000, [](const JValue& s) { return s.getBool("hasTrack") && s.getStr("trackSource") == "link"; }, &lv, &st, 20),
              "fallback re-shown before empty-title clear test");
        check(vj_engine_set_link_fallback(e, "   ", "ignored", "", "", "") == 1,
              "set_link_fallback with blank title returns 1");
        JValue elv;
        VizStats stEl;
        check(waitViz(e, 800, [](const JValue& s) {
                  return !s.getBool("hasTrack") && s.getStr("status") == "standby";
              }, &elv, &stEl, 20),
              "blank title clears the fallback (standby)");
        check(stEl.schemaErrors == 0, "all 6C snapshots matched schema",
              stEl.schemaErrors ? stEl.firstSchemaError : "ok");
        check(vj_engine_session_stop(e) == 1, "stop link-fallback test session");
    }

    // ---- 6D. ProDJ reference-waveform display matching -----------------------
    section("6D. Reference-waveform display matching (test override drives the same gain math as the beatlink provider)");
    {
        check(vj_engine_session_start_ex(e, mainDb.c_str(), nullptr, VJ_ENGINE_SESSION_INJECT_ONLY) == 1,
              "inject-only session started for reference-waveform tests");
        JValue v;
        VizStats st;
        waitViz(e, 3000, [](const JValue& s) { return s.getBool("running") && s.getBool("dbLoaded"); }, &v, &st);
        const auto tone = synthMultiTone(10.0);

        // baseline: no reference active; inject the tone and let the AGC settle
        injectUntil(e, tone, 0.20, 700, [](const JValue&) { return false; }, &v, &st, false, 70);
        JValue base;
        check(getViz(e, base, &st), "baseline (no reference) snapshot");
        double baseBinMax = 0.0;
        for (const auto& b : base.find("bins")->arr) baseBinMax = std::max(baseBinMax, b.num);
        check(!base.getBool("refActive") && !base.find("reference")->getBool("active") &&
                  base.find("reference")->getNum("low") == 1.0 &&
                  base.find("reference")->getNum("mid") == 1.0 &&
                  base.find("reference")->getNum("high") == 1.0 &&
                  base.getNum("samplePeak") > 0.02 && base.getNum("peak") > 0.05,
              "no reference: refActive=false, gains 1.0, tone audible",
              "samplePeak=" + std::to_string(base.getNum("samplePeak")).substr(0, 5) +
              " peak=" + std::to_string(base.getNum("peak")).substr(0, 5) +
              " binsMax=" + std::to_string(baseBinMax).substr(0, 5));

        // reference low-heavy: 0.9 / 0.3 / 0.1
        check(vj_engine_test_set_reference(e, 1, 0.9f, 0.3f, 0.1f, "P1#999 P2#888") == 1,
              "vj_engine_test_set_reference(1, 0.9, 0.3, 0.1, \"P1#999 P2#888\") returns 1");
        JValue refA;
        VizStats stRef;
        const bool gotRef = injectUntil(e, tone, 0.0, 2200, [](const JValue& s) {
            return s.getBool("refActive") && s.getNum("samplePeak") > 0.02;
        }, &refA, &stRef, false, 70);
        check(gotRef, "reference waveform active: refActive=true");
        if (gotRef) {
            const JValue* rf = refA.find("reference");
            check(rf->getBool("active") && rf->getStr("sig") == "P1#999 P2#888" &&
                      rf->getNum("low") >= 0.35 && rf->getNum("low") <= 64.0 &&
                      rf->getNum("mid") >= 0.35 && rf->getNum("mid") <= 64.0 &&
                      rf->getNum("high") >= 0.35 && rf->getNum("high") <= 64.0,
                  "reference gains computed in [0.35, 64] with signature P1#999 P2#888",
                  "L=" + std::to_string(rf->getNum("low")).substr(0, 6) +
                  " M=" + std::to_string(rf->getNum("mid")).substr(0, 6) +
                  " H=" + std::to_string(rf->getNum("high")).substr(0, 6));
            double refBinMax = 0.0, diff = 0.0;
            double lowMean = 0.0, highMean = 0.0;
            const auto& bb = base.find("bins")->arr;
            const auto& rb = refA.find("bins")->arr;
            for (size_t i = 0; i < rb.size(); ++i) {
                refBinMax = std::max(refBinMax, rb[i].num);
                diff += std::fabs(bb[i].num - rb[i].num);
                if (i < 14) lowMean += rb[i].num;
                if (i >= 33) highMean += rb[i].num;
            }
            lowMean /= 14.0;
            highMean /= 15.0;
            check(refBinMax > 0.05 && refBinMax <= 0.902,
                  "reference display bins stay within the 0.90 headroom ceiling",
                  "max=" + std::to_string(refBinMax).substr(0, 5) + " (baseline " + std::to_string(baseBinMax).substr(0, 5) + ")");
            check(diff > 0.15, "reference gain changes the display bins vs baseline",
                  "sum|delta|=" + std::to_string(diff).substr(0, 6));
            check(lowMean > highMean * 1.5 && lowMean > 0.3,
                  "low-heavy reference (0.9/0.3/0.1) boosts low bands over high bands",
                  "lowMean=" + std::to_string(lowMean).substr(0, 5) +
                  " highMean=" + std::to_string(highMean).substr(0, 5));
            check(!refA.getBool("hasTrack") && refA.getNum("peak") > 0.05 &&
                      refA.getNum("samplePeak") > 0.02,
                  "reference display with audible tone: no false fingerprint lock, peak alive",
                  "hasTrack=" + std::string(refA.getBool("hasTrack") ? "true" : "false"));
        }

        // signature change -> new reference mix (mid-heavy 0.2/0.9/0.6)
        check(vj_engine_test_set_reference(e, 1, 0.2f, 0.9f, 0.6f, "P1#777") == 1,
              "reference signature updated to P1#777 (0.2/0.9/0.6)");
        JValue refB;
        VizStats stRefB;
        const bool gotRefB = injectUntil(e, tone, 0.0, 2200, [](const JValue& s) {
            return s.getBool("refActive") && s.find("reference")->getStr("sig") == "P1#777";
        }, &refB, &stRefB, false, 70);
        check(gotRefB, "reference signature change picked up (P1#777)", "");
        if (gotRefB && gotRef) {
            const JValue* ra = refA.find("reference");
            const JValue* rbn = refB.find("reference");
            const double delta = std::fabs(rbn->getNum("low") - ra->getNum("low")) +
                                 std::fabs(rbn->getNum("mid") - ra->getNum("mid")) +
                                 std::fabs(rbn->getNum("high") - ra->getNum("high"));
            check(delta > 0.05, "per-band gains move toward the new reference targets",
                  "L/M/H " + std::to_string(ra->getNum("low")).substr(0, 5) + "/" +
                  std::to_string(ra->getNum("mid")).substr(0, 5) + "/" + std::to_string(ra->getNum("high")).substr(0, 5) +
                  " -> " + std::to_string(rbn->getNum("low")).substr(0, 5) + "/" +
                  std::to_string(rbn->getNum("mid")).substr(0, 5) + "/" + std::to_string(rbn->getNum("high")).substr(0, 5));
        }

        // reference off -> back to the plain log display bins
        check(vj_engine_test_set_reference(e, 0, 0.f, 0.f, 0.f, nullptr) == 1, "test_set_reference(0)");
        JValue offv;
        VizStats stOff;
        const bool refOff = injectUntil(e, tone, 0.0, 2200, [](const JValue& s) {
            return !s.getBool("refActive") &&
                   !s.find("reference")->getBool("active") &&
                   s.find("reference")->getNum("low") == 1.0 &&
                   s.find("reference")->getNum("mid") == 1.0 &&
                   s.find("reference")->getNum("high") == 1.0;
        }, &offv, &stOff, false, 70);
        check(refOff, "reference off: refActive=false, gains reset to 1.0");
        check(stRef.schemaErrors == 0 && stRefB.schemaErrors == 0 && stOff.schemaErrors == 0,
              "all reference-phase snapshots matched schema",
              stRef.schemaErrors ? stRef.firstSchemaError : "ok");
        check(vj_engine_session_stop(e) == 1, "stop reference-waveform test session");
    }

    // ---- 6E. fingerprint lock overrides link; timeout returns to link --------
    section("6E. Fingerprint lock overrides link fallback; silence timeout releases lock and link returns");
    {
        check(vj_engine_session_start_ex(e, mainDb.c_str(), nullptr, VJ_ENGINE_SESSION_INJECT_ONLY) == 1,
              "inject-only session started for override test");
        JValue v;
        VizStats st;
        waitViz(e, 3000, [](const JValue& s) { return s.getBool("running") && s.getBool("dbLoaded"); }, &v, &st);
        check(vj_engine_set_link_fallback(e, "CDJ LINK OVERRIDE", "CDJ Artist", "CDJ Album", "", "P1#555") == 1,
              "link fallback set before fingerprint injection");
        JValue lv;
        check(waitViz(e, 1200, [](const JValue& s) {
                  return s.getBool("hasTrack") && s.getStr("trackSource") == "link" &&
                         s.getStr("title") == "CDJ LINK OVERRIDE";
              }, &lv, &st, 20),
              "link fallback displayed first");

        VizStats stA;
        JValue fp;
        const auto tf0 = Clock::now();
        const bool gotFp = injectUntil(e, trackA, 8.0, 20000, [](const JValue& s) {
            return s.getBool("hasTrack") && s.getStr("trackSource") == "fingerprint" &&
                   s.getStr("event") == "Confirmed" && s.getInt("trackId") >= 0;
        }, &fp, &stA, false, 80);
        check(gotFp, "fingerprint Confirmed overrides the link fallback", fmtMs(msSince(tf0)));
        if (gotFp) {
            check(fp.getStr("title") == "Test Track Alpha (smoke)" && fp.getInt("trackId") == 2 &&
                      fp.getStr("songName") == "01_signal_anchor" && fp.getStr("key").empty() &&
                      fp.getStr("coverPath").find(".VJVision_covers") != std::string::npos &&
                      fp.getNum("conf") > 0.05,
                  "fingerprint snapshot wins while locked (title/trackId/songName/key=''/cover/conf)",
                  "title='" + fp.getStr("title") + "' trackId=" + std::to_string(fp.getInt("trackId")) +
                  " conf=" + std::to_string(fp.getNum("conf")).substr(0, 5));
            check(stA.sawFingerprintSource, "fingerprint display snapshots carried trackSource=fingerprint");
        }
        // stop injecting: 10 s silence timeout releases the fingerprint lock; the
        // still-valid link fallback must then be shown again (Windows parity).
        JValue back;
        VizStats stBack;
        const auto tb0 = Clock::now();
        const bool returned = waitViz(e, 17000, [](const JValue& s) {
            return s.getBool("hasTrack") && s.getStr("trackSource") == "link" &&
                   s.getStr("title") == "CDJ LINK OVERRIDE";
        }, &back, &stBack, 80);
        const double backMs = msSince(tb0);
        check(returned, "after fingerprint silence timeout the link fallback is displayed again",
              fmtMs(backMs) + " title='" + back.getStr("title") + "'");
        if (returned) {
            check(back.getStr("status") == "listening" && back.getInt("trackId") == -1 &&
                      back.getStr("key") == "P1#555" && back.getNum("conf") == 0.0,
                  "re-shown link snapshot: status=listening, trackId=-1, key restored, conf=0",
                  "status=" + back.getStr("status") + " key='" + back.getStr("key") + "'");
            check(backMs >= 9000.0,
                  "link fallback returned only after the 10 s fingerprint hold/silence timeout",
                  fmtMs(backMs));
        }
        check(vj_engine_clear_link_fallback(e, 0) == 1, "clear link fallback");
        JValue fin;
        VizStats stFin;
        check(waitViz(e, 1200, [](const JValue& s) {
                  return !s.getBool("hasTrack") && s.getStr("status") == "standby";
              }, &fin, &stFin, 30),
              "cleared link fallback -> standby");
        check(stBack.schemaErrors == 0 && stFin.schemaErrors == 0, "6E snapshots matched schema",
              stBack.schemaErrors ? stBack.firstSchemaError : "ok");
        check(vj_engine_session_stop(e) == 1, "stop override test session");
    }

    // ---- 7. lead fixtures (if present) --------------------------------------
    section("7. Lead fixtures integration (macos/tests/fixtures)");
    fs::path fixturesDir;
    if (!fixturesArg.empty()) fixturesDir = fixturesArg;
    else {
        const fs::path cwdCandidate = fs::current_path() / "macos" / "tests" / "fixtures";
        const fs::path srcCandidate = fs::path(__FILE__).parent_path().parent_path().parent_path() / "tests" / "fixtures";
        std::error_code fec;
        if (fs::exists(cwdCandidate / "01_signal_anchor.wav", fec)) fixturesDir = cwdCandidate;
        else if (fs::exists(srcCandidate / "01_signal_anchor.wav", fec)) fixturesDir = srcCandidate;
    }
    if (useFixtures && !fixturesDir.empty() &&
        fs::exists(fixturesDir / "01_signal_anchor.wav") &&
        fs::exists(fixturesDir / "02_quiet_orb.wav") &&
        fs::exists(fixturesDir / "query_anchor_12s.wav")) {
        info("fixtures dir: " + fixturesDir.string());
        // Index copies of the two library tracks only (the fixtures folder also
        // contains query_anchor_12s.wav, which would otherwise match itself).
        const fs::path fxMusic = tmpRoot / "fixtures_music";
        fs::create_directories(fxMusic, ec);
        const bool copied = copyFile(fixturesDir / "01_signal_anchor.wav", fxMusic / "01_signal_anchor.wav") &&
                            copyFile(fixturesDir / "02_quiet_orb.wav", fxMusic / "02_quiet_orb.wav");
        check(copied, "copied lead fixture tracks (not modified) into temp fixtures_music dir");
        const std::string fxDb = (dbDir / "fixtures.db").string();
        check(vj_engine_index_start(e, fxMusic.string().c_str(), fxDb.c_str()) == 1,
              "index_start on lead fixtures library accepted");
        JValue iv;
        double idxMs = 0;
        const bool done = waitIndex(e, 120000, [](const JValue& s) { return !s.getBool("busy"); }, &iv, &idxMs);
        const JValue* ir = iv.find("result");
        check(done && ir && ir->type == JValue::Object && ir->getInt("ok") == 2 && ir->getInt("failed") == 0,
              "lead fixtures indexed: ok=2, failed=0",
              fmtMs(idxMs) + (ir && ir->type == JValue::Object ? (" ok=" + std::to_string(ir->getInt("ok")) + " skipped=" + std::to_string(ir->getInt("skipped"))) : ""));
        if (done && ir && ir->type == JValue::Object && ir->getInt("ok") == 2) {
            // offline query with the lead's 12 s excerpt
            const auto tq0 = Clock::now();
            auto qa = vj::loadAudioFile((fixturesDir / "query_anchor_12s.wav").string());
            auto fps = vj::fingerprintSignal(qa.monoSamples.data(), qa.monoSamples.size(), qa.sampleRate);
            vj::FpDb db;
            bool matched = false;
            int votes = 0;
            std::string name;
            if (db.open(fxDb)) {
                auto hits = db.lookupHashes(fps);
                auto r = vj::alignMatches(fps, hits, (int)fps.size());
                matched = r.matched;
                votes = r.alignedVotes;
                for (const auto& s : db.listSongs()) if (s.songId == r.songId) name = s.songName;
                db.close();
            }
            check(matched && name == "01_signal_anchor", "lead query_anchor_12s.wav aligns to 01_signal_anchor (shared code)",
                  "votes=" + std::to_string(votes) + " name='" + name + "' (" + fmtMs(msSince(tq0)) + ")");

            // injected recognition with the lead's query excerpt in an inject-only session
            check(vj_engine_session_start_ex(e, fxDb.c_str(), nullptr,
                                             VJ_ENGINE_SESSION_INJECT_ONLY) == 1,
                  "fixtures inject-only session started");
            JValue fv;
            VizStats fst;
            const bool fup = waitViz(e, 3000, [](const JValue& s) {
                return s.getBool("running") && s.getBool("dbLoaded");
            }, &fv, &fst);
            check(fup && fv.getInt("songCount") == 2, "fixtures DB loaded in session (songCount=2)");
            JValue fconf;
            const auto tf0 = Clock::now();
            // Loop the 12 s query excerpt; inject slower than the tag track so
            // the 12 s window is mostly a single contiguous excerpt.
            const bool fhit = injectUntil(e, qa.monoSamples, 12.0, 20000,
                [](const JValue& s) {
                    return s.getBool("hasTrack") && s.getStr("event") == "Confirmed";
                }, &fconf, &fst, false, 140);
            check(fhit, "injecting lead query_anchor_12s.wav confirms 01_signal_anchor",
                  fmtMs(msSince(tf0)) + " title='" + fconf.getStr("title") + "' trackId=" + std::to_string(fconf.getInt("trackId")));
            if (fhit) {
                check(fconf.getStr("title") == "01_signal_anchor",
                      "fixture track title falls back to filename stem", "'" + fconf.getStr("title") + "'");
            }
            check(fst.schemaErrors == 0, "fixture session snapshots matched schema",
                  fst.schemaErrors ? fst.firstSchemaError : std::to_string(fst.samples) + " snapshots");
            vj_engine_session_stop(e);
        }
    } else {
        info("lead fixtures not found / disabled — skipping section 7");
    }

    // ---- 8. logs + destroy ---------------------------------------------------
    section("8. Logs + destroy");
    {
        char* raw = vj_engine_drain_logs_json(e);
        JValue logs;
        std::string err;
        const bool ok = parseJson(raw, logs, err);
        check(ok && logs.type == JValue::Array && !logs.arr.empty(),
              "vj_engine_drain_logs_json returns non-empty JSON string array",
              ok ? std::to_string(logs.arr.size()) + " lines" : err);
        if (ok && logs.type == JValue::Array) {
            int confirmedLines = 0, captureErrLines = 0, silenceLines = 0;
            int refLines = 0, linkTrackLines = 0, linkClearedLines = 0;
            for (const auto& l : logs.arr) {
                if (l.type != JValue::String) continue;
                if (l.str.find("CONFIRMED:") != std::string::npos) ++confirmedLines;
                if (l.str.find("audio capture unavailable") != std::string::npos) ++captureErrLines;
                if (l.str.find("Silence timeout") != std::string::npos) ++silenceLines;
                if (l.str.find("reference waveform matched: P1#999 P2#888(gain L") != std::string::npos) ++refLines;
                if (l.str.find("reference waveform matched: P1#777(gain L") != std::string::npos) ++refLines;
                if (l.str.find("ProDJ Link track: 'CDJ FALLBACK TRACK' / DJ Link") != std::string::npos) ++linkTrackLines;
                if (l.str.find("ProDJ Link track cleared (paused, silent >1.4 s).") != std::string::npos) ++linkClearedLines;
            }
            check(confirmedLines >= 1, "log stream contains CONFIRMED line(s)", std::to_string(confirmedLines));
            check(captureErrLines >= 1, "log stream contains capture-unavailable line", std::to_string(captureErrLines));
            check(silenceLines >= 1, "log stream contains silence-timeout line", std::to_string(silenceLines));
            check(refLines >= 2, "log stream contains both reference-waveform matched lines (P1#999 P2#888, P1#777)", std::to_string(refLines));
            check(linkTrackLines >= 1, "log stream contains ProDJ Link track line", std::to_string(linkTrackLines));
            check(linkClearedLines >= 2, "log stream contains ProDJ Link held-track cleared line(s)", std::to_string(linkClearedLines));
            if (logs.arr.size() > 0) info("last log: " + logs.arr.back().str);
        }
        vj_engine_free_string(raw);
        raw = vj_engine_drain_logs_json(e);
        JValue logs2;
        const bool ok2 = parseJson(raw, logs2, err);
        check(ok2 && logs2.type == JValue::Array && logs2.arr.empty(),
              "second drain returns [] (queue cleared)");
        vj_engine_free_string(raw);
        check(vj_engine_index_snapshot_json(nullptr) != nullptr, "NULL engine queries do not crash (index)");
        check(vj_engine_viz_snapshot_json(nullptr) != nullptr, "NULL engine queries do not crash (viz)");
        check(vj_engine_list_devices_json() != nullptr, "list_devices_json returns document");
    }
    vj_engine_destroy(e);
    check(true, "vj_engine_destroy completed");

    // ---- summary -------------------------------------------------------------
    const double totalMs = msSince(tAll);
    std::printf("\n==================================================\n");
    std::printf("RESULT: %d passed, %d failed  (total %.1f s)\n", g_pass, g_fail, totalMs / 1000.0);
    std::printf("temp dir: %s%s\n", tmpRoot.string().c_str(), keep ? " (kept)" : " (removed)");
    std::printf("==================================================\n");
    if (!keep) {
        std::error_code rec;
        fs::remove_all(tmpRoot, rec);
    }
    return g_fail == 0 ? 0 : 1;
}
