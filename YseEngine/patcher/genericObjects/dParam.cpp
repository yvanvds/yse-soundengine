#include "dParam.h"
#include "../spectral/spectralPass.h"

using namespace YSE::PATCHER;

dParam::dParam() : parameterObject(true) {
  Shape(true);
  ADD_OUT_BUFFER;

  ADD_DESCRIPTION("Declares a parameter of the patch that the host can list and set by name, and "
                  "sends it as a signal that ramps to each new value.");
  ADD_CATEGORY(pCategory::IO);
  ADD_DSP_CLASS(DSP::ramp);
  OUTLET_DOC(0, "out", "The value of the parameter, as a signal.", "min to max");
}

void dParam::Calculate(YSE::THREAD thread) {
  const float value = Cell().Load().value;
  if (!started_ || CurrentSpectralPass() != nullptr) {
    ramp_.set(value, 0);
    started_ = true;
  } else {
    ramp_.setIfNew(value, static_cast<Int>(Cell().RampMs()));
  }
  ramp_.update();
  outputs[0].SendBuffer(&ramp_(), thread);
}
