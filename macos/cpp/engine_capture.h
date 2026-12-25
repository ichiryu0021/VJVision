// VJVision 3.0 macOS audio capture — internal C++ interface.
//
// Implemented in engine_capture.mm (Objective-C++: CoreAudio HAL enumeration,
// AVFoundation microphone authorisation, AVAudioEngine input tap).
// Not part of the public C API (engine_mac.h); engine_core.cpp is the only
// consumer.
//
// Data flow:
//   AVAudioEngine input tap (realtime thread)
//      -> downmix all channels to mono float
//      -> lock-free SPSC queue
//   pump thread (this class)
//      -> CaptureSink::onCaptureBlock(mono, frames, deviceSampleRate)
//            (engine_core.cpp: linear resample to 44.1 kHz -> RingBuffer)
//
// On macOS there is NO CoreAudio/wasapi-style render loopback.  A "loopback"
// source is a virtual INPUT device such as BlackHole 2ch / Loopback Audio;
// it shows up in listInputDevices() like any other microphone.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vjmac {

struct CaptureDeviceInfo {
    int index = 0;          // volatile array position (display / legacy)
    std::string id;         // stable CoreAudio device UID -> device_id
    std::string name;       // human-friendly device name
    bool isDefault = false; // system default input device
    int channels = 0;       // input channels
    double sampleRate = 0.0;// nominal sample rate
};

// Input-capable CoreAudio devices, in system enumeration order.  Does not
// require microphone permission.  Never throws.
std::vector<CaptureDeviceInfo> listInputDevices();

// 0 = notDetermined, 1 = restricted, 2 = denied, 3 = authorized, -1 = unknown.
int micAuthorizationStatus();

// Blocks the calling thread (NOT the main thread in a GUI app) until the user
// answers the system microphone prompt or `timeoutSeconds` expires (<= 0 -> 30).
// Returns true when access is granted.
bool requestMicAccess(double timeoutSeconds);

// Receives non-realtime capture blocks on the pump thread.  Implementations
// must not block for long (ring write + resampling only).
class CaptureSink {
public:
    virtual ~CaptureSink() = default;
    // mono: `frames` mono float samples at `sampleRate` (device rate, e.g.
    // 48000 / 44100).  The buffer is only valid for the duration of the call.
    virtual void onCaptureBlock(const float* mono, size_t frames, int sampleRate) = 0;
    // Called once if a running device is lost/configuration-changed.
    virtual void onCaptureError(const std::string& message) = 0;
};

class AudioCapture {
public:
    AudioCapture();
    ~AudioCapture();
    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Opens `deviceUid` ("" -> system default input) and starts the audio
    // engine.  Blocks until started or failed.  On failure returns false and
    // fills `error` with a user-presentable reason (device missing, permission
    // denied, format error, ...).  Never throws / never crashes on bad input.
    bool start(const std::string& deviceUid, CaptureSink* sink, std::string* error);

    // Stops the tap/engine, joins the pump thread, releases resources.
    // Idempotent; safe to call when never started.
    void stop();

    // True while the engine runs and the device has not been lost.
    bool active() const;
    bool deviceLost() const;

    std::string deviceName() const;
    std::string deviceUid() const;
    double sampleRate() const;
    int channels() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;

    bool startImpl(const std::string& deviceUid, CaptureSink* sink, std::string* error);
    void pumpLoop();
};

} // namespace vjmac
