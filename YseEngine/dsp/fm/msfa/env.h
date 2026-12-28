/*
 * Derived from music-synthesizer-for-android (MSFA):
 *   https://github.com/google/music-synthesizer-for-android
 * Ported into the YSE sound engine for issue #176. Wrapped in the
 * YSE::DSP::msfa namespace; otherwise unchanged. Upstream Apache-2.0 license
 * header preserved below; see the repository NOTICE file for attribution.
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

#ifndef YSE_DSP_FM_MSFA_ENV_H
#define YSE_DSP_FM_MSFA_ENV_H

#include <stdint.h>

namespace YSE {
  namespace DSP {
    namespace msfa {

      // DX7 envelope generation

      class Env {
      public:
        // The rates and levels arrays are calibrated to match the Dx7 parameters
        // (ie, value 0..99). The outlevel parameter is calibrated in microsteps
        // (ie units of approx .023 dB), with 99 * 32 = nominal full scale. The
        // rate_scaling parameter is in qRate units (ie 0..63).
        void init(const int rates[4], const int levels[4], int outlevel, int rate_scaling);

        // The same for a key that goes down while the envelope still sounds: the
        // attack goes on from the present level.
        void restart(const int rates[4], const int levels[4], int outlevel, int rate_scaling);

        // Result is in Q24/doubling log format. Also, result is subsampled
        // for every N samples.
        int32_t getsample();

        void keydown(bool down);
        void setparam(int param, int value);
        static int scaleoutlevel(int outlevel);

      private:
        int rates_[4];
        int levels_[4];
        int outlevel_;
        int rate_scaling_;
        // Level is stored so that 2^24 is one doubling, ie 16 more bits than
        // the DX7 itself (fraction is stored in level rather than separate
        // counter)
        int32_t level_;
        int targetlevel_;
        bool rising_;
        int ix_;
        int inc_;

        bool down_;

        void advance(int newix);
      };

    } // namespace msfa
  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_FM_MSFA_ENV_H
