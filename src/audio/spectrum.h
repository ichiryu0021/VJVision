// Streaming spectrum analyzer for visualization.
//
// The viz worker polls the recognition ring buffer ~30 times per second and
// hands over the most recent FFT_SIZE samples. Each window is Hann-windowed
// and rFFT'd into two band layouts:
//   * outBins: VIZ_SPECTRUM_BINS log-spaced bands 30 Hz..16 kHz, dBFS mapped
//     with a wide window (-85 dBFS→0 .. -10 dBFS→1) + slow AGC. This feeds the
//     log-frequency spectrum display, so quiet high bands stay visible.
//   * rawOut: legacy Mel bands 30 Hz..Nyquist, old -65..-10 dBFS map, pre-AGC.
//     Kept unchanged for BeatTracker's tuned low-band flux logic.
//   * logRawOut: pre-AGC copy of the log bands (ProDJ reference-waveform
//     display level matching).
// Peak-hold/smoothing is left to the renderer (QML side).
#pragma once
#include "../viz/viz_events.h"
#include <cstdint>
#include <vector>

namespace vj {

class SpectrumAnalyzer {
public:
    SpectrumAnalyzer(int sampleRate = 44100);

    // Analyze one window (expects FFT_SIZE samples; shorter inputs are
    // zero-padded at the front). Writes VIZ_SPECTRUM_BINS log-band values
    // 0..1 to outBins (post-AGC). rawOut (optional) receives legacy Mel bands
    // pre-AGC for BeatTracker; logRawOut (optional) receives log bands pre-AGC.
    void analyze(const float* samples, size_t n, float* outBins,
                 float* rawOut = nullptr, float* logRawOut = nullptr);

    static constexpr int FFT_SIZE = 2048;
    // Zero-padded FFT used only for the log display bands. 2048-point bins are
    // 21.5 Hz wide at 44.1 kHz, so the first log bands (3-10 Hz wide) used to
    // share the same FFT bin and produced identical flat-topped bars. Padding
    // the same Hann-windowed frame to 8192 interpolates the low bands without
    // adding window latency; BeatTracker's Mel rawOut still uses FFT_SIZE.
    static constexpr int DISP_FFT_SIZE = 8192;

    void reset();

private:
    int sr_;
    std::vector<int> binStart_;   // FFT bin range per Mel band (rawOut / beat)
    std::vector<int> binEnd_;
    std::vector<int> logStart_;   // FFT bin range per log band (outBins)
    std::vector<int> logEnd_;
    float gain_ = 1.f;           // slow AGC for visual normalization
    std::vector<double> windowedBuf_;  // reused across analyze() calls
    std::vector<double> dispBuf_;      // zero-padded FFT_SIZE -> DISP_FFT_SIZE
};

} // namespace vj
