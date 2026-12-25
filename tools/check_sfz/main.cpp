// check_sfz: reports which .sfz instruments the sampler plays as written; see
// sfzCheck.hpp. `python yse.py check-sfz` builds and runs it.

#include "log.hpp"
#include "sfzCheck.hpp"
#include "utils/misc.hpp"

int main(int argc, char** argv) {
  YSE::Log().setLevel(YSE::EL_NONE); // the report has it all
  YSE::RandomSeed(1); // the same random layers each run
  return sfzCheck::run(argc, argv);
}
