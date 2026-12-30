/*
  ==============================================================================

    grainPlayer.cpp
    A sample buffer played as a cloud of grains (issue #1601).

  ==============================================================================
*/

#include "grainPlayer.hpp"

#include <algorithm>
#include <cmath>

#include "../generators/whiteSource.hpp"
#include "../interpolate4.hpp"
#include "sampleBuffer.hpp"

using namespace YSE::DSP;

namespace {

  constexpr Dbl QUARTER_PI = 0.78539816339744831;
  constexpr Dbl ROOT_2 = 1.41421356237309505;

  // The part of a grain that each of its edges takes.
  constexpr Flt SQUARE_EDGE = 0.05f;
  constexpr Flt BELL_EDGE = 0.5f;

  // An edge: from 0 to 1. With the same edge upside down it adds up to 1, so that bells
  // that overlap evenly are level.
  inline Flt Edge(Flt x) {
    return x * x * (3.f - 2.f * x);
  }
  // The mean of its square, and how much of the power an edge therefore takes away.
  constexpr Dbl EDGE_POWER = 13.0 / 35.0;

  void Set(Flt& value, Flt wanted, Flt lowest, Flt highest) {
    if (std::isfinite(wanted)) value = std::clamp(wanted, lowest, highest);
  }

  // The position goes round, but 0 and 1 themselves are places.
  Dbl Round(Dbl position) {
    return position >= 0.0 && position <= 1.0 ? position : position - std::floor(position);
  }

  Dbl EngineRate() {
    return YSE::SAMPLERATE > 0 ? static_cast<Dbl>(YSE::SAMPLERATE) : 44100.0;
  }

} // namespace

grainPlayer::grainPlayer(UInt count)
  : outputs(count > 1 ? 2 : 1, buffer(YSE::STANDARD_BUFFERSIZE)), random(detail::NewWhiteSeed()) {}

grainPlayer& grainPlayer::position(Flt value) {
  if (std::isfinite(value)) head = std::clamp(static_cast<Dbl>(value), 0.0, 1.0);
  return *this;
}
grainPlayer& grainPlayer::speed(Flt value) {
  Set(travel, value, -FASTEST, FASTEST);
  return *this;
}
grainPlayer& grainPlayer::size(Flt ms) {
  Set(length, ms, SHORTEST, LONGEST);
  return *this;
}
grainPlayer& grainPlayer::density(Flt perSecond) {
  Set(rate, perSecond, 0.f, DENSEST);
  return *this;
}
grainPlayer& grainPlayer::spray(Flt ms) {
  Set(scatter, ms, 0.f, WIDEST);
  return *this;
}
grainPlayer& grainPlayer::pitch(Flt semitones) {
  Set(transposition, semitones, -HIGHEST, HIGHEST);
  return *this;
}
grainPlayer& grainPlayer::randomPitch(Flt semitones) {
  Set(detune, semitones, 0.f, MOST_DETUNE);
  return *this;
}
grainPlayer& grainPlayer::reverse(Flt share) {
  Set(backward, share, 0.f, 1.f);
  return *this;
}
grainPlayer& grainPlayer::jitter(Flt amount) {
  Set(randomness, amount, 0.f, 1.f);
  return *this;
}
grainPlayer& grainPlayer::window(Flt shape) {
  Set(roundness, shape, 0.f, 1.f);
  return *this;
}
grainPlayer& grainPlayer::spread(Flt amount) {
  Set(width, amount, 0.f, 1.f);
  return *this;
}

grainPlayer& grainPlayer::clear() {
  sounding = 0;
  until = 0.0;
  late = 0.0;
  last = {};
  bridging = 0;
  return *this;
}

Dbl grainPlayer::Random() {
  return detail::NextWhite(random);
}

void grainPlayer::Start(const sampleView& view, Dbl offset, Dbl where) {
  // Always the same number of draws, so that a setting does not change the other values.
  const Dbl sprayed = Random() * static_cast<Dbl>(scatter);
  const Dbl detuned = Random() * static_cast<Dbl>(detune);
  const bool reversed = 0.5 + 0.5 * Random() < static_cast<Dbl>(backward);
  const Dbl side = Random() * static_cast<Dbl>(width);
  if (sounding == MOST_GRAINS) return;

  const Dbl engine = EngineRate();
  const auto end = static_cast<Dbl>(view.frames() - 1);
  const Dbl step = static_cast<Dbl>(view.sampleRate()) / engine *
                   std::exp2((static_cast<Dbl>(transposition) + detuned) / 12.0);
  const Dbl samples = std::min(static_cast<Dbl>(length) * 0.001 * engine, end / step);
  if (samples < 2.0) return; // of a few frames nothing can be heard

  // Within the buffer: what the spray puts past an end comes back from there.
  const Dbl room = std::max(end - samples * step, 0.0);
  Dbl begin = std::min(where * end, room) + sprayed * 0.001 * static_cast<Dbl>(view.sampleRate());
  if (begin < 0.0) begin = -begin;
  if (begin > room) begin = 2.0 * room - begin;
  begin = std::clamp(begin, 0.0, room);

  const Dbl first = std::ceil(offset);
  const Dbl passed = first - offset; // since it began, at its first sample
  grain& g = pool[sounding];
  g.frame = reversed ? begin + (samples - passed) * step : begin + passed * step;
  g.step = reversed ? -step : step;
  g.at = static_cast<Flt>(passed);
  g.length = static_cast<Flt>(samples);
  const Dbl edge = SQUARE_EDGE + (BELL_EDGE - SQUARE_EDGE) * static_cast<Dbl>(roundness);
  g.edge = static_cast<Flt>(1.0 / (edge * samples));

  // By the power of the grains that sound at once, which add up as noise does. Fewer than
  // one is not made louder.
  const Dbl overlap =
      std::min(samples * static_cast<Dbl>(rate) / engine, static_cast<Dbl>(MOST_GRAINS));
  const Dbl power = overlap * (1.0 - 2.0 * edge * (1.0 - EDGE_POWER));
  const Dbl gain = 1.0 / std::sqrt(std::max(power, 1.0));
  if (outputs.size() == 1) {
    g.gain = {static_cast<Flt>(gain), 0.f};
  } else {
    const Dbl angle = QUARTER_PI * (1.0 + side);
    g.gain = {static_cast<Flt>(gain * ROOT_2 * std::cos(angle)),
              static_cast<Flt>(gain * ROOT_2 * std::sin(angle))};
  }

  ++births;
  if (Play(g, view, static_cast<UInt>(first), outputs[0].getLength())) ++sounding;
}

bool grainPlayer::Play(grain& g, const sampleView& view, UInt from, UInt samples) {
  using block = std::array<Flt, YSE::STANDARD_BUFFERSIZE>;
  const auto remaining = static_cast<UInt>(std::ceil(g.length - g.at));
  const UInt count = std::min(samples - from, remaining);

  // Away from the ends of the buffer, where most grains are, sampleView::cubic does not have
  // to look at them. This gives the same samples in less time.
  const Dbl begin = g.frame;
  const Dbl step = g.step;
  const Dbl finish = begin + step * static_cast<Dbl>(count);
  const bool inside = std::min(begin, finish) >= 2.0 &&
                      std::max(begin, finish) < static_cast<Dbl>(view.frames()) - 4.0;
  const auto read = [&](UInt channel, block& sound) {
    const Flt* const recorded = view.channel(channel);
    for (UInt i = 0; i < count; ++i) {
      const Dbl at = begin + step * static_cast<Int>(i);
      if (!inside) {
        sound[i] = view.cubic(channel, at);
        continue;
      }
      const auto index = static_cast<Int>(at);
      const Flt* const s = recorded + index;
      sound[i] = interpolate4::kernel(detail::LoadSample(s - 1), detail::LoadSample(s),
                                      detail::LoadSample(s + 1), detail::LoadSample(s + 2),
                                      static_cast<Flt>(at - index));
    }
  };
  block one;
  block two;
  const bool stereo = view.channels() > 1;
  read(0, one);
  if (stereo) read(1, two);
  if (stereo && outputs.size() == 1) {
    for (UInt i = 0; i < count; ++i)
      one[i] = 0.5f * (one[i] + two[i]);
  }

  block level;
  const Flt at = g.at;
  const Flt whole = g.length;
  const Flt edge = g.edge;
  for (UInt i = 0; i < count; ++i) {
    const Flt now = at + static_cast<Flt>(static_cast<Int>(i));
    level[i] = Edge(std::min(std::min(now, whole - now) * edge, 1.f));
  }
  for (std::size_t c = 0; c < outputs.size(); ++c) {
    const block& sound = stereo && c == 1 ? two : one;
    Flt* const out = outputs[c].getPtr() + from;
    const Flt gain = g.gain[c];
    for (UInt i = 0; i < count; ++i)
      out[i] += gain * level[i] * sound[i];
  }

  g.frame = finish;
  g.at += static_cast<Flt>(count);
  return count < remaining;
}

void grainPlayer::Refit(const sampleView& view) {
  const Dbl end = view.empty() ? -1.0 : static_cast<Dbl>(view.frames() - 1);
  for (UInt i = 0; i < sounding;) {
    const grain& g = pool[i];
    const Dbl finish = g.frame + g.step * static_cast<Dbl>(g.length - g.at);
    // Half a frame, for what the sum of the steps is off.
    if (std::max(g.frame, finish) > end + 0.5)
      pool[i] = pool[--sounding];
    else
      ++i;
  }
}

buffer& grainPlayer::operator()(const sampleView& view, UInt samples) {
  samples = std::min(samples, YSE::STANDARD_BUFFERSIZE);
  for (buffer& b : outputs) {
    if (b.getLength() != samples) b.resize(samples); // within its capacity
    b = 0.f;
  }
  if (samples == 0) return outputs[0];

  const bool other = view.channel(0) != source || view.version() != version;
  const bool jumps = other && (sounding > 0 || bridging > 0);
  source = view.channel(0);
  version = view.version();
  if (other) Refit(view);

  for (UInt i = 0; i < sounding;) {
    if (Play(pool[i], view, 0, samples))
      ++i;
    else
      pool[i] = pool[--sounding];
  }

  if (view.frames() > 1 && view.channels() > 0) {
    const Dbl engine = EngineRate();
    const Dbl perSample = static_cast<Dbl>(rate) / engine; // grains
    const Dbl moves = static_cast<Dbl>(travel) * static_cast<Dbl>(view.sampleRate()) / engine /
                      static_cast<Dbl>(view.frames() - 1);
    const auto block = static_cast<Dbl>(samples);
    if (perSample > 0.0) {
      Dbl now = until / perSample;
      while (now < block) {
        Start(view, now, Round(head + moves * now));
        // Each grain has a share of the time, and begins somewhere in it.
        const Dbl next = (0.5 + 0.5 * Random()) * static_cast<Dbl>(randomness);
        now += (1.0 + next - late) / perSample;
        late = next;
      }
      until = (now - block) * perSample;
    }
    head = Round(head + moves * block);
  }

  for (std::size_t c = 0; c < outputs.size(); ++c) {
    Flt* const out = outputs[c].getPtr();
    if (jumps) jump[c] = last[c] - out[0];
    if (jumps || bridging > 0) {
      UInt left = jumps ? BRIDGE : bridging;
      for (UInt i = 0; i < samples && left > 0; ++i, --left)
        out[i] += jump[c] * Edge(static_cast<Flt>(left) / static_cast<Flt>(BRIDGE));
    }
    last[c] = out[samples - 1];
  }
  if (jumps) bridging = BRIDGE;
  bridging -= std::min(bridging, samples);
  return outputs[0];
}
