/*
 * Derived from music-synthesizer-for-android (MSFA):
 *   https://github.com/google/music-synthesizer-for-android
 * Ported into the YSE sound engine for issue #176. Wrapped in the
 * YSE::DSP::msfa namespace (the module-global lookup table is now namespaced);
 * lookup() limits the pitch to the top of the table (#1614); otherwise unchanged.
 * Upstream Apache-2.0 license header preserved below; see the repository NOTICE
 * file for attribution.
 */

/*
 * Copyright 2012 Google Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Resolve frequency signal (1.0 in Q24 format = 1 octave) to phase delta.

#include <stdint.h>
#include <math.h>

#include "freqlut.h"

namespace YSE {
  namespace DSP {
    namespace msfa {

#define LG_N_SAMPLES 10
#define N_SAMPLES (1 << LG_N_SAMPLES)
#define SAMPLE_SHIFT (24 - LG_N_SAMPLES)

#define MAX_LOGFREQ_INT 20
// The highest pitch of the table, just below 2^21 Hz.
#define MAX_LOGFREQ (((MAX_LOGFREQ_INT + 1) << 24) - 1)
// The lowest one, 2^-11 Hz: below it the shift count would be more than 31.
#define MIN_LOGFREQ (-11 * (1 << 24))

      static int32_t lut[N_SAMPLES + 1];

      void Freqlut::init(double sample_rate) {
        double y = (1LL << (24 + MAX_LOGFREQ_INT)) / sample_rate;
        double inc = pow(2, 1.0 / N_SAMPLES);
        for (int i = 0; i < N_SAMPLES + 1; i++) {
          lut[i] = (int32_t)floor(y + 0.5);
          y *= inc;
        }
      }

      // A higher pitch than MAX_LOGFREQ gives the result of MAX_LOGFREQ: the shift count
      // below would be negative. That is many times the Nyquist rate. (#1614)
      // A bend of many octaves down can go below MIN_LOGFREQ. (#1591)
      int32_t Freqlut::lookup(int32_t logfreq) {
        if (logfreq > MAX_LOGFREQ) logfreq = MAX_LOGFREQ;
        if (logfreq < MIN_LOGFREQ) logfreq = MIN_LOGFREQ;
        int ix = (logfreq & 0xffffff) >> SAMPLE_SHIFT;

        int32_t y0 = lut[ix];
        int32_t y1 = lut[ix + 1];
        int lowbits = logfreq & ((1 << SAMPLE_SHIFT) - 1);
        int32_t y = y0 + ((((int64_t)(y1 - y0) * (int64_t)lowbits)) >> SAMPLE_SHIFT);
        int hibits = logfreq >> 24;
        return y >> (MAX_LOGFREQ_INT - hibits);
      }

    } // namespace msfa
  } // namespace DSP
} // namespace YSE
