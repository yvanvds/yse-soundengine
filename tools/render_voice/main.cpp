// render_voice: writes WAV files of a built-in voice type; see voiceRender.hpp.
// `python yse.py render-voice` builds and runs it.

#include "log.hpp"
#include "voiceRender.hpp"

int main(int argc, char** argv) {
  YSE::Log().setLevel(YSE::EL_ERROR);
  return voiceRender::run(argc, argv);
}
