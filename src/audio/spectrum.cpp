#include "spectrum.h"
#include "../../third_party/pffft/pffft.h"

#include <algorithm>
#include <cmath>

namespace vj {

static constexpr double PI = 3.14159265358979323846;

static inline double hzToMel(double f) { return 2595.0 * std::log10(1.0 + f / 700.0); }
static inline double melToHz(double m) { return 700.0 * (std::pow(10.0, m / 2595.0) - 1.0); }

SpectrumAnalyzer::SpectrumAnalyzer(int sampleRate) : sr_(sampleRate) {
    // Mel-spaced band edges → FFT bin indices.
    const double minHz = 30.0;
    const double maxHz = (double)sr_ / 2.0;
    const double minMel = hzToMel(minHz);
    const double maxMel = hzToMel(maxHz);
    const int nBins = VIZ_SPECTRUM_BINS;
    binStart_.resize(nBins);
    binEnd_.resize(nBins);
    for (int b = 0; b < nBins; ++b) {
        double f0 = melToHz(minMel + (maxMel - minMel) * (double)b / nBins);
        double f1 = melToHz(minMel + (maxMel - minMel) * (double)(b + 1) / nBins);
        int i0 = std::max(1, (int)std::floor(f0 * FFT_SIZE / sr_));
        int i1 = std::max(i0 + 1, (int)std::ceil(f1 * FFT_SIZE / sr_));
        i1 = std::min(i1, FFT_SIZE / 2);
        binStart_[b] = i0;
        binEnd_[b] = i1;
    }
    // Log-spaced display bands: equal octave width 30 Hz..16 kHz (the exact
    // range/ticks drawn by the UI: 30 60 120 250 500 1K 2K 4K 8K 16K).
    logStart_.resize(nBins);
    logEnd_.resize(nBins);
    const double logMinHz = 30.0;
    const double logMaxHz = 16000.0;
    for (int b = 0; b < nBins; ++b) {
        double f0 = logMinHz * std::pow(logMaxHz / logMinHz, (double)b / nBins);
        double f1 = logMinHz * std::pow(logMaxHz / logMinHz, (double)(b + 1) / nBins);
        int i0 = std::max(1, (int)std::floor(f0 * DISP_FFT_SIZE / sr_));
        int i1 = std::max(i0 + 1, (int)std::ceil(f1 * DISP_FFT_SIZE / sr_));
        i1 = std::min(i1, DISP_FFT_SIZE / 2);
        logStart_[b] = i0;
        logEnd_[b] = i1;
    }
}

void SpectrumAnalyzer::reset() { gain_ = 1.f; }

void SpectrumAnalyzer::analyze(const float* samples, size_t n, float* outBins,
                               float* rawOut, float* logRawOut) {
    if ((int)windowedBuf_.size() != FFT_SIZE) windowedBuf_.assign(FFT_SIZE, 0.0);
    else std::fill(windowedBuf_.begin(), windowedBuf_.end(), 0.0);
    size_t take = std::min(n, (size_t)FFT_SIZE);
    // Newest samples at the tail (zero-pad at front when not enough).
    size_t offset = FFT_SIZE - take;
    for (size_t i = 0; i < take; ++i) {
        double w = 0.5 - 0.5 * std::cos(2.0 * PI * (double)(i + offset) / (FFT_SIZE - 1));
        windowedBuf_[i + offset] = (double)samples[i] * w;
    }
    auto spec = vjfft::rfft(windowedBuf_.data(), FFT_SIZE);

    // Zero-pad the SAME 2048-sample Hann frame to 8192 points for the display
    // bands. Peak magnitude is still A*FFT_SIZE/2 (the zeros add nothing to the
    // sum), so the dB normalization below stays 2/FFT_SIZE; only the frequency
    // sampling gets 4x finer, which separates the low log bands that used to
    // share one 21.5 Hz bin.
    if ((int)dispBuf_.size() != DISP_FFT_SIZE) dispBuf_.assign(DISP_FFT_SIZE, 0.0);
    std::fill(dispBuf_.begin(), dispBuf_.end(), 0.0);
    std::copy(windowedBuf_.begin(), windowedBuf_.end(), dispBuf_.begin());
    auto specDisp = vjfft::rfft(dispBuf_.data(), DISP_FFT_SIZE);

    // ── visual log bands: 30 Hz..16 kHz, -85..-10 dBFS wide window ─────────
    // Real music high bands sit around -60..-80 dBFS while bass is near -15,
    // so the old -65 dBFS floor zeroed everything above ~1 kHz. The wider
    // window keeps quiet highs visible; AGC still lifts the loudest band to
    // ~0.85. rawOut below stays on the old Mel/-65 dB map so BeatTracker sees
    // exactly the same onset signal as before.
    float logPre[VIZ_SPECTRUM_BINS];
    float bandMax = 0.f;
    for (int b = 0; b < VIZ_SPECTRUM_BINS; ++b) {
        double power = 0.0;
        int cnt = 0;
        for (int i = logStart_[b]; i < logEnd_[b]; ++i) {
            power += specDisp[i].real() * specDisp[i].real() + specDisp[i].imag() * specDisp[i].imag();
            ++cnt;
        }
        power /= std::max(1, cnt);
        float mag = (float)(std::sqrt(power) * 2.0 / FFT_SIZE);
        float db = 20.f * std::log10(std::max(mag, 1e-7f));
        float v = std::clamp((db + 85.f) / 75.f, 0.f, 1.f); // -85→0, -10 dBFS→1
        logPre[b] = v;
        if (logRawOut) logRawOut[b] = v;
        if (v > bandMax) bandMax = v;
    }

    // ── legacy Mel bands pre-AGC (unchanged): BeatTracker + ref gains ───────
    if (rawOut) {
        for (int b = 0; b < VIZ_SPECTRUM_BINS; ++b) {
            double power = 0.0;
            int cnt = 0;
            for (int i = binStart_[b]; i < binEnd_[b]; ++i) {
                power += spec[i].real() * spec[i].real() + spec[i].imag() * spec[i].imag();
                ++cnt;
            }
            power /= std::max(1, cnt);
            float mag = (float)(std::sqrt(power) * 2.0 / FFT_SIZE);
            float db = 20.f * std::log10(std::max(mag, 1e-7f));
            rawOut[b] = std::clamp((db + 65.f) / 55.f, 0.f, 1.f); // -65→0, -10→1
        }
    }

    // Slow AGC: drive the loudest band toward ~0.85 with fast attack /
    // slow release so quiet passages stay visible without sticking.
    float target = std::min(4.0f, 0.85f / std::max(bandMax, 0.10f));
    if (target > gain_) gain_ += (target - gain_) * 0.2f;
    else                gain_ += (target - gain_) * 0.02f;
    for (int b = 0; b < VIZ_SPECTRUM_BINS; ++b)
        outBins[b] = std::clamp(logPre[b] * gain_, 0.f, 1.f);
    // Headroom guard: if AGC lag / a sudden loud onset clamps several bands at
    // 1.0 they would all draw the same capped log-height bar. Scale the whole
    // frame by one factor instead of clipping individual bands, so the top
    // stays below the ceiling and keeps its relative differences.
    float outMax = 0.f;
    for (int b = 0; b < VIZ_SPECTRUM_BINS; ++b) outMax = std::max(outMax, outBins[b]);
    if (outMax > 0.94f) {
        const float f = 0.94f / outMax;
        for (int b = 0; b < VIZ_SPECTRUM_BINS; ++b) outBins[b] *= f;
    }
}

} // namespace vj
