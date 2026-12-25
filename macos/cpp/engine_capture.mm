// VJVision 3.0 — macOS CoreAudio/AVFoundation input capture.
//
// Objective-C++ (.mm): CoreAudio HAL for device enumeration, AVFoundation for
// microphone TCC authorisation, AVAudioEngine input tap for audio.  The tap
// block (realtime thread) only downmixes channels and pushes mono float to a
// lock-free SPSC queue; a pump thread hands blocks to the session worker,
// which resamples to 44.1 kHz and writes the shared recognition ring buffer.
//
// There is no wasapi-style render loopback on macOS: the DJ mix must arrive
// through a virtual INPUT device (BlackHole 2ch, Loopback Audio, …) or a
// physical input.  Every device here is an input device; isLoopback=false.

#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include "engine_capture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace vjmac {

namespace {

std::string cfStringToUtf8(CFStringRef s) {
    if (!s) return {};
    CFIndex len = CFStringGetLength(s);
    if (len <= 0) return {};
    CFIndex maxBytes = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out((size_t)maxBytes, '\0');
    if (!CFStringGetCString(s, out.data(), maxBytes, kCFStringEncodingUTF8)) return {};
    out.resize(std::strlen(out.c_str()));
    return out;
}

// Returns a +1 retained CFString for a device property, or nullptr.
CFStringRef copyDeviceString(AudioObjectID dev, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    OSStatus st = AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, &value);
    if (st != noErr || !value) return nullptr;
    return value;
}

AudioDeviceID defaultInputDevice() {
    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDefaultInputDevice,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr,
                                   &size, &dev) != noErr)
        return kAudioObjectUnknown;
    return dev;
}

std::vector<AudioDeviceID> allDeviceIds() {
    std::vector<AudioDeviceID> ids;
    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDevices,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0,
                                       nullptr, &size) != noErr || size == 0)
        return ids;
    ids.resize(size / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr,
                                   &size, ids.data()) != noErr)
        ids.clear();
    return ids;
}

// Total input channels of a device (0 = not an input device).
int inputChannelCount(AudioDeviceID dev) {
    AudioObjectPropertyAddress addr{kAudioDevicePropertyStreamConfiguration,
                                    kAudioDevicePropertyScopeInput,
                                    kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, nullptr, &size) != noErr ||
        size == 0)
        return 0;
    std::vector<uint8_t> raw(size);
    AudioBufferList* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, list) != noErr)
        return 0;
    int total = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i)
        total += (int)list->mBuffers[i].mNumberChannels;
    return total;
}

double nominalSampleRate(AudioDeviceID dev) {
    AudioObjectPropertyAddress addr{kAudioDevicePropertyNominalSampleRate,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    Float64 rate = 0.0;
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, &rate) != noErr)
        return 0.0;
    return (double)rate;
}

std::string deviceUidForId(AudioDeviceID dev) {
    CFStringRef s = copyDeviceString(dev, kAudioDevicePropertyDeviceUID);
    std::string out = s ? cfStringToUtf8(s) : std::string();
    if (s) CFRelease(s);
    return out;
}

std::string deviceNameForId(AudioDeviceID dev) {
    CFStringRef s = copyDeviceString(dev, kAudioObjectPropertyName);
    std::string out = s ? cfStringToUtf8(s) : std::string();
    if (s) CFRelease(s);
    if (out.empty()) out = "Audio Input";
    return out;
}

AudioDeviceID deviceIdForUid(const std::string& uid) {
    for (AudioDeviceID dev : allDeviceIds()) {
        if (deviceUidForId(dev) == uid && inputChannelCount(dev) > 0) return dev;
    }
    return kAudioObjectUnknown;
}

} // namespace

// ---------------------------------------------------------------------------
// Device enumeration / permission
// ---------------------------------------------------------------------------

std::vector<CaptureDeviceInfo> listInputDevices() {
    std::vector<CaptureDeviceInfo> out;
    try {
        const AudioDeviceID def = defaultInputDevice();
        int idx = 0;
        for (AudioDeviceID dev : allDeviceIds()) {
            int ch = inputChannelCount(dev);
            if (ch <= 0) continue;               // output-only device
            CaptureDeviceInfo info;
            info.index = idx++;
            info.id = deviceUidForId(dev);
            if (info.id.empty()) info.id = "coreaudio:" + std::to_string((unsigned)dev);
            info.name = deviceNameForId(dev);
            info.isDefault = (dev == def);
            info.channels = ch;
            info.sampleRate = nominalSampleRate(dev);
            out.push_back(std::move(info));
        }
    } catch (...) {
        // Enumeration must never throw into the C API.
    }
    return out;
}

int micAuthorizationStatus() {
    @autoreleasepool {
        AVAuthorizationStatus st =
            [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
        switch (st) {
            case AVAuthorizationStatusNotDetermined: return 0;
            case AVAuthorizationStatusRestricted:    return 1;
            case AVAuthorizationStatusDenied:        return 2;
            case AVAuthorizationStatusAuthorized:    return 3;
            default:                                 return -1;
        }
    }
}

bool requestMicAccess(double timeoutSeconds) {
    const int st = micAuthorizationStatus();
    if (st == 3) return true;
    if (st == 1 || st == 2) return false;
    if (timeoutSeconds <= 0.0) timeoutSeconds = 30.0;

    @autoreleasepool {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block BOOL granted = NO;
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                                 completionHandler:^(BOOL g) {
                                     granted = g;
                                     dispatch_semaphore_signal(sem);
                                 }];
        dispatch_time_t deadline = dispatch_time(
            DISPATCH_TIME_NOW, (int64_t)(timeoutSeconds * 1e9));
        long waited = dispatch_semaphore_wait(sem, deadline);
        if (waited != 0) return false; // timed out — user never answered
        return granted == YES;
    }
}

// ---------------------------------------------------------------------------
// AudioCapture
// ---------------------------------------------------------------------------

struct AudioCapture::Impl {
    static constexpr size_t kQCap = 1u << 18; // 262144 mono frames (~5.5 s @48k)

    std::vector<float> queue;
    std::atomic<size_t> head{0};   // producer index (tap thread)
    std::atomic<size_t> tail{0};   // consumer index (pump thread)
    std::atomic<bool> stop{false};
    std::atomic<bool> lost{false};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> dropped{0};

    AVAudioEngine* engine = nil;
    AVAudioInputNode* input = nil;
    id observer = nil;

    CaptureSink* sink = nullptr;
    std::thread pump;
    std::string deviceName;
    std::string deviceUid;
    double sampleRate = 0.0;
    int channels = 0;

    // Called on the realtime tap thread: lock-free push.
    bool push(const float* src, size_t n) {
        const size_t h = head.load(std::memory_order_relaxed);
        const size_t t = tail.load(std::memory_order_acquire);
        if (h - t + n > kQCap) {
            dropped.fetch_add((uint64_t)n, std::memory_order_relaxed);
            return false;
        }
        for (size_t i = 0; i < n; ++i) queue[(h + i) & (kQCap - 1)] = src[i];
        head.store(h + n, std::memory_order_release);
        return true;
    }

    size_t pop(float* dst, size_t max) {
        const size_t t = tail.load(std::memory_order_relaxed);
        const size_t h = head.load(std::memory_order_acquire);
        if (h == t) return 0;
        const size_t n = std::min(h - t, max);
        for (size_t i = 0; i < n; ++i) dst[i] = queue[(t + i) & (kQCap - 1)];
        tail.store(t + n, std::memory_order_release);
        return n;
    }
};

AudioCapture::AudioCapture() = default;
AudioCapture::~AudioCapture() { stop(); }

bool AudioCapture::startImpl(const std::string& deviceUid, CaptureSink* sink,
                             std::string* error) {
    Impl* im = impl_;
    im->sink = sink;

    // ---- resolve the device (before touching TCC: a bogus UID should fail
    // fast with a precise message and never show a permission prompt) ------
    AudioDeviceID devId = kAudioObjectUnknown;
    std::string devName, devUid;
    if (!deviceUid.empty()) {
        for (const auto& d : listInputDevices()) {
            if (d.id == deviceUid) {
                devId = deviceIdForUid(deviceUid);
                devName = d.name;
                devUid = d.id;
                break;
            }
        }
        if (devId == kAudioObjectUnknown) {
            if (error)
                *error = "audio input device not found (unplugged, or wrong UID): " + deviceUid;
            return false;
        }
    } else {
        devId = defaultInputDevice();
        if (devId == kAudioObjectUnknown || inputChannelCount(devId) <= 0) {
            if (error)
                *error = "no audio input device available (no default input device)";
            return false;
        }
        devName = deviceNameForId(devId);
        devUid = deviceUidForId(devId);
    }

    // ---- microphone permission (AVFoundation TCC) ------------------------
    int auth = micAuthorizationStatus();
    if (auth == 0) {
        // Ask now; the system prompt appears once.  The worker thread blocks
        // (not the main thread) up to 30 s while the user answers.
        const bool granted = requestMicAccess(30.0);
        auth = micAuthorizationStatus();
        if (granted && auth != 3) auth = 3;
    }
    if (auth != 3) {
        if (error)
            *error = "microphone permission not granted (AVFoundation status=" +
                     std::to_string(auth) +
                     "). Allow microphone access for this app in System Settings > "
                     "Privacy & Security > Microphone, then start the session "
                     "again. PCM injection works without permission.";
        return false;
    }

    // ---- AVAudioEngine input tap -----------------------------------------
    AVAudioEngine* engine = [[AVAudioEngine alloc] init];
    AVAudioInputNode* input = engine.inputNode;
    if (!input) {
        if (error) *error = "AVAudioEngine has no input node";
        return false;
    }
    im->engine = engine;
    im->input = input;

    // Select the requested device.  Modern path: AUAudioUnit -setDeviceID:error:;
    // fallback: AUHAL kAudioOutputUnitProperty_CurrentDevice on the raw AudioUnit.
    BOOL selected = NO;
    NSError* nsErr = nil;
    AUAudioUnit* auAudio = input.AUAudioUnit;
    if (auAudio && [auAudio respondsToSelector:@selector(setDeviceID:error:)]) {
        selected = [auAudio setDeviceID:devId error:&nsErr];
    }
    if (!selected) {
        AudioUnit au = input.audioUnit;
        if (au != nullptr) {
            OSStatus st = AudioUnitSetProperty(
                au, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global,
                0, &devId, sizeof(devId));
            selected = (st == noErr);
            if (!selected && error && error->empty())
                *error = "cannot select audio input device (AudioUnitSetProperty OSStatus=" +
                         std::to_string((int)st) + ")";
        }
    }
    if (!selected) {
        if (error && error->empty()) {
            *error = "cannot select audio input device";
            if (nsErr) *error += std::string(": ") + [[nsErr localizedDescription] UTF8String];
        }
        return false;
    }

    AVAudioFormat* fmt = [input outputFormatForBus:0];
    if (!fmt || fmt.sampleRate <= 0 || fmt.channelCount == 0) {
        if (error) *error = "input device reported an invalid audio format";
        return false;
    }
    if (fmt.commonFormat != AVAudioPCMFormatFloat32) {
        if (error)
            *error = "unsupported input format (AVAudioEngine did not expose Float32 PCM)";
        return false;
    }

    im->deviceName = devName;
    im->deviceUid = devUid;
    im->sampleRate = (double)fmt.sampleRate;
    im->channels = (int)fmt.channelCount;

    // Tap: downmix all channels to mono and push into the SPSC queue.
    Impl* rawImpl = im;
    @try {
        [input installTapOnBus:0
                    bufferSize:1024
                        format:nil
                         block:^(AVAudioPCMBuffer* buffer, AVAudioTime* when) {
                             (void)when;
                             if (!buffer || buffer.frameLength == 0) return;
                             AVAudioChannelCount ch = buffer.format.channelCount;
                             if (ch == 0 || !buffer.floatChannelData) return;
                             const AVAudioFrameCount n = buffer.frameLength;
                             const float* const* chans = buffer.floatChannelData;
                             const bool interleaved = buffer.format.isInterleaved != NO;
                             float mono[2048];
                             AVAudioFrameCount i = 0;
                             while (i < n) {
                                 const AVAudioFrameCount take =
                                     std::min<AVAudioFrameCount>(n - i, 2048);
                                 if (interleaved) {
                                     const float* d = chans[0] + (size_t)i * ch;
                                     for (AVAudioFrameCount k = 0; k < take; ++k) {
                                         float s = 0.f;
                                         for (AVAudioChannelCount c = 0; c < ch; ++c)
                                             s += d[(size_t)k * ch + c];
                                         mono[k] = s / (float)ch;
                                     }
                                 } else {
                                     for (AVAudioFrameCount k = 0; k < take; ++k) {
                                         float s = 0.f;
                                         for (AVAudioChannelCount c = 0; c < ch; ++c)
                                             s += chans[c][i + k];
                                         mono[k] = s / (float)ch;
                                     }
                                 }
                                 rawImpl->push(mono, (size_t)take);
                                 i += take;
                             }
                         }];
    } @catch (NSException* ex) {
        if (error)
            *error = std::string("AVAudioEngine installTap failed: ") +
                     (ex.reason ? [ex.reason UTF8String] : "unknown");
        return false;
    }

    // Device unplug / default-device change -> flag the capture as lost; the
    // pump thread reports onCaptureError() once and the worker fades to standby.
    im->observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVAudioEngineConfigurationChangeNotification
                    object:engine
                     queue:nil
                usingBlock:^(NSNotification* note) {
                    (void)note;
                    rawImpl->lost.store(true, std::memory_order_release);
                }];

    @try {
        [engine prepare];
        NSError* startErr = nil;
        if (![engine startAndReturnError:&startErr]) {
            if (error) {
                *error = "AVAudioEngine failed to start";
                if (startErr)
                    *error += std::string(": ") + [[startErr localizedDescription] UTF8String];
            }
            return false;
        }
    } @catch (NSException* ex) {
        if (error)
            *error = std::string("AVAudioEngine start failed: ") +
                     (ex.reason ? [ex.reason UTF8String] : "unknown");
        return false;
    }

    im->running.store(true, std::memory_order_release);
    return true;
}

bool AudioCapture::start(const std::string& deviceUid, CaptureSink* sink,
                         std::string* error) {
    if (error) error->clear();
    stop();
    if (!sink) {
        if (error) *error = "internal error: null capture sink";
        return false;
    }
    impl_ = new Impl();
    impl_->queue.resize(Impl::kQCap);
    bool ok = false;
    @autoreleasepool {
        @try {
            ok = startImpl(deviceUid, sink, error);
        } @catch (NSException* ex) {
            if (error)
                *error = std::string("AVAudioEngine exception: ") +
                         (ex.reason ? [ex.reason UTF8String] : "unknown");
            ok = false;
        } @catch (...) {
            if (error) *error = "unknown exception while starting audio capture";
            ok = false;
        }
    }
    if (!ok) {
        stop();
        return false;
    }
    impl_->pump = std::thread([this] { pumpLoop(); });
    return true;
}

void AudioCapture::pumpLoop() {
    Impl* im = impl_;
    std::vector<float> buf(4096);
    bool errReported = false;
    while (!im->stop.load(std::memory_order_acquire)) {
        const size_t n = im->pop(buf.data(), buf.size());
        if (n > 0) {
            if (im->sink) im->sink->onCaptureBlock(buf.data(), n, (int)im->sampleRate);
            continue;
        }
        if (!errReported && im->lost.load(std::memory_order_acquire)) {
            errReported = true;
            if (im->sink)
                im->sink->onCaptureError(
                    "audio input device configuration changed or the device was "
                    "lost; capture stopped (restart the session to reconnect). "
                    "PCM injection still works.");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

void AudioCapture::stop() {
    if (!impl_) return;
    Impl* im = impl_;
    im->stop.store(true, std::memory_order_release);
    @autoreleasepool {
        @try {
            if (im->observer) {
                [[NSNotificationCenter defaultCenter] removeObserver:im->observer];
                im->observer = nil;
            }
            if (im->input) [im->input removeTapOnBus:0];
            if (im->engine) [im->engine stop];
        } @catch (NSException* ex) {
            (void)ex; // teardown must never throw
        } @catch (...) {
        }
        im->input = nil;
        im->engine = nil;
    }
    if (im->pump.joinable()) im->pump.join();
    im->running.store(false, std::memory_order_release);
    delete im;
    impl_ = nullptr;
}

bool AudioCapture::active() const {
    return impl_ && impl_->running.load(std::memory_order_acquire) &&
           !impl_->lost.load(std::memory_order_acquire);
}

bool AudioCapture::deviceLost() const {
    return impl_ && impl_->lost.load(std::memory_order_acquire);
}

std::string AudioCapture::deviceName() const {
    return impl_ ? impl_->deviceName : std::string();
}

std::string AudioCapture::deviceUid() const {
    return impl_ ? impl_->deviceUid : std::string();
}

double AudioCapture::sampleRate() const {
    return impl_ ? impl_->sampleRate : 0.0;
}

int AudioCapture::channels() const {
    return impl_ ? impl_->channels : 0;
}

} // namespace vjmac
