#include "voiceRender.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <sndfile.hh>
#include <stdexcept>
#include <thread>

#include "channel/channelInterface.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/physical/modalResonator.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "sound/soundInterface.hpp"
#include "synth/granularVoice.hpp"
#include "synth/stringVoice.hpp"
#include "synth/synthInterface.hpp"
#include "synth/voiceParameters.hpp"
#include "synth/wavetableVoice.hpp"
#include "system.hpp"
#include "utils/misc.hpp"

namespace fs = std::filesystem;

namespace {

  constexpr int VOICES = 8;
  constexpr float SILENT = 1e-4f; // -80 dBFS
  constexpr double LONGEST_TAIL = 10.0; // seconds after the last key goes up

  struct event {
    double time; // in seconds
    int number; // of the note, or of the controller
    float value; // the velocity, or 0 when the key goes up
    bool controller = false;
  };

  // A low, a middle and a high note, one note at four velocities, a chord and a
  // long note.
  std::vector<event> keys() {
    std::vector<event> events;
    double now = 0.0;
    const auto play = [&](const std::vector<int>& notes, float velocity, double hold, double rest) {
      for (const int note : notes)
        events.push_back({now, note, velocity});
      now += hold;
      for (const int note : notes)
        events.push_back({now, note, 0.0f});
      now += rest;
    };
    for (const int note : {36, 60, 84})
      play({note}, 0.8f, 0.7, 0.5);
    for (const float velocity : {0.25f, 0.5f, 0.75f, 1.0f})
      play({60}, velocity, 0.35, 0.25);
    now += 0.4;
    play({48, 60, 64, 67}, 0.8f, 1.5, 0.8);
    play({55}, 0.8f, 5.0, 0.0);
    return events;
  }

  // One chord, four times. With 8 voices every other one plays on other voices.
  std::vector<event> chords() {
    std::vector<event> events;
    double now = 0.0;
    for (int i = 0; i < 4; ++i) {
      for (const int note : {48, 60, 64, 67})
        events.push_back({now, note, 0.8f});
      now += 3.0;
      for (const int note : {48, 60, 64, 67})
        events.push_back({now, note, 0.0f});
      now += 0.5;
    }
    return events;
  }

  // Three long notes, and a controller 2 that goes up to full and down again in each.
  std::vector<event> swells() {
    constexpr int BREATH = 2;
    constexpr int STEPS = 100; // a second, as often as a breath controller sends
    std::vector<event> events;
    double now = 0.0;
    for (const int note : {50, 60, 72}) {
      events.push_back({now, BREATH, 0.0f, true});
      events.push_back({now, note, 0.8f});
      for (int i = 1; i <= 5 * STEPS; ++i) {
        const double at = static_cast<double>(i) / STEPS;
        const double breath = at < 3.5 ? at / 3.5 : (5.0 - at) / 1.5;
        events.push_back({now + at, BREATH, static_cast<float>(breath), true});
      }
      events.push_back({now + 5.0, note, 0.0f});
      now += 5.4;
    }
    return events;
  }

  // A melody in which the keys overlap, and the same one in which they do not.
  std::vector<event> slurs() {
    std::vector<event> events;
    double now = 0.0;
    for (const double overlap : {0.04, -0.04}) {
      for (const std::vector<int>& bar : {std::vector<int>{60, 62, 64, 67, 65, 64, 62, 60},
                                          std::vector<int>{57, 64, 72, 69, 62, 60, 55, 50}}) {
        for (std::size_t i = 0; i < bar.size(); ++i) {
          const bool last = i + 1 == bar.size();
          const double length = last ? 1.25 : 0.25;
          events.push_back({now, bar[i], 0.7f});
          events.push_back({now + length + (last ? 0.0 : overlap), bar[i], 0.0f});
          now += length;
        }
        now += 0.5;
      }
    }
    std::stable_sort(events.begin(), events.end(),
                     [](const event& a, const event& b) { return a.time < b.time; });
    return events;
  }

  // Each drum of the General MIDI kit alone, and then five bars: four of a pattern, with
  // the clap from the third on, and one that goes over the toms to a last hit.
  std::vector<event> beat() {
    constexpr int KICK = 36;
    constexpr int SNARE = 38;
    constexpr int CLAP = 39;
    constexpr int CLOSED = 42;
    constexpr int PEDAL = 44;
    constexpr int OPEN = 46;
    constexpr double STEP = 60.0 / 108.0 / 4.0; // a sixteenth
    std::vector<event> events;
    const auto hit = [&events](double at, int note, float velocity) {
      events.push_back({at, note, velocity});
      events.push_back({at + 0.05, note, 0.0f}); // it rings on
    };
    double now = 0.0;
    for (const int note : {KICK, SNARE, CLAP, CLOSED, OPEN, PEDAL, 41, 43, 45, 47, 48, 50}) {
      hit(now, note, 0.9f);
      now += 0.5;
    }
    now += 0.5;
    for (int bar = 0; bar < 5; ++bar) {
      const auto play = [&](int step, int note, float velocity) {
        hit(now + STEP * (16 * bar + step), note, velocity);
      };
      for (const int step : {0, 7, 10})
        play(step, KICK, step == 7 ? 0.7f : 1.0f);
      if (bar == 4) {
        int step = 4;
        for (const int tom : {50, 48, 47, 45, 43, 41}) {
          play(step++, tom, 0.9f);
          play(step++, tom, 0.65f);
        }
        play(16, KICK, 1.0f);
        play(16, OPEN, 0.9f);
        break;
      }
      for (const int step : {4, 12}) {
        play(step, SNARE, 0.95f);
        if (bar >= 2) play(step, CLAP, 0.8f);
      }
      for (const int step : {9, 15}) // softly
        play(step, SNARE, 0.3f);
      for (int step = 0; step < 14; step += 2)
        play(step, CLOSED, step % 4 == 0 ? 0.8f : 0.5f);
      play(14, OPEN, 0.8f); // until the next bar, or the pedal
      if (bar % 2 == 1) play(15, PEDAL, 0.6f);
    }
    std::stable_sort(events.begin(), events.end(),
                     [](const event& a, const event& b) { return a.time < b.time; });
    return events;
  }

  std::vector<event> phrase(voiceRender::playing how) {
    switch (how) {
    case voiceRender::BEAT:
      return beat();
    case voiceRender::SWELLS:
      return swells();
    case voiceRender::CHORDS:
      return chords();
    case voiceRender::SLURS:
      return slurs();
    case voiceRender::KEYS:
      break;
    }
    return keys();
  }

  // Insert on the master channel: keeps what is played, interleaved.
  class capture final : public YSE::DSP::dspObject {
  public:
    std::vector<float> samples;
    std::size_t channels = 0;
    float blockPeak = 0.0f;
    bool on = false;

    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      if (!on) return;
      channels = buffer.size();
      blockPeak = 0.0f;
      for (UInt i = 0; i < buffer[0].getLength(); ++i) {
        for (YSE::DSP::buffer& channel : buffer) {
          const float sample = channel.getPtr()[i];
          blockPeak = std::max(blockPeak, std::fabs(sample));
          samples.push_back(sample);
        }
      }
    }
  };

  void block() {
    YSE::System().update();
    YSE::System().renderOffline(1);
  }

  // The engine, offline at one sample rate. It leaves the request of the process
  // for a rate as it was.
  class session {
  public:
    explicit session(unsigned int rate) : requested(YSE::System().requestSampleRate()) {
      YSE::System().close();
      YSE::System().requestSampleRate(rate);
      if (!YSE::System().initOffline()) {
        YSE::System().requestSampleRate(requested);
        throw std::runtime_error("the engine does not start");
      }
    }
    ~session() {
      YSE::System().close();
      YSE::System().requestSampleRate(requested);
    }
    session(const session&) = delete;
    session& operator=(const session&) = delete;

  private:
    unsigned int requested;
  };

  void apply(YSE::SYNTH::voiceParameters* list, const voiceRender::setting& s) {
    const int index = list != nullptr ? list->find(s.first) : -1;
    if (index < 0) {
      std::string known;
      for (int i = 0; list != nullptr && i < list->size(); ++i)
        known += (i == 0 ? "" : ", ") + list->info(i)->name;
      throw std::invalid_argument(
          "no parameter \"" + s.first + "\"" +
          (known.empty() ? "; this voice type has none" : "; there are " + known));
    }
    const std::vector<std::string>& labels = list->info(index)->labels;
    const auto label = std::find(labels.begin(), labels.end(), s.second);
    if (label != labels.end()) {
      list->set(index, static_cast<float>(label - labels.begin()));
      return;
    }
    std::size_t used = 0;
    float value = 0.0f;
    try {
      value = std::stof(s.second, &used);
    } catch (const std::exception&) {
      used = 0;
    }
    if (used == 0 || used != s.second.size() || !list->set(index, value))
      throw std::invalid_argument("\"" + s.second + "\" is no value for " + s.first);
  }

  // A string that plays through a wooden box, as that of a guitar (issue #1595). The
  // box takes over from the string: it is heard until it is quiet too.
  class boxedString final : public YSE::SYNTH::stringVoice {
  public:
    boxedString() {
      build();
    }
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY) box.clear();
      YSE::SYNTH::stringVoice::process(intent);
      YSE::DSP::buffer& out = samples[0];
      YSE::DSP::buffer& body = box(out);
      for (UInt i = 0; i < out.getLength(); ++i)
        out.getPtr()[i] = STRING * out.getPtr()[i] + BOX * body.getPtr()[i];
      if (intent == YSE::SS_STOPPED && !box.quiet()) intent = YSE::SS_PLAYING;
    }
    YSE::SYNTH::dspVoice* clone() override {
      return new boxedString(*this);
    }

  private:
    boxedString(const boxedString& other) : YSE::SYNTH::stringVoice(other) {
      build();
    }
    void build() {
      box.table(YSE::DSP::MODAL_BOX).frequency(100.0f).decay(0.35f).brightness(0.8f);
    }

    static constexpr float STRING = 0.4f;
    static constexpr float BOX = 2.5f;
    YSE::DSP::modalResonator box;
  };

  // Something like speech, so that no recording is needed: six seconds on C3 (note 48) that
  // go through five vowels, with a dip before each.
  std::shared_ptr<YSE::DSP::sampleBuffer> speech() {
    constexpr double RATE = 48000.0;
    constexpr double SECONDS = 6.0;
    constexpr double HZ = 130.8128;
    constexpr double TWO_PI = 6.283185307179586;
    constexpr double TOP = 7000.0; // Hz
    struct vowel {
      std::array<double, 3> hz;
      std::array<double, 3> level;
    };
    constexpr std::array<vowel, 5> VOWELS = {{
        {{800.0, 1150.0, 2900.0}, {1.0, 0.5, 0.2}}, // a
        {{400.0, 1700.0, 2600.0}, {1.0, 0.4, 0.25}}, // e
        {{300.0, 2200.0, 3000.0}, {1.0, 0.3, 0.25}}, // i
        {{450.0, 800.0, 2830.0}, {1.0, 0.5, 0.1}}, // o
        {{325.0, 700.0, 2700.0}, {1.0, 0.3, 0.05}}, // u
    }};
    constexpr std::array<double, 3> WIDTHS = {90.0, 130.0, 200.0};

    const auto frames = static_cast<std::size_t>(RATE * SECONDS);
    std::vector<float> samples(frames);
    constexpr std::size_t STEP = 64; // the levels of the harmonics move in lines
    const auto harmonics = static_cast<std::size_t>(TOP / HZ);
    std::vector<double> from(harmonics + 1, 0.0);
    std::vector<double> to(harmonics + 1, 0.0);
    double phase = 0.0;
    for (std::size_t at = 0; at < frames; at += STEP) {
      const double time = static_cast<double>(at + STEP) / RATE;
      const double place = time / SECONDS * static_cast<double>(VOWELS.size());
      const std::size_t which = std::min(static_cast<std::size_t>(place), VOWELS.size() - 1);
      const vowel& now = VOWELS[which];
      const vowel& next = VOWELS[std::min(which + 1, VOWELS.size() - 1)];
      const double inside = place - static_cast<double>(which);
      const double mix = std::clamp((inside - 0.6) / 0.4, 0.0, 1.0);
      const double loud = std::min(1.0, 4.0 * inside) * std::min(1.0, 0.25 + 4.0 * (1.0 - inside));
      from.swap(to);
      for (std::size_t k = 1; k <= harmonics; ++k) {
        double level = 0.0;
        for (std::size_t f = 0; f < WIDTHS.size(); ++f) {
          const double centre = now.hz[f] + (next.hz[f] - now.hz[f]) * mix;
          const double height = now.level[f] + (next.level[f] - now.level[f]) * mix;
          const double off = (static_cast<double>(k) * HZ - centre) / WIDTHS[f];
          level += height / (1.0 + off * off);
        }
        to[k] = 0.35 * loud * level / std::sqrt(static_cast<double>(k));
      }
      for (std::size_t i = 0; i < STEP && at + i < frames; ++i) {
        const double part = static_cast<double>(i) / static_cast<double>(STEP);
        double sum = 0.0;
        for (std::size_t k = 1; k <= harmonics; ++k)
          sum += (from[k] + (to[k] - from[k]) * part) * std::sin(static_cast<double>(k) * phase);
        samples[at + i] = static_cast<float>(sum);
        const double seconds = static_cast<double>(at + i) / RATE;
        phase += TWO_PI * HZ * (1.0 + 0.004 * std::sin(TWO_PI * 4.5 * seconds)) / RATE;
      }
    }
    auto buffer = YSE::DSP::sampleBuffer::create(1, static_cast<UInt>(frames), 48000.0f);
    buffer->setSamples(0, 0, samples.data(), static_cast<UInt>(frames));
    buffer->normalize(0.7f);
    return buffer;
  }

  std::unique_ptr<YSE::SYNTH::dspVoice> makeVoice(const voiceRender::voiceType& type,
                                                  const voiceRender::preset& preset,
                                                  const std::vector<voiceRender::setting>& extra) {
    std::unique_ptr<YSE::SYNTH::dspVoice> voice =
        preset.boxed ? std::make_unique<boxedString>() : YSE::SYNTH::createVoice(type.type);
    if (auto* const wavetables = dynamic_cast<YSE::SYNTH::wavetableVoice*>(voice.get())) {
      for (std::size_t i = 0; i < preset.tables.size(); ++i)
        wavetables->parameters().setWavetable(static_cast<int>(i),
                                              YSE::DSP::wavetableSet::builtIn(preset.tables[i]));
    }
    if (auto* const grains = dynamic_cast<YSE::SYNTH::granularVoice*>(voice.get())) {
      static const std::shared_ptr<YSE::DSP::sampleBuffer> source = speech();
      grains->parameters().setBuffer(source);
    }
    const auto list = voice->parameterList();
    for (const voiceRender::setting& s : preset.settings)
      apply(list.get(), s);
    for (const voiceRender::setting& s : extra)
      apply(list.get(), s);
    return voice;
  }

  // Plays the phrase on `voice` and leaves it in `recorder`.
  void play(YSE::SYNTH::dspVoice& voice, voiceRender::playing how, float volume,
            capture& recorder) {
    YSE::synth synth;
    synth.create().addVoices(voice, VOICES);
    if (how == voiceRender::SLURS) synth.mono(YSE::SYNTH::MONO_LEGATO);
    YSE::sound sound;
    sound.create(synth, nullptr, volume);
    YSE::ChannelMaster().setDSP(&recorder);
    sound.play();
    // The voices are made on another thread.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (synth.getNumVoices() < VOICES) {
      if (std::chrono::steady_clock::now() > deadline)
        throw std::runtime_error("the voices are not made");
      block();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 50; ++i)
      block(); // until the sound is at full volume

    recorder.on = true;
    const double blockTime =
        static_cast<double>(YSE::STANDARD_BUFFERSIZE) / static_cast<double>(YSE::SAMPLERATE);
    const std::vector<event> events = phrase(how);
    std::size_t next = 0;
    int quiet = 0; // blocks
    const double end = events.back().time + LONGEST_TAIL;
    for (long n = 0;; ++n) {
      const double now = static_cast<double>(n) * blockTime;
      for (; next < events.size() && events[next].time <= now; ++next) {
        const event& e = events[next];
        if (e.controller) {
          synth.controller(1, e.number, e.value);
        } else if (e.value > 0.0f) {
          synth.noteOn(1, e.number, e.value);
        } else {
          synth.noteOff(1, e.number);
        }
      }
      block();
      quiet = recorder.blockPeak < SILENT ? quiet + 1 : 0;
      if (next == events.size() && (quiet * blockTime > 0.25 || now > end)) break;
    }
    recorder.on = false;
    YSE::ChannelMaster().setDSP(nullptr);
    block();
  }

  // A bright note into a driven filter that sweeps down over three seconds.
  voiceRender::preset sweep(const std::string& name, const std::string& mode,
                            const std::string& gain) {
    return {name,
            {{"osc1_wave", "saw"},
             {"osc1_level", "0.6"},
             {"osc2_wave", "pulse"},
             {"osc2_detune", "-12"},
             {"osc2_pulse_width", "0.4"},
             {"osc2_level", "0.5"},
             {"filter_model", name},
             {"filter_mode", mode},
             {"filter_drive", "15"},
             {"filter_cutoff", "150"},
             {"filter_resonance", "0.75"},
             {"filter_env_amount", "5"},
             {"filter_decay", "3"},
             {"filter_sustain", "0"},
             {"amp_sustain", "1"},
             {"gain", gain}}};
  }

  // Two saws that are tuned alike, so that only the drift lets them beat.
  voiceRender::preset drifting(const std::string& name, const std::string& amount) {
    return {name,
            {{"osc1_wave", "saw"},
             {"osc1_level", "0.5"},
             {"osc2_wave", "saw"},
             {"osc2_level", "0.5"},
             {"filter_model", "transistor"},
             {"filter_cutoff", "900"},
             {"filter_resonance", "0.3"},
             {"filter_env_amount", "1.5"},
             {"filter_decay", "0.8"},
             {"amp_attack", "0.02"},
             {"amp_release", "0.3"},
             {"drift", amount},
             {"gain", "1"}},
            voiceRender::CHORDS};
  }

  // Two wavetables into a driven filter that sweeps down over three seconds.
  voiceRender::preset wavetableSweep(const std::string& model, const std::string& mode,
                                     const std::string& gain) {
    return {model,
            {{"osc1_position", "1"},
             {"osc1_level", "0.6"},
             {"osc2_position", "0.4"},
             {"osc2_coarse", "-12"},
             {"osc2_level", "0.5"},
             {"filter_model", model},
             {"filter_mode", mode},
             {"filter_drive", "15"},
             {"filter_cutoff", "150"},
             {"filter_resonance", "0.75"},
             {"filter_env_amount", "5"},
             {"env_decay", "3"},
             {"env_sustain", "0"},
             {"amp_sustain", "1"},
             {"gain", gain}},
            voiceRender::KEYS,
            false,
            {YSE::DSP::wavetableSet::SINE_TO_SAW, YSE::DSP::wavetableSet::PULSE_WIDTH}};
  }

  const char* const USAGE = "usage: render_voice TYPE FOLDER [--set NAME=VALUE]... [--rate HZ]\n"
                            "Writes a WAV file for each preset of a voice type, to listen to it.\n";

} // namespace

namespace voiceRender {

  const std::vector<voiceType>& types() {
    static const std::vector<voiceType> all{
        {"sine", YSE::SYNTH::VOICE_SINE, {{"default", {}}}, 0.4f},
        {"va",
         YSE::SYNTH::VOICE_VA,
         {{"bass",
           {{"osc1_wave", "saw"},
            {"osc1_level", "0.6"},
            {"osc2_wave", "pulse"},
            {"osc2_detune", "-12"},
            {"osc2_level", "0.4"},
            {"filter_cutoff", "250"},
            {"filter_resonance", "0.35"},
            {"filter_env_amount", "3"},
            {"filter_decay", "0.35"},
            {"filter_sustain", "0.15"},
            {"amp_sustain", "0.7"},
            {"amp_release", "0.15"},
            {"gain", "1"}}},
          {"pad",
           {{"osc1_wave", "saw"},
            {"osc1_detune", "-0.07"},
            {"osc1_level", "0.4"},
            {"osc2_wave", "saw"},
            {"osc2_detune", "0.07"},
            {"osc2_level", "0.4"},
            {"osc3_wave", "wavetable"},
            {"osc3_detune", "12"},
            {"osc3_level", "0.25"},
            {"wavetable_position", "0.5"},
            {"filter_cutoff", "1500"},
            {"filter_env_amount", "1"},
            {"filter_attack", "0.8"},
            {"filter_sustain", "0.6"},
            {"amp_attack", "0.25"},
            {"amp_release", "1"},
            {"lfo_rate", "0.4"},
            {"lfo_to_wavetable", "0.3"},
            {"gain", "1"}}},
          sweep("transistor", "lowpass_24", "0.5"),
          sweep("diode", "lowpass_24", "1"),
          sweep("sallen_key", "lowpass_12", "0.25"),
          sweep("state_variable", "bandpass", "0.2"),
          drifting("drift_0", "0"),
          drifting("drift_03", "0.3"),
          drifting("drift_1", "1")}},
        {"fm", YSE::SYNTH::VOICE_FM, {{"default", {}}}},
        {"string",
         YSE::SYNTH::VOICE_STRING,
         {{"nylon",
           {{"decay", "3.5"},
            {"brightness", "0.35"},
            {"stiffness", "0.2"},
            {"position", "0.18"},
            {"hardness", "0.3"},
            {"detune", "1.5"},
            {"release", "0.15"}}},
          {"steel",
           {{"decay", "9"},
            {"brightness", "0.6"},
            {"stiffness", "0.4"},
            {"position", "0.12"},
            {"hardness", "0.75"},
            {"detune", "1"},
            {"release", "0.25"}}},
          {"harpsichord",
           {{"decay", "6"},
            {"brightness", "0.7"},
            {"stiffness", "0.3"},
            {"position", "0.07"},
            {"hardness", "0.95"},
            {"detune", "1.5"},
            {"release", "0.1"}}},
          {"struck_low",
           {{"excitation", "strike"},
            {"decay", "10"},
            {"brightness", "0.5"},
            {"stiffness", "0.6"},
            {"position", "0.12"},
            {"hardness", "0.4"},
            {"detune", "1.2"},
            {"release", "0.3"}}},
          {"box",
           {{"decay", "5"},
            {"brightness", "0.5"},
            {"stiffness", "0.25"},
            {"position", "0.16"},
            {"hardness", "0.5"},
            {"detune", "1.5"},
            {"release", "0.15"}},
           KEYS,
           true}},
         0.5f},
        {"modal",
         YSE::SYNTH::VOICE_MODAL,
         {{"string",
           {{"table", "string"},
            {"decay", "5"},
            {"brightness", "0.5"},
            {"position", "0.12"},
            {"hardness", "0.6"}}},
          {"bar",
           {{"table", "bar"},
            {"decay", "5"},
            {"brightness", "0.7"},
            {"position", "0"},
            {"hardness", "0.75"},
            {"key_up", "ring"},
            {"gain", "0.5"}}},
          {"marimba",
           {{"table", "marimba"},
            {"decay", "1.2"},
            {"brightness", "0.35"},
            {"position", "0.45"},
            {"hardness", "0.35"},
            {"key_up", "ring"}}},
          {"bell",
           {{"table", "bell"},
            {"decay", "6"},
            {"decay_tracking", "0.7"},
            {"brightness", "0.75"},
            {"position", "0.08"},
            {"hardness", "0.8"},
            {"key_up", "ring"},
            {"gain", "0.45"}}},
          {"plate",
           {{"table", "plate"},
            {"decay", "4"},
            {"brightness", "0.7"},
            {"position", "0.22"},
            {"hardness", "0.7"},
            {"release", "1"}}},
          {"membrane",
           {{"table", "membrane"},
            {"decay", "0.7"},
            {"brightness", "0.55"},
            {"position", "0.25"},
            {"hardness", "0.5"},
            {"key_up", "ring"}}},
          {"glass",
           {{"table", "glass"},
            {"decay", "2.5"},
            {"brightness", "0.7"},
            {"position", "0.05"},
            {"hardness", "0.8"},
            {"key_up", "ring"},
            {"gain", "0.45"}}},
          {"box",
           {{"table", "box"},
            {"decay", "0.45"},
            {"decay_tracking", "0.3"},
            {"brightness", "0.75"},
            {"position", "0.35"},
            {"hardness", "0.55"},
            {"key_up", "ring"},
            {"gain", "1"}}}},
         0.9f},
        {"reed",
         YSE::SYNTH::VOICE_REED,
         {{"plain", {}},
          {"crescendo", {{"breath_source", "controller"}, {"breath", "1"}}, SWELLS},
          {"slurred", {{"gain", "1"}}, SLURS},
          {"vibrato", {{"vibrato_depth", "18"}, {"vibrato_rate", "5.2"}, {"attack", "0.06"}}}},
         0.9f},
        {"wavetable",
         YSE::SYNTH::VOICE_WAVETABLE,
         {{"pad", // vowels that change slowly, over a saw that is a little lower
           {{"osc1_position", "0.1"},
            {"osc1_env_to_position", "0.6"},
            {"osc1_lfo_to_position", "0.12"},
            {"osc1_fine", "6"},
            {"osc1_level", "0.6"},
            {"osc1_phase_mode", "random"},
            {"osc2_position", "0.6"},
            {"osc2_fine", "-6"},
            {"osc2_level", "0.35"},
            {"osc2_phase_mode", "random"},
            {"sub_level", "0.2"},
            {"filter_model", "state_variable"},
            {"filter_mode", "lowpass_12"},
            {"filter_cutoff", "1500"},
            {"filter_env_amount", "1.5"},
            {"env_attack", "2.5"},
            {"env_decay", "3"},
            {"env_sustain", "0.4"},
            {"env_release", "1.5"},
            {"amp_attack", "0.35"},
            {"amp_sustain", "1"},
            {"amp_release", "1.2"},
            {"lfo_rate", "0.3"},
            {"gain", "0.7"}},
           KEYS,
           false,
           {YSE::DSP::wavetableSet::VOWELS, YSE::DSP::wavetableSet::SINE_TO_SAW}},
          {"bass", // a sine that is modulated by the other one, with a square below
           {{"osc1_position", "0"},
            {"osc1_env_to_position", "0.3"},
            {"osc1_coarse", "-12"},
            {"osc1_level", "0.8"},
            {"osc2_coarse", "-12"},
            {"phase_modulation", "0.6"},
            {"sub_shape", "square"},
            {"sub_level", "0.35"},
            {"filter_cutoff", "300"},
            {"filter_resonance", "0.25"},
            {"filter_drive", "9"},
            {"filter_env_amount", "3.5"},
            {"filter_velocity_amount", "1"},
            {"env_decay", "0.35"},
            {"env_sustain", "0.1"},
            {"env_release", "0.15"},
            {"amp_sustain", "0.7"},
            {"amp_release", "0.12"},
            {"gain", "0.6"}}},
          {"lead", // hard sync that the envelope opens, with vibrato
           {{"osc1_position", "0.9"},
            {"osc1_warp", "sync"},
            {"osc1_warp_amount", "0.35"},
            {"osc1_level", "0.6"},
            {"osc2_position", "0.3"},
            {"osc2_env_to_position", "0.6"},
            {"osc2_fine", "8"},
            {"osc2_level", "0.45"},
            {"filter_model", "sallen_key"},
            {"filter_mode", "lowpass_12"},
            {"filter_cutoff", "3500"},
            {"filter_resonance", "0.3"},
            {"filter_drive", "6"},
            {"env_decay", "0.6"},
            {"env_sustain", "0.5"},
            {"amp_attack", "0.01"},
            {"amp_sustain", "0.9"},
            {"lfo_to_pitch", "0.15"},
            {"lfo_rate", "5.5"},
            {"gain", "0.45"}},
           KEYS,
           false,
           {YSE::DSP::wavetableSet::SINE_TO_SAW, YSE::DSP::wavetableSet::PULSE_WIDTH}},
          wavetableSweep("transistor", "lowpass_24", "0.5"),
          wavetableSweep("diode", "lowpass_24", "1"),
          wavetableSweep("sallen_key", "lowpass_12", "0.25"),
          wavetableSweep("state_variable", "bandpass", "0.17")}},
        {"drums",
         YSE::SYNTH::VOICE_DRUMS,
         {{"round",
           {{"kick_pitch", "46"},
            {"kick_decay", "0.8"},
            {"kick_drop", "20"},
            {"kick_drop_time", "0.12"},
            {"kick_click", "0.15"},
            {"kick_drive", "0.1"},
            {"snare_pitch", "165"},
            {"snare_tone", "0.6"},
            {"snare_snap", "0.45"},
            {"snare_brightness", "0.3"},
            {"clap_pitch", "900"},
            {"hat_closed_metal", "0.4"},
            {"hat_closed_brightness", "0.3"},
            {"hat_open_metal", "0.4"},
            {"hat_open_brightness", "0.3"},
            {"hat_open_decay", "0.9"},
            {"tom_pitch", "75"},
            {"tom_decay", "0.9"},
            {"tom_noise", "0.15"},
            {"variation", "0.15"}},
           BEAT},
          {"hard",
           {{"kick_pitch", "55"},
            {"kick_decay", "0.35"},
            {"kick_drop", "42"},
            {"kick_drop_time", "0.05"},
            {"kick_click", "0.9"},
            {"kick_drive", "0.85"},
            {"snare_pitch", "210"},
            {"snare_decay", "0.12"},
            {"snare_snap", "0.85"},
            {"snare_brightness", "0.8"},
            {"clap_pitch", "1500"},
            {"clap_decay", "0.2"},
            {"hat_closed_metal", "0.9"},
            {"hat_closed_brightness", "0.7"},
            {"hat_closed_decay", "0.05"},
            {"hat_open_metal", "0.9"},
            {"hat_open_brightness", "0.7"},
            {"hat_open_decay", "0.5"},
            {"tom_decay", "0.35"},
            {"tom_drop", "10"},
            {"tom_noise", "0.6"},
            {"variation", "0.05"}},
           BEAT}}},
        {"granular",
         YSE::SYNTH::VOICE_GRANULAR,
         {{"held", // one moment of the first vowel
           {{"root_key", "48"},
            {"position", "0.09"},
            {"spray", "25"},
            {"size", "150"},
            {"density", "50"},
            {"amp_attack", "0.08"}}},
          {"crawl", // from the start, five times slower than it was spoken
           {{"root_key", "48"},
            {"position", "0.02"},
            {"speed", "0.2"},
            {"spray", "8"},
            {"size", "110"},
            {"density", "50"}}},
          {"scatter", // short grains from everywhere, half of them backward
           {{"root_key", "48"},
            {"start", "random"},
            {"spray", "3000"},
            {"size", "70"},
            {"density", "22"},
            {"random_pitch", "0.15"},
            {"reverse", "0.5"},
            {"window", "0.7"},
            {"amp_release", "1.2"}}}},
         0.7f},
        {"matrixfm",
         YSE::SYNTH::VOICE_MATRIX_FM,
         {{"electric_piano", // a tine, a body, and a second body that beats with it
           {{"op1_decay", "3"},         {"op1_sustain", "0"},       {"op1_output", "0.35"},
            {"op1_key_tracking", "-2"}, {"op2_ratio", "14"},        {"op2_velocity", "0.9"},
            {"op2_decay", "0.5"},       {"op2_sustain", "0"},       {"op2_key_tracking", "-6"},
            {"op3_fine", "3"},          {"op3_velocity", "0.8"},    {"op3_decay", "4"},
            {"op3_sustain", "0"},       {"op3_output", "0.45"},     {"op3_key_tracking", "-2"},
            {"op4_fine", "-2"},         {"op4_velocity", "0.8"},    {"op4_decay", "2"},
            {"op4_sustain", "0.1"},     {"op4_key_tracking", "-3"}, {"mod_2_to_1", "1.1"},
            {"mod_4_to_3", "1.7"},      {"mod_4_to_4", "0.3"},      {"gain", "0.8"}}},
          {"bell", // two that ring apart, and a strike
           {{"op1_decay", "7"},     {"op1_sustain", "0"},    {"op1_release", "4"},
            {"op1_output", "0.4"},  {"op2_ratio", "3.51"},   {"op2_velocity", "0.6"},
            {"op2_decay", "5"},     {"op2_sustain", "0"},    {"op2_release", "4"},
            {"op3_ratio", "2.005"}, {"op3_velocity", "0.8"}, {"op3_decay", "4"},
            {"op3_sustain", "0"},   {"op3_release", "3"},    {"op3_output", "0.25"},
            {"op4_ratio", "6.97"},  {"op4_velocity", "0.8"}, {"op4_decay", "1.5"},
            {"op4_sustain", "0"},   {"op4_release", "1.5"},  {"mod_2_to_1", "2.4"},
            {"mod_4_to_3", "1.6"},  {"mod_4_to_1", "0.5"},   {"gain", "0.8"}}},
          {"bass", // feedback that the envelope closes, over a sine an octave lower
           {{"op1_ratio", "0.5"},
            {"op1_decay", "1.5"},
            {"op1_sustain", "0.6"},
            {"op1_release", "0.12"},
            {"op1_output", "0.6"},
            {"op2_ratio", "0.5"},
            {"op2_velocity", "0.7"},
            {"op2_decay", "0.7"},
            {"op2_sustain", "0.25"},
            {"op2_release", "0.12"},
            {"op3_ratio", "0.25"},
            {"op3_velocity", "0.8"},
            {"op3_sustain", "0.7"},
            {"op3_release", "0.12"},
            {"op3_output", "0.35"},
            {"mod_2_to_1", "2.2"},
            {"mod_2_to_2", "1.6"},
            {"gain", "0.9"}}},
          {"ring", // three in a ring that slowly opens, with other waves than a sine
           {{"op1_wave", "triangle"},     {"op1_attack", "0.3"},     {"op1_release", "1.2"},
            {"op1_output", "0.45"},       {"op2_wave", "half_sine"}, {"op2_ratio", "1.503"},
            {"op2_attack", "3.5"},        {"op2_release", "1.2"},    {"op2_output", "0.25"},
            {"op3_wave", "quarter_sine"}, {"op3_ratio", "0.5"},      {"op3_attack", "1.5"},
            {"op3_release", "1.2"},       {"op4_tuning", "fixed"},   {"op4_frequency", "0.35"},
            {"mod_1_to_2", "0.7"},        {"mod_2_to_3", "1.4"},     {"mod_3_to_1", "1.6"},
            {"mod_4_to_3", "2.5"},        {"quality", "4x"},         {"gain", "0.8"}}}},
         0.7f},
    };
    return all;
  }

  std::vector<result> render(const std::string& type, const std::string& folder,
                             const std::vector<setting>& extra, unsigned int rate) {
    const auto found = std::find_if(types().begin(), types().end(),
                                    [&type](const voiceType& t) { return t.name == type; });
    if (found == types().end()) {
      std::string known;
      for (const voiceType& t : types())
        known += (known.empty() ? "" : ", ") + t.name;
      throw std::invalid_argument("no voice type \"" + type + "\"; there are " + known);
    }
    if (rate < 8000 || rate > 192000)
      throw std::invalid_argument("the rate must be from 8000 to 192000 Hz");

    std::vector<result> results;
    for (const preset& p : found->presets) {
      capture recorder;
      {
        const session engine(rate);
        YSE::RandomSeed(1); // the same noise each run
        const auto voice = makeVoice(*found, p, extra); // outlives the synth in play()
        fs::create_directories(folder);
        play(*voice, p.play, found->volume, recorder);
      }
      result r;
      r.file = (fs::path(folder) / (type + "_" + p.name + ".wav")).string();
      const auto frames = static_cast<sf_count_t>(recorder.samples.size() / recorder.channels);
      r.seconds = static_cast<float>(frames) / static_cast<float>(rate);
      double power = 0.0;
      for (const float sample : recorder.samples) {
        r.peak = std::max(r.peak, std::fabs(sample));
        power += static_cast<double>(sample) * sample;
      }
      r.rms = static_cast<float>(std::sqrt(power / static_cast<double>(recorder.samples.size())));
      SndfileHandle out(r.file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT,
                        static_cast<int>(recorder.channels), static_cast<int>(rate));
      if (!out || out.writef(recorder.samples.data(), frames) != frames)
        throw std::runtime_error("cannot write " + r.file);
      results.push_back(r);
    }
    return results;
  }

  int run(int argc, const char* const* argv) {
    std::vector<std::string> names;
    std::vector<setting> extra;
    unsigned int rate = 48000;
    try {
      for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--rate" && i + 1 < argc) {
          const std::string text = argv[++i];
          if (text.empty() || text.size() > 6 ||
              text.find_first_not_of("0123456789") != std::string::npos)
            throw std::invalid_argument("\"" + text + "\" is no rate in Hz");
          rate = static_cast<unsigned int>(std::stoul(text));
        } else if (arg == "--set" && i + 1 < argc) {
          const std::string text = argv[++i];
          const std::size_t equals = text.find('=');
          if (equals == std::string::npos)
            throw std::invalid_argument("--set needs NAME=VALUE, not \"" + text + "\"");
          extra.emplace_back(text.substr(0, equals), text.substr(equals + 1));
        } else {
          names.push_back(arg);
        }
      }
      if (names.size() != 2 || names[0].compare(0, 2, "--") == 0 ||
          names[1].compare(0, 2, "--") == 0) {
        std::fputs(USAGE, stderr);
        return 2;
      }
      for (const result& r : render(names[0], names[1], extra, rate)) {
        std::printf("%s: %.1f s, peak %.1f dBFS%s\n", r.file.c_str(), r.seconds,
                    20.0 * std::log10(std::max(r.peak, 1e-10f)),
                    r.peak > 1.0f     ? ", CLIPS"
                    : r.peak < SILENT ? ", SILENT"
                                      : "");
      }
    } catch (const std::invalid_argument& e) {
      std::fprintf(stderr, "render_voice: %s\n", e.what());
      return 2;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "render_voice: %s\n", e.what());
      return 1;
    }
    return 0;
  }

} // namespace voiceRender
