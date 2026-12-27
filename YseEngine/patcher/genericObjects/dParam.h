#pragma once
#include "gParam.h"
#include "../../dsp/ramp.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief `~param`: a parameter of the patch as a signal that ramps to
     *         each new value (issue #1495). See gParam.h.
     *
     *  Reads the cell once per block and ramps with a DSP::ramp of its own, so
     *  every voice of a `~poly` ramps for itself. The first block starts at
     *  the value, without a ramp, and so does each note of a synth voice: the
     *  value may have changed while the voice was silent. In a `~pfft` a block is
     *  a run of bins, not time, so the value is constant there.
     */
    class dParam : public parameterObject {
    public:
      dParam();
      const char* Type() const override {
        return YSE::OBJ::D_PARAM;
      }
      CREATE(dParam)
      _DO_CALCULATE

      void NoteStarts() override {
        started_ = false;
      }

    private:
      DSP::ramp ramp_;
      bool started_ = false;
    };

  } // namespace PATCHER
} // namespace YSE
