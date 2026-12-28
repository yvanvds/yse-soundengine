#include "modalResonator.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {
  using YSE::DSP::MODAL_TABLE;
  using YSE::DSP::modalMode;
  using YSE::DSP::modalResonator;

  constexpr Dbl PI = 3.14159265358979323846;
  constexpr Dbl NEPERS_60DB = 6.90775527898213705205; // ln(1000)

  // The time constant of the smoothing, in seconds, and how many of them it takes
  // until a setting is there: what is left then is 105 dB down.
  constexpr Dbl SMOOTHING = 0.005;
  constexpr Dbl SETTLED = 12.0;

  constexpr Dbl HAND_DECAY = 0.06; // seconds at a damping of 1
  constexpr Dbl SHORTEST_MODE = 0.001; // seconds
  constexpr Dbl HIGHEST_MODE = 0.45; // of the sample rate; silent from there
  constexpr Dbl FADES_FROM = 0.44;
  constexpr Dbl MIDDLE_C = 261.6256;
  constexpr Dbl SHORTEST_PUSH = 4.0; // samples; less would alias
  constexpr Flt SILENT = 3e-5f; // -90 dB
  constexpr Flt NOTHING = 1e-24f; // the power of a mode that is set to 0
  constexpr Flt LARGEST_INPUT = 1000.f; // far over what makes a difference

  constexpr Flt USUAL_PLACE = 0.3f;
  constexpr Dbl STRUCK_POWER = 0.35; // the modes of a full strike there, as one level

  constexpr UInt MODES = modalResonator::MAX_MODES;

  inline UInt Clamp(UInt length) {
    return length > YSE::STANDARD_BUFFERSIZE ? YSE::STANDARD_BUFFERSIZE : length;
  }

  // Within the capacity set in the constructor: no allocation.
  inline void Fit(YSE::DSP::buffer& b, UInt length) {
    if (b.getLength() != length) b.resize(length);
  }

  // Leaves what a strike normally does alone, and never passes LOUDEST.
  void Hold(Flt* x, UInt length) {
    constexpr Flt FREE = modalResonator::LOUDEST / 2.f;
    Flt peak = 0.f;
    for (UInt i = 0; i < length; ++i)
      peak = std::max(peak, std::fabs(x[i]));
    if (peak <= FREE) return;
    for (UInt i = 0; i < length; ++i) {
      const Flt over = std::fabs(x[i]) - FREE;
      if (over > 0.f) x[i] = std::copysign(FREE + over / (1.f + over / FREE), x[i]);
    }
  }

  // ─── the tables ───────────────────────────────────────────────────────────────
  //
  // The ratios come from the literature, as told at each table. How loud and how
  // long the modes are is our own, unless it says otherwise: roughly, a higher mode
  // is softer, and shorter by the square root of its ratio.
  //
  // FR is N. Fletcher and T. Rossing, "The Physics of Musical Instruments", 2nd ed.

  struct modeData {
    Dbl ratio = 1.0;
    Dbl level = 0.0;
    Dbl decay = 1.0;
    int m = 0; // what the shape of the mode depends on, see Shape()
    int n = 0;
  };
  using tableData = std::array<modeData, MODES>;

  // The modes of an ideal round skin (FR): the zeros of the Bessel
  // functions J_m, from the lowest up. m is the number of nodal diameters.
  struct zero {
    int m;
    Flt at;
  };
  constexpr zero ZEROS[MODES] = {
      {0, 2.40483f},   {1, 3.83171f},   {2, 5.13562f},   {0, 5.52008f},   {3, 6.38016f},
      {1, 7.01559f},   {4, 7.58834f},   {2, 8.41724f},   {0, 8.65373f},   {5, 8.77148f},
      {3, 9.76102f},   {6, 9.93611f},   {1, 10.17347f},  {4, 11.06471f},  {7, 11.08637f},
      {2, 11.61984f},  {0, 11.79153f},  {8, 12.22509f},  {5, 12.33860f},  {3, 13.01520f},
      {1, 13.32369f},  {9, 13.35430f},  {6, 13.58929f},  {4, 14.37254f},  {10, 14.47550f},
      {2, 14.79595f},  {7, 14.82127f},  {0, 14.93092f},  {11, 15.58985f}, {5, 15.70017f},
      {8, 16.03777f},  {3, 16.22347f},  {1, 16.47063f},  {12, 16.69825f}, {6, 17.00382f},
      {9, 17.24122f},  {4, 17.61597f},  {13, 17.80144f}, {2, 17.95982f},  {0, 18.07106f},
      {7, 18.28758f},  {10, 18.43346f}, {14, 18.90000f}, {5, 18.98013f},  {3, 19.40942f},
      {8, 19.55454f},  {1, 19.61586f},  {11, 19.61597f}, {15, 19.99443f}, {6, 20.32079f},
      {12, 20.78991f}, {9, 20.80705f},  {4, 20.82693f},  {16, 21.08515f}, {2, 21.11700f},
      {0, 21.21164f},  {7, 21.64154f},  {13, 21.95624f}, {10, 22.04699f}, {17, 22.17249f},
      {5, 22.21780f},  {3, 22.58273f},  {1, 22.76008f},  {8, 22.94517f}};

  // J_m(x), from the integral of cos(m t - x sin t) over half a turn. With this many
  // points it is exact for every mode above.
  Dbl Bessel(int m, Dbl x) {
    constexpr int POINTS = 32;
    Dbl sum = 0.0;
    for (int i = 0; i < POINTS; ++i) {
      const Dbl t = (i + 0.5) * PI / POINTS;
      sum += std::cos(m * t - x * std::sin(t));
    }
    return sum / POINTS;
  }

  // A bar that is free at both ends (FR): the roots b of
  // cos(b) cosh(b) = 1. The frequencies go with their squares.
  Dbl BarRoot(UInt index) {
    switch (index) {
    case 0:
      return 4.730040745;
    case 1:
      return 7.853204624;
    case 2:
      return 10.995607838;
    default:
      return (index + 1.5) * PI;
    }
  }

  // Its shape, 1 at the end x = 0. This is cosh(b x) + cos(b x) - s (sinh(b x) +
  // sin(b x)), written without the difference of two large numbers.
  Dbl BarShape(UInt index, Dbl x) {
    const Dbl b = BarRoot(index);
    const Dbl all =
        1.0 - std::exp(-2.0 * b) - 2.0 * std::sin(b) * std::exp(-b); // 2 e^-b (sinh b - sin b)
    const Dbl s = (1.0 + std::exp(-2.0 * b) - 2.0 * std::cos(b) * std::exp(-b)) / all;
    const Dbl far = (std::cos(b) - std::sin(b) - std::exp(-b)) / all;
    return 0.5 * (std::cos(b * x) - s * std::sin(b * x) + 0.5 * (1.0 + s) * std::exp(-b * x) +
                  far * std::exp(-b * (1.0 - x)));
  }

  // The modes of a thin plate, held along its edges (FR): with m and n
  // half waves along the sides they go with m^2 + aspect n^2, where the aspect is the
  // square of the length over the width. The lowest `size` of them.
  std::vector<modeData> PlateModes(Dbl aspect, std::size_t size) {
    std::vector<modeData> modes;
    for (int m = 1; m <= 32; ++m) {
      for (int n = 1; n <= 32; ++n) {
        modeData mode;
        mode.ratio = (m * m + aspect * n * n) / (1.0 + aspect);
        mode.m = m;
        mode.n = n;
        modes.push_back(mode);
      }
    }
    std::sort(modes.begin(), modes.end(),
              [](const modeData& a, const modeData& b) { return a.ratio < b.ratio; });
    modes.resize(size);
    return modes;
  }

  struct tables;
  Flt Shape(const tables& data, MODAL_TABLE table, UInt index, Flt place);

  struct tables {
    std::array<tableData, YSE::DSP::MODAL_TABLE_COUNT_> all{};
    std::array<std::array<Flt, MODES>, YSE::DSP::MODAL_TABLE_COUNT_> octaves{}; // log2(ratio)

    // How a skin moves, at SKIN points from its middle to its edge.
    static constexpr UInt SKIN = 65;
    std::array<std::array<Flt, SKIN>, MODES> skin{};

    tables() {
      for (UInt i = 0; i < MODES; ++i) {
        const Dbl k = i;
        const Dbl n = k + 1.0;

        modeData& string = all[YSE::DSP::MODAL_STRING][i];
        string.ratio = n; // FR
        string.level = 1.0 / n;

        modeData& bar = all[YSE::DSP::MODAL_BAR][i];
        const Dbl root = BarRoot(i) / BarRoot(0);
        bar.ratio = root * root;
        bar.level = 1.0 / root;
        bar.decay = 1.0 / root;

        // The bar of a marimba is tuned to 1 : 4 : 10 (FR). Above that
        // our own: the square roots go on in steps as large as the one from 4 to 10, as
        // those of a plain bar nearly do.
        modeData& marimba = all[YSE::DSP::MODAL_MARIMBA][i];
        const Dbl third = std::sqrt(10.0);
        const Dbl tuned = i < 2 ? n : third + (k - 2.0) * (third - 2.0);
        marimba.ratio = tuned * tuned;
        marimba.level = 1.0 / (tuned * std::sqrt(tuned));
        marimba.decay = 1.0 / tuned;

        // A church bell (FR): the partials that a founder tunes are the
        // hum, the prime, the tierce, the quint and the nominal. The modes after that
        // move the rim, in m = 5, 6 ... waves. They follow Chladni's law as it is used
        // for bells, (m + b)^2. The b here puts m = 5 a fifth over the nominal.
        modeData& bell = all[YSE::DSP::MODAL_BELL][i];
        constexpr std::array<modeData, 5> TUNED = {{{0.5, 0.5, 2.0, 2, 0},
                                                    {1.0, 0.7, 1.0, 2, 2},
                                                    {1.2, 1.0, 0.9, 3, 1},
                                                    {1.5, 0.5, 0.6, 3, 2},
                                                    {2.0, 1.0, 0.6, 4, 1}}};
        if (i < TUNED.size()) {
          bell = TUNED[i];
        } else {
          const Dbl b = 1.0 / (std::sqrt(1.5) - 1.0) - 4.0;
          const Dbl waves = (k + b) / (4.0 + b);
          bell.ratio = 2.0 * waves * waves;
          bell.level = 2.0 / bell.ratio;
          bell.decay = 1.2 / bell.ratio;
          bell.m = static_cast<int>(i);
          bell.n = 1;
        }

        modeData& skinMode = all[YSE::DSP::MODAL_MEMBRANE][i];
        skinMode.ratio = static_cast<Dbl>(ZEROS[i].at) / static_cast<Dbl>(ZEROS[0].at);
        skinMode.level = 1.0 / skinMode.ratio;
        skinMode.decay = 1.0 / std::sqrt(skinMode.ratio);

        // A wine glass, as a thin cylinder that swings in m = 2, 3 ... waves around its
        // rim (A. French, "In vino veritas: a study of wineglass acoustics", 1983): the
        // squares go with ((m^2 - 1)^2 + h) / (1 + 1 / m^2). The h is what the height of
        // the glass adds; 6 is ours, for a glass about as high as wide.
        modeData& glass = all[YSE::DSP::MODAL_GLASS][i];
        const auto rim = [](Dbl m) {
          return ((m * m - 1.0) * (m * m - 1.0) + 6.0) / (1.0 + 1.0 / (m * m));
        };
        glass.ratio = std::sqrt(rim(k + 2.0) / rim(2.0));
        glass.level = 1.0 / std::sqrt(glass.ratio);
        glass.decay = 1.0 / std::sqrt(glass.ratio);
        glass.m = static_cast<int>(i) + 2;
      }

      const std::vector<modeData> plate = PlateModes(1.7, MODES);
      for (UInt i = 0; i < MODES; ++i) {
        modeData& mode = all[YSE::DSP::MODAL_PLATE][i];
        mode = plate[i];
        mode.level = mode.decay = 1.0 / std::sqrt(mode.ratio);
      }

      // The air in the hole of a guitar resonates near 100 Hz and its top near 200 Hz
      // (FR). The higher modes are those of a plate. Wood is some three
      // times as stiff along the grain, in frequency, and a guitar a little longer than
      // wide. The modes of the back, the sides and the air inside are left out. (With 0.6
      // some modes would have the same frequency.)
      const std::vector<modeData> top = PlateModes(0.57, MODES - 1);
      all[YSE::DSP::MODAL_BOX][0] = {1.0, 0.7, 1.0, 1, 1};
      for (UInt i = 1; i < MODES; ++i) {
        modeData& mode = all[YSE::DSP::MODAL_BOX][i];
        mode = top[i - 1];
        mode.ratio *= 2.0;
        mode.level = std::sqrt(2.0 / mode.ratio);
        mode.decay = 1.0 / std::sqrt(mode.ratio);
      }

      for (UInt i = 0; i < MODES; ++i) {
        Flt most = 0.f;
        for (UInt j = 0; j < SKIN; ++j) {
          const Dbl radius = static_cast<Dbl>(j) / (SKIN - 1);
          skin[i][j] = static_cast<Flt>(Bessel(ZEROS[i].m, radius * static_cast<Dbl>(ZEROS[i].at)));
          most = std::max(most, std::fabs(skin[i][j]));
        }
        for (Flt& value : skin[i])
          value /= most;
      }

      // As loud as each other, about, when struck at the usual place.
      for (std::size_t t = 0; t < YSE::DSP::MODAL_OWN; ++t) {
        Dbl power = 0.0;
        for (UInt i = 0; i < MODES; ++i) {
          const Dbl part =
              all[t][i].level *
              static_cast<Dbl>(Shape(*this, static_cast<MODAL_TABLE>(t), i, USUAL_PLACE));
          power += part * part;
        }
        for (UInt i = 0; i < MODES; ++i) {
          all[t][i].level *= STRUCK_POWER / std::sqrt(power);
          octaves[t][i] = static_cast<Flt>(std::log2(all[t][i].ratio));
        }
      }
    }
  };

  const tables& Tables() {
    static const tables data;
    return data;
  }

  // How far mode `index` of a table moves at `place`: 1 where it moves most.
  Flt Shape(const tables& data, MODAL_TABLE table, UInt index, Flt place) {
    const modeData& mode = data.all[table][index];
    const Dbl x = static_cast<Dbl>(place);
    switch (table) {
    case YSE::DSP::MODAL_STRING:
      return static_cast<Flt>(std::sin((index + 1) * PI * x));
    case YSE::DSP::MODAL_BAR:
    case YSE::DSP::MODAL_MARIMBA: // cut away below, it moves nearly the same
      return static_cast<Flt>(BarShape(index, x));
    case YSE::DSP::MODAL_BELL:
      // Our own: still at the top, and in between as many nodal circles as the mode
      // has, at even distances.
      return static_cast<Flt>((1.0 - x) * std::cos(mode.n * PI * x));
    case YSE::DSP::MODAL_PLATE: // from corner to corner
      return static_cast<Flt>(std::sin(mode.m * PI * x) * std::sin(mode.n * PI * x));
    case YSE::DSP::MODAL_MEMBRANE: {
      const Flt at = std::fabs(1.f - 2.f * place) * static_cast<Flt>(tables::SKIN - 1);
      const UInt whole = std::min(static_cast<UInt>(at), tables::SKIN - 2);
      const std::array<Flt, tables::SKIN>& skin = data.skin[index];
      return skin[whole] + (at - static_cast<Flt>(whole)) * (skin[whole + 1] - skin[whole]);
    }
    case YSE::DSP::MODAL_GLASS: {
      // Lord Rayleigh's shape of a round bowl, from its rim at a quarter turn to its
      // foot: (m + cos t) tan(t / 2)^m.
      const Dbl t = 0.5 * PI * (1.0 - x);
      return static_cast<Flt>((1.0 + std::cos(t) / mode.m) * std::pow(std::tan(0.5 * t), mode.m));
    }
    case YSE::DSP::MODAL_BOX: // along the top, beside its middle, as a bridge is
      return static_cast<Flt>(std::sin(mode.m * PI * x) * std::sin(mode.n * PI * 0.4));
    case YSE::DSP::MODAL_OWN:
    case YSE::DSP::MODAL_TABLE_COUNT_:
      break;
    }
    return 1.f;
  }
} // namespace

namespace YSE {
  namespace DSP {

    // ─── the settings ───────────────────────────────────────────────────────────

    modalResonator::modalResonator() : leftOut(STANDARD_BUFFERSIZE), rightOut(STANDARD_BUFFERSIZE) {
      Tables(); // not on the audio thread
      leftOut = 0.f;
      rightOut = 0.f;
    }

    void modalResonator::set(Flt& setting, Flt value, Flt lowest, Flt highest) {
      if (!std::isfinite(value)) return;
      value = std::clamp(value, lowest, highest);
      if (value == setting) return;
      setting = value;
      changed = true;
    }

    modalResonator& modalResonator::table(MODAL_TABLE table) {
      if (table < 0 || table >= MODAL_TABLE_COUNT_ || table == which) return *this;
      which = table;
      changed = shapeChanged = true;
      return *this;
    }

    modalResonator& modalResonator::mode(UInt index, const modalMode& value) {
      if (index >= MAX_MODES || !std::isfinite(value.ratio) || !std::isfinite(value.level) ||
          !std::isfinite(value.decay))
        return *this;
      own[index].ratio = std::clamp(value.ratio, 0.01f, 1000.f);
      own[index].level = std::clamp(value.level, -1.f, 1.f);
      own[index].decay = std::clamp(value.decay, 0.001f, 1000.f);
      if (which == MODAL_OWN) changed = shapeChanged = true;
      return *this;
    }

    modalResonator& modalResonator::frequency(Flt hz) {
      set(hertz, hz, LOWEST_FREQUENCY, HIGHEST_FREQUENCY);
      return *this;
    }

    modalResonator& modalResonator::structure(Flt amount) {
      const Flt before = between;
      set(between, amount, 0.f, 1.f);
      if (between != before) shapeChanged = true;
      return *this;
    }

    modalResonator& modalResonator::decay(Flt time) {
      set(seconds, time, SHORTEST_DECAY, LONGEST_DECAY);
      return *this;
    }

    modalResonator& modalResonator::brightness(Flt amount) {
      set(bright, amount, 0.f, 1.f);
      return *this;
    }

    modalResonator& modalResonator::position(Flt part) {
      const Flt before = place;
      set(place, part, 0.f, 1.f);
      if (place != before) shapeChanged = true;
      return *this;
    }

    modalResonator& modalResonator::hardness(Flt amount) {
      if (std::isfinite(amount)) hard = std::clamp(amount, 0.f, 1.f);
      return *this;
    }

    modalResonator& modalResonator::damping(Flt amount) {
      set(damp, amount, 0.f, 1.f);
      return *this;
    }

    modalResonator& modalResonator::modes(UInt number) {
      number = std::clamp<UInt>(number, 1, MAX_MODES);
      if (number != count) changed = true;
      count = number;
      return *this;
    }

    modalResonator& modalResonator::spread(Flt amount) {
      set(wide, amount, 0.f, 1.f);
      return *this;
    }

    modalMode modalResonator::tableMode(MODAL_TABLE table, UInt index) {
      if (table < 0 || table >= MODAL_OWN || index >= MAX_MODES) return {};
      const modeData& mode = Tables().all[table][index];
      return {static_cast<Flt>(mode.ratio), static_cast<Flt>(mode.level),
              static_cast<Flt>(mode.decay)};
    }

    Flt modalResonator::shape(MODAL_TABLE table, UInt index, Flt position) {
      if (table < 0 || table >= MODAL_TABLE_COUNT_ || index >= MAX_MODES ||
          !std::isfinite(position))
        return 0.f;
      return Shape(Tables(), table, index, std::clamp(position, 0.f, 1.f));
    }

    // ─── playing ────────────────────────────────────────────────────────────────

    void modalResonator::followRate() {
      if (rate == SAMPLERATE) return;
      rate = std::max<UInt>(SAMPLERATE, 1);
      glide = 1.0 - std::exp(-static_cast<Dbl>(STEP) / (SMOOTHING * static_cast<Dbl>(rate)));
      changed = true;
      clear();
    }

    modalResonator& modalResonator::clear() {
      first.fill(0.f);
      second.fill(0.f);
      rings.fill(false);
      pushes = {};
      resting = true;
      jumps = true;
      return *this;
    }

    // A mallet is in touch for a short time, and pushes as a raised cosine. The sum of
    // the push is 1, so a mode that is slow beside it gets the whole of the strike.
    modalResonator& modalResonator::strike(Flt velocity) {
      if (!(velocity > 0.f)) return *this;
      const Dbl force = std::min(velocity, 1.f);
      followRate();
      push* free = &pushes[0];
      for (push& p : pushes) {
        if (!p.active) {
          free = &p;
          break;
        }
        if (p.width - p.at < free->width - free->at) free = &p;
      }
      // Seconds for a middle C, softest and hardest. A low one gets a larger mallet.
      const Dbl fs = static_cast<Dbl>(rate);
      const Dbl hz = static_cast<Dbl>(hertz);
      const Dbl width = 0.005 * std::pow(0.02, static_cast<Dbl>(hard)) * std::sqrt(MIDDLE_C / hz) *
                        std::pow(force, -0.25) * fs;
      free->at = 0.0;
      free->width = std::max(std::min(width, 0.9 * fs / hz), SHORTEST_PUSH);
      free->size = 2.0 * force / free->width;
      free->active = true;
      resting = false;
      return *this;
    }

    void modalResonator::reshape() {
      const tables& data = Tables();
      const auto fill = [&](MODAL_TABLE table, perMode<Flt>& octave, perMode<Flt>& loud,
                            perMode<Flt>& longer) {
        for (UInt i = 0; i < MAX_MODES; ++i) {
          if (table == MODAL_OWN) {
            octave[i] = std::log2(own[i].ratio);
            loud[i] = own[i].level;
            longer[i] = own[i].decay;
          } else {
            const modeData& mode = data.all[table][i];
            octave[i] = data.octaves[table][i];
            loud[i] = static_cast<Flt>(mode.level) * Shape(data, table, i, place);
            longer[i] = static_cast<Flt>(mode.decay);
          }
        }
      };
      perMode<Flt> octave;
      fill(which, octave, level, length);
      if (between > 0.f) {
        const MODAL_TABLE next =
            which >= MODAL_BOX ? MODAL_STRING : static_cast<MODAL_TABLE>(which + 1);
        perMode<Flt> octaveTo;
        perMode<Flt> levelTo;
        perMode<Flt> lengthTo;
        fill(next, octaveTo, levelTo, lengthTo);
        for (UInt i = 0; i < MAX_MODES; ++i) {
          octave[i] += between * (octaveTo[i] - octave[i]);
          level[i] += between * (levelTo[i] - level[i]);
          length[i] += between * (lengthTo[i] - length[i]);
        }
      }
      for (UInt i = 0; i < MAX_MODES; ++i)
        ratio[i] = std::exp2(octave[i]);
      shapeChanged = false;
    }

    void modalResonator::aim() {
      if (shapeChanged) reshape();
      const Flt fs = static_cast<Flt>(rate);

      // A hand on it shortens the decay, and more so for the high modes.
      Dbl time = static_cast<Dbl>(seconds);
      if (damp > 0.f && time > HAND_DECAY)
        time *= std::pow(HAND_DECAY / time, static_cast<Dbl>(damp));
      const Dbl shine = static_cast<Dbl>(bright) * (1.0 - 0.5 * static_cast<Dbl>(damp));
      const auto tilt = static_cast<Flt>(std::pow(10.0, 1.0 - 5.0 * shine));
      const auto loss =
          static_cast<Flt>(NEPERS_60DB / (time * static_cast<Dbl>(rate))) / (1.f + tilt);
      const Flt most = static_cast<Flt>(NEPERS_60DB / SHORTEST_MODE) / fs;

      constexpr auto TURN = static_cast<Flt>(2.0 * PI);
      constexpr auto HIGHEST = static_cast<Flt>(HIGHEST_MODE);
      constexpr auto FADE = static_cast<Flt>(1.0 / (HIGHEST_MODE - FADES_FROM));
      const Flt lowest = hertz / fs; // in turns per sample
      for (UInt i = 0; i < MAX_MODES; ++i) {
        const Flt turns = lowest * ratio[i];
        const Flt heard = i < count ? std::clamp((HIGHEST - turns) * FADE, 0.f, 1.f) : 0.f;
        const Flt side = i % 2 == 0 ? wide : -wide;
        // The first one in the middle, and the others left and right of it, nearer to
        // the middle for the lowest ones.
        const Flt apart = side * static_cast<Flt>(i) / static_cast<Flt>(i + 1);
        const Flt lost = std::min(loss * (1.f + tilt * ratio[i] * ratio[i]) / length[i], most);
        target.angle[i] = TURN * std::min(turns, HIGHEST);
        target.loss[i] = lost;
        target.left[i] = heard * std::sqrt(1.f - apart);
        target.right[i] = heard * std::sqrt(1.f + apart);
        // A sine at the pitch of the mode adds up to 1 / (2 loss) times its level.
        struck[i] = heard > 0.f ? level[i] : 0.f;
        target.drive[i] = 2.f * lost * struck[i];
      }
      changed = false;
      movingFor = static_cast<UInt>(SETTLED * SMOOTHING * static_cast<Dbl>(rate));
    }

    void modalResonator::move(UInt length) {
      if (changed) aim();
      leftFrom = now.left;
      rightFrom = now.right;
      if (jumps || movingFor == 0) {
        if (!jumps) return;
        movingFor = 0;
      } else {
        movingFor -= std::min(movingFor, length);
      }
      if (movingFor == 0) {
        now = target;
        if (jumps) {
          leftFrom = now.left;
          rightFrom = now.right;
        }
      } else {
        const auto part = static_cast<Flt>(
            length == STEP
                ? glide
                : 1.0 - std::exp(-static_cast<Dbl>(length) / (SMOOTHING * static_cast<Dbl>(rate))));
        const auto go = [part](perMode<Flt>& values, const perMode<Flt>& to) {
          for (UInt i = 0; i < MAX_MODES; ++i)
            values[i] += (to[i] - values[i]) * part;
        };
        go(now.angle, target.angle);
        go(now.loss, target.loss);
        go(now.drive, target.drive);
        go(now.left, target.left);
        go(now.right, target.right);
      }
      turn();
      jumps = false;
    }

    // cos, sin and exp for all modes, in a form that the compiler can compute for
    // several at once. The sine and the cosine come from the tangent of half the angle,
    // so that together they are never longer than 1, whatever the error of the tangent.
    // That error is below 0.1 cent.
    void modalResonator::turn() {
      for (UInt i = 0; i < MAX_MODES; ++i) {
        const Dbl x = 0.5 * static_cast<Dbl>(now.angle[i]);
        const Dbl x2 = x * x;
        const Dbl t = x * (945.0 - 105.0 * x2 + x2 * x2) / (945.0 - 420.0 * x2 + 15.0 * x2 * x2);
        const Dbl a = static_cast<Dbl>(now.loss[i]);
        const Dbl shrink = (12.0 - 6.0 * a + a * a) / ((12.0 + 6.0 * a + a * a) * (1.0 + t * t));
        cosine[i] = static_cast<Flt>(shrink * (1.0 - t * t));
        sine[i] = static_cast<Flt>(shrink * 2.0 * t);
      }
    }

    bool modalResonator::excite(const Flt* in, UInt length) {
      mallet.fill(0.f);
      bool plays = false;
      for (push& p : pushes) {
        if (!p.active) continue;
        plays = true;
        for (UInt i = 0; i < length && p.at < p.width; ++i, p.at += 1.0)
          mallet[i] += static_cast<Flt>(p.size * (0.5 - 0.5 * std::cos(2.0 * PI * p.at / p.width)));
        p.active = p.at < p.width;
      }
      input.fill(0.f);
      if (in != nullptr) {
        for (UInt i = 0; i < length; ++i) {
          if (in[i] == 0.f || !std::isfinite(in[i])) continue;
          input[i] = std::clamp(in[i], -LARGEST_INPUT, LARGEST_INPUT);
          plays = true;
        }
      }
      return plays;
    }

    // A group of modes. Each has a sum of its own in `leftSum`: the compiler may not
    // change the order of a sum, and would compute the modes one by one otherwise.
    template <bool DRIVEN, bool MOVES, bool STEREO>
    void modalResonator::render(UInt group, UInt length) {
      using lanes = std::array<Flt, LANES>;
      const auto load = [group](const perMode<Flt>& from) {
        lanes to;
        std::copy_n(from.begin() + group, LANES, to.begin());
        return to;
      };
      lanes x = load(first);
      lanes y = load(second);
      const lanes c = load(cosine);
      const lanes s = load(sine);
      const lanes hit = load(struck);
      const lanes drive = load(now.drive);
      lanes l = load(MOVES ? leftFrom : now.left);
      lanes r = load(MOVES ? rightFrom : now.right);
      lanes lStep{};
      lanes rStep{};
      if (MOVES) {
        for (UInt k = 0; k < LANES; ++k) {
          lStep[k] = (now.left[group + k] - l[k]) / static_cast<Flt>(length);
          rStep[k] = (now.right[group + k] - r[k]) / static_cast<Flt>(length);
        }
      }
      Flt* leftTo = leftSum.data();
      Flt* rightTo = rightSum.data();
      for (UInt i = 0; i < length; ++i, leftTo += LANES, rightTo += LANES) {
        const Flt push = mallet[i];
        const Flt signal = input[i];
        for (std::size_t k = 0; k < LANES; ++k) {
          Flt a = c[k] * x[k] - s[k] * y[k];
          Flt b = s[k] * x[k] + c[k] * y[k];
          if (DRIVEN) {
            // The mallet starts a sine. The signal goes in a quarter turn further, so
            // that a mode takes nothing from what is far below it.
            a += push * hit[k];
            b += signal * drive[k];
          }
          x[k] = a;
          y[k] = b;
          if (MOVES) {
            l[k] += lStep[k];
            r[k] += rStep[k];
          }
          leftTo[k] += b * l[k];
          if (STEREO) rightTo[k] += b * r[k];
        }
      }
      std::copy_n(x.begin(), LANES, first.begin() + group);
      std::copy_n(y.begin(), LANES, second.begin() + group);
    }

    void modalResonator::step(const Flt* in, Flt* leftTo, Flt* rightTo, UInt length) {
      move(length);
      const bool driven = excite(in, length);
      const bool moves = leftFrom != now.left || rightFrom != now.right;
      const bool stereo = leftFrom != rightFrom || now.left != now.right;
      std::fill_n(leftSum.begin(), length * LANES, 0.f);
      if (stereo) std::fill_n(rightSum.begin(), length * LANES, 0.f);

      Flt power = 0.f;
      for (UInt group = 0; group < MAX_MODES; group += LANES) {
        bool& ringing = rings[group / LANES];
        // Nothing can come out of modes that get nothing and hold nothing.
        const bool plays =
            driven && std::any_of(struck.begin() + group, struck.begin() + group + LANES,
                                  [](Flt value) { return value != 0.f; });
        if (!ringing && !plays) continue;
        ringing = true;
        if (driven) {
          if (moves) {
            stereo ? render<true, true, true>(group, length)
                   : render<true, true, false>(group, length);
          } else {
            stereo ? render<true, false, true>(group, length)
                   : render<true, false, false>(group, length);
          }
        } else if (moves) {
          stereo ? render<false, true, true>(group, length)
                 : render<false, true, false>(group, length);
        } else {
          stereo ? render<false, false, true>(group, length)
                 : render<false, false, false>(group, length);
        }

        // What is as good as nothing becomes 0, long before it is so small that the
        // processor slows down.
        std::array<Flt, LANES> size;
        std::array<Flt, LANES> heard;
        for (UInt k = 0; k < LANES; ++k) {
          const UInt i = group + k;
          size[k] = first[i] * first[i] + second[i] * second[i];
          const Flt keep = size[k] < NOTHING ? 0.f : 1.f;
          first[i] *= keep;
          second[i] *= keep;
          heard[k] = size[k] * (now.left[i] * now.left[i] + now.right[i] * now.right[i]);
        }
        Flt largest = 0.f;
        for (UInt k = 0; k < LANES; ++k) {
          largest = std::max(largest, size[k]);
          power += heard[k];
        }
        if (largest < NOTHING) ringing = false;
      }

      // Folded in halves, which the compiler can do for several modes at once too.
      const auto add = [length](std::array<Flt, STEP * LANES>& sum, Flt* to) {
        for (UInt i = 0; i < length; ++i) {
          Flt* s = &sum[i * LANES];
          for (UInt half = LANES / 2; half >= 4; half /= 2) {
            for (UInt k = 0; k < half; ++k)
              s[k] += s[k + half];
          }
          to[i] = (s[0] + s[1]) + (s[2] + s[3]);
        }
        Hold(to, length);
      };
      add(leftSum, leftTo);
      if (stereo) {
        add(rightSum, rightTo);
      } else {
        std::copy_n(leftTo, length, rightTo);
      }

      const bool waits =
          std::any_of(pushes.begin(), pushes.end(), [](const push& p) { return p.active; });
      resting = !driven && !waits && power < SILENT * SILENT;
      if (resting) clear();
    }

    buffer& modalResonator::run(buffer* in, buffer* frequencySignal, buffer* positionSignal,
                                UInt length) {
      Fit(leftOut, length);
      Fit(rightOut, length);
      followRate();
      const Flt* x = in != nullptr ? in->getPtr() : nullptr;
      const Flt* hz = frequencySignal != nullptr ? frequencySignal->getPtr() : nullptr;
      const Flt* where = positionSignal != nullptr ? positionSignal->getPtr() : nullptr;

      for (UInt done = 0; done < length; done += STEP) {
        const UInt part = std::min(STEP, length - done);
        if (hz != nullptr) frequency(hz[done + part - 1]);
        if (where != nullptr) position(where[done + part - 1]);
        const Flt* from = x != nullptr ? x + done : nullptr;
        if (resting && (from == nullptr ||
                        std::all_of(from, from + part, [](Flt sample) { return sample == 0.f; }))) {
          std::fill_n(leftOut.getPtr() + done, part, 0.f);
          std::fill_n(rightOut.getPtr() + done, part, 0.f);
          continue;
        }
        step(from, leftOut.getPtr() + done, rightOut.getPtr() + done, part);
      }
      return leftOut;
    }

    buffer& modalResonator::operator()() {
      return run(nullptr, nullptr, nullptr, STANDARD_BUFFERSIZE);
    }

    buffer& modalResonator::operator()(buffer& in) {
      return run(&in, nullptr, nullptr, Clamp(in.getLength()));
    }

    buffer& modalResonator::operator()(buffer& in, buffer& frequencySignal,
                                       buffer& positionSignal) {
      return run(&in, &frequencySignal, &positionSignal,
                 std::min({Clamp(in.getLength()), frequencySignal.getLength(),
                           positionSignal.getLength()}));
    }

  } // namespace DSP
} // namespace YSE
