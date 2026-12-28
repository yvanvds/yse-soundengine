#pragma once
#include <cmath>
#include "dsp/buffer.hpp"
#include "headers/constants.hpp"

// Shared test helpers for buffer construction and comparison.
// Phases 3+ include this header as "support/audio_helpers.hpp"
// (Tests/ must be on the include path).

namespace TestHelpers {

  // Temporarily force YSE::SAMPLERATE, restoring it on scope exit — the unit
  // test stand-in for a system::close()/init() cycle at a different device
  // rate (issues #634/#637). Safe here: the unit-test process runs its cases
  // one at a time and the engine's audio stream is paused (see
  // support/null_device.hpp), so nothing reads the global concurrently.
  struct ScopedSampleRate {
    UInt saved;
    explicit ScopedSampleRate(UInt rate) : saved(YSE::SAMPLERATE) {
      YSE::SAMPLERATE = rate;
    }
    ~ScopedSampleRate() {
      YSE::SAMPLERATE = saved;
    }
    ScopedSampleRate(const ScopedSampleRate&) = delete;
    ScopedSampleRate& operator=(const ScopedSampleRate&) = delete;
  };

  // The rate of this run: 44100 in the pass that forces it (YSE_TEST_FORCED_RATE), else
  // 48000. For a long case that would find the same at both rates, such as noise with
  // random settings: the two passes of build.yml then cover both once, not twice (#1623).
  inline UInt rateOfRun() {
    return YSE::SAMPLERATE == 44100 ? 44100 : 48000;
  }

  inline YSE::DSP::buffer makeBuffer(unsigned size, float fillValue = 0.0f) {
    YSE::DSP::buffer b(size);
    b = fillValue;
    return b;
  }

  // Linear ramp from start to end, inclusive of start, approaching end.
  inline YSE::DSP::buffer makeRampBuffer(unsigned size, float start, float end) {
    YSE::DSP::buffer b(size);
    float* ptr = b.getPtr();
    float denom = (size > 1) ? static_cast<float>(size - 1) : 1.0f;
    for (unsigned i = 0; i < size; ++i)
      ptr[i] = start + (end - start) * (static_cast<float>(i) / denom);
    return b;
  }

  inline bool buffersNearlyEqual(YSE::DSP::buffer& a, YSE::DSP::buffer& b, float eps = 1e-5f) {
    if (a.getLength() != b.getLength()) return false;
    float* pa = a.getPtr();
    float* pb = b.getPtr();
    for (unsigned i = 0; i < a.getLength(); ++i) {
      float diff = pa[i] - pb[i];
      if (diff < -eps || diff > eps) return false;
    }
    return true;
  }

  // Verifies that buf[i] ≈ buf[i + periodSamples] for every valid i.
  // Returns false if the buffer is too short to contain two full periods.
  inline bool checkPeriodicity(YSE::DSP::buffer& buf, unsigned periodSamples, float eps = 1e-3f) {
    if (buf.getLength() < 2 * periodSamples) return false;
    float* ptr = buf.getPtr();
    for (unsigned i = 0; i + periodSamples < buf.getLength(); ++i) {
      float diff = ptr[i] - ptr[i + periodSamples];
      if (diff < -eps || diff > eps) return false;
    }
    return true;
  }

  // Returns a buffer of the given size that is 1.0 at index 0 and 0.0 elsewhere.
  inline YSE::DSP::buffer makeImpulse(unsigned size) {
    YSE::DSP::buffer b(size);
    b = 0.0f;
    b.getPtr()[0] = 1.0f;
    return b;
  }

  // Root-mean-square amplitude of the entire buffer.
  inline float measureRms(YSE::DSP::buffer& b) {
    float* ptr = b.getPtr();
    float sum = 0.0f;
    unsigned n = b.getLength();
    for (unsigned i = 0; i < n; ++i)
      sum += ptr[i] * ptr[i];
    return (n > 0) ? std::sqrt(sum / static_cast<float>(n)) : 0.0f;
  }

  // Root-mean-square amplitude across ALL channels of a multichannel buffer,
  // normalised by a single channel's length. For an equal-power panned bed (the
  // Route 2 synth aggregate, issue #169) the per-speaker gains satisfy
  // Σ gain² == 1, so this recovers the original source RMS regardless of how the
  // signal was spread across speakers — i.e. it measures the note's amplitude
  // independently of the pan. Assumes every channel has the same length.
  inline float combinedRms(std::vector<YSE::DSP::buffer>& bed) {
    float sum = 0.0f;
    unsigned n = 0;
    for (auto& b : bed) {
      float* ptr = b.getPtr();
      n = b.getLength();
      for (unsigned i = 0; i < n; ++i)
        sum += ptr[i] * ptr[i];
    }
    return (n > 0) ? std::sqrt(sum / static_cast<float>(n)) : 0.0f;
  }

  // Returns the bin index in [1, N/2] with maximum magnitude in an FFT output.
  // real and im must point to arrays of at least N floats (output of fft or mayer_fft).
  // Bin 0 (DC) is excluded; returns 1 if N < 4.
  inline unsigned peakBinIndex(float* re, float* im, unsigned N) {
    if (N < 4) return 1;
    unsigned peak = 1;
    float maxMag = re[1] * re[1] + im[1] * im[1];
    for (unsigned k = 2; k <= N / 2; ++k) {
      float mag = re[k] * re[k] + im[k] * im[k];
      if (mag > maxMag) {
        maxMag = mag;
        peak = k;
      }
    }
    return peak;
  }

  // Mean energy (mean of squared samples) — useful for reverb tail energy comparisons.
  inline float bufferMeanEnergy(YSE::DSP::buffer& b) {
    float rms = measureRms(b);
    return rms * rms;
  }

  // Returns true if the RMS of b is below silenceThreshold.
  // Use this after running a DSP processor for maxSamples to verify the tail decayed.
  inline bool decaysToSilence(YSE::DSP::buffer& b, float silenceThreshold = 1e-6f) {
    return measureRms(b) < silenceThreshold;
  }

} // namespace TestHelpers
