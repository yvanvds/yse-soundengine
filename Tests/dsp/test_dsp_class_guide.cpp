// The code examples of the DSP classes guide
// (documentation/source/api/dsp_classes.rst, issue #1174). The guide shows
// the code between each pair of `// [guide-<category>]` markers with
// literalinclude, so every example it prints compiles and runs here and
// cannot drift from the classes it describes. Keep the snippets short and
// realistic: construct, set, process a block. The checks after each marker
// pair only make sure the snippet did something; the classes' own test
// files test them properly.
//
// The snippets assume what the guide says they assume: `#include "yse.hpp"`
// and `using namespace YSE;`.

#include <doctest/doctest.h>
#include <cmath>
#include <memory>
#include <vector>
#include "yse.hpp"

using namespace YSE;

namespace {

  bool Finite(DSP::buffer& b) {
    const Flt* s = b.getPtr();
    for (UInt i = 0; i < b.getLength(); ++i)
      if (!std::isfinite(s[i])) return false;
    return true;
  }

  // Stands in for the host's code in the sequencing example.
  UInt handledEvents = 0;
  void HandleEvent(const char* text, UInt length, UInt offset) {
    CHECK(text != nullptr);
    CHECK(length > 0);
    CHECK(offset < STANDARD_BUFFERSIZE);
    handledEvents++;
  }

  float Peak(DSP::buffer& b) {
    const Flt* s = b.getPtr();
    float peak = 0.f;
    for (UInt i = 0; i < b.getLength(); ++i)
      peak = std::fmax(peak, std::fabs(s[i]));
    return peak;
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("dsp class guide: signal generators") {
    // [guide-signal_generators]
    DSP::blSaw saw;
    DSP::adsr envelope;
    envelope.attack(5.f).decay(50.f).sustain(0.5f).release(200.f);
    envelope.trigger(1.f); // a note starts

    DSP::buffer& note = saw(220.f); // one block of a band-limited saw
    note *= envelope(); // shaped by the envelope
    // [/guide-signal_generators]
    CHECK(Finite(note));
    CHECK(Peak(note) > 0.f);
    // [guide-wavetable]
    // Making a set allocates: do it before the audio thread needs it.
    // wavetableSet::load("bells.wav") reads one from a file.
    DSP::wavetableOscillator vowels(DSP::wavetableSet::builtIn(DSP::wavetableSet::VOWELS));
    vowels.frequency(110.f).position(0.25f); // an e
    vowels.warp(DSP::wavetableOscillator::BEND).amount(0.3f);
    DSP::buffer& voice = vowels(); // one block
    // [/guide-wavetable]
    CHECK(Finite(voice));
    CHECK(Peak(voice) > 0.f);
  }

  TEST_CASE("dsp class guide: filters") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(110.f);
    // [guide-filters]
    DSP::lores filter;
    filter.cutoff(800.f).resonance(0.7f);
    DSP::buffer& darker = filter(input); // a resonant low-pass over one block
    // [/guide-filters]
    CHECK(Finite(darker));
    CHECK(Peak(darker) > 0.f);
  }

  TEST_CASE("dsp class guide: delay") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(110.f);
    // [guide-delay]
    DSP::comb comb(50.f); // room for 50 ms of delay
    comb.delay(5.f).gain(1.f).feedforward(0.f).feedback(0.9f);
    DSP::buffer& ringing = comb(input); // y(n) = x(n) + 0.9 y(n - 5 ms)
    // [/guide-delay]
    CHECK(Finite(ringing));
    CHECK(Peak(ringing) > 0.f);
  }

  TEST_CASE("dsp class guide: dynamics") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(110.f);
    input *= 4.f; // far too loud
    // [guide-dynamics]
    DSP::lookaheadLimiter limiter; // one channel
    limiter.threshold(-1.f).release(50.f);
    DSP::buffer& safe = limiter(input);
    Flt reduction = limiter.gainReduction(); // in dB, for a meter
    // [/guide-dynamics]
    CHECK(Finite(safe));
    CHECK(std::isfinite(reduction));
  }

  TEST_CASE("dsp class guide: sampling") {
    // [guide-sampling]
    // Control thread: a named buffer, shared with any ~buffer drums in a patch.
    std::shared_ptr<DSP::sampleBuffer> drums = DSP::sampleBufferRegistry::acquire("drums");
    drums->setSize(4410, 1); // 4410 frames, one channel
    std::vector<Flt> hit(4410, 0.f);
    hit[0] = 1.f;
    drums->setSamples(0, 0, hit.data(), static_cast<UInt>(hit.size()));

    DSP::sampleBufferReader reader(drums); // the audio thread's claim to read it
    DSP::groovePlayer player;
    player.loop(DSP::GROOVE_LOOP::ON);

    // Audio thread, every block: pin the buffer, play it at normal speed.
    DSP::sampleView view = reader.pin();
    DSP::buffer& out = player(view, 1.f);
    // [/guide-sampling]
    CHECK(Finite(out));
  }

  TEST_CASE("dsp class guide: grains") {
    // [guide-grains]
    // Control thread: a recording, here a second of a sine.
    std::shared_ptr<DSP::sampleBuffer> voice = DSP::sampleBuffer::create(1, 48000, 48000.f);
    voice->fillSine(220.f);
    DSP::sampleBufferReader recording(voice);

    DSP::grainPlayer cloud;
    cloud.position(0.3f).speed(0.1f); // from here, ten times slower than it was recorded
    cloud.size(120.f).density(40.f); // grains of 120 ms, 40 per second
    cloud.pitch(7.f).spread(0.8f); // a fifth higher, all over the stereo image

    // Audio thread, once per block:
    cloud(recording.pin());
    DSP::buffer& left = cloud.out(0);
    DSP::buffer& right = cloud.out(1);
    // [/guide-grains]
    CHECK(Finite(left));
    CHECK(Finite(right));
    CHECK(Peak(left) + Peak(right) > 0.f);
  }

  TEST_CASE("dsp class guide: fm") {
    // [guide-fm]
    DSP::fmMatrix bell;
    DSP::fmMatrix::settings op = bell.get(0); // the first operator is the one that is heard
    op.decay = 4.f; // seconds
    op.sustain = 0.f;
    bell.set(0, op);
    op.ratio = 3.5f; // the second one, at 3.5 times the pitch of the note
    op.decay = 2.f;
    bell.set(1, op).modulation(1, 0, 3.f); // moves the phase of the first by 3 radians

    bell.start(440.f, 0.9f); // a note
    DSP::buffer& out = bell(); // one block
    bell.release(); // its key comes up
    // [/guide-fm]
    CHECK(Finite(out));
    CHECK(Peak(out) > 0.f);
  }

  TEST_CASE("dsp class guide: drums") {
    // [guide-drums]
    DSP::hiHat closed;
    DSP::hiHat open;
    open.decay(0.6f).brightness(0.7f); // seconds, to 60 dB down
    open.trigger(0.9f); // a hit; a softer one is also darker
    DSP::buffer& ringing = open.process(); // one block

    // The closed hat stops the open one, which fades out in 6 ms.
    open.choke();
    closed.trigger();
    DSP::buffer& out = closed.process();
    out += open.process();
    // [/guide-drums]
    CHECK(Finite(ringing));
    CHECK(Finite(out));
    CHECK(Peak(out) > 0.f);
  }

  TEST_CASE("dsp class guide: spectral") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(220.f);
    // [guide-spectral]
    DSP::stft analysis(1024, 4); // 1024-point frames, 4 times overlapped
    DSP::spectralPitchShift up(1.5f, analysis.bins());
    DSP::buffer& shifted = analysis(input, up); // every frame a fifth up
    // [/guide-spectral]
    CHECK(Finite(shifted));
  }

  TEST_CASE("dsp class guide: analysis") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(110.f);
    // [guide-analysis]
    DSP::peakTracker peaks;
    peaks.interval(1.f); // report the peak every millisecond
    UInt reports = peaks(input); // how many reports this block made
    Flt loudest = reports > 0 ? peaks.lastReport() : 0.f; // for a meter
    // [/guide-analysis]
    CHECK(reports > 0);
    CHECK(loudest > 0.f);
  }

  TEST_CASE("dsp class guide: math") {
    DSP::blTri lfo;
    DSP::buffer& wobble = lfo(2.f);
    // [guide-math]
    DSP::scale toHz; // -1..1 onto 200..2000 Hz, on a power curve
    toHz.inRange(-1.f, 1.f).outRange(200.f, 2000.f).exponent(2.f);
    DSP::buffer& hz = toHz(wobble);

    DSP::buffer level(hz.getLength());
    level = 0.5f;
    hz *= level; // the buffer has the arithmetic operators of ~* and the rest
    // [/guide-math]
    CHECK(Finite(hz));
    CHECK(Peak(hz) >= 100.f);
  }

  TEST_CASE("dsp class guide: oversampling") {
    DSP::blSaw saw;
    DSP::buffer& input = saw(110.f);
    // [guide-oversampling]
    DSP::oversampler over(4); // room for a factor of up to 4

    DSP::buffer& fast = over.up(input); // one block, at 4 times the rate
    Flt* x = fast.getPtr();
    for (UInt i = 0; i < fast.getLength(); ++i)
      x[i] = std::tanh(3.f * x[i]); // your code
    DSP::buffer& driven = over.down(); // over.latency() samples later
    // [/guide-oversampling]
    CHECK(Finite(driven));
    CHECK(Peak(driven) > 0.f);
  }

  TEST_CASE("dsp class guide: routing") {
    DSP::blSaw sawA;
    DSP::blTri triB;
    DSP::buffer& a = sawA(110.f);
    DSP::buffer& b = triB(220.f);
    // [guide-routing]
    DSP::mixMatrix mix(2, 2); // 2 inputs, 2 outputs
    mix.connect(0, 0).set(1, 1, 0.5f).set(1, 0, 0.25f); // gains ramp over 10 ms

    DSP::buffer* inputs[2] = {&a, &b};
    mix(inputs);
    DSP::buffer& left = mix.output(0);
    DSP::buffer& right = mix.output(1);
    // [/guide-routing]
    CHECK(Finite(left));
    CHECK(Finite(right));
  }

  TEST_CASE("dsp class guide: time") {
    // [guide-time]
    DSP::sampleCounter counter;
    counter.limit(4410).start(); // count 0 to 4409, then wrap
    DSP::buffer& position = counter(); // one block of the sample count
    // [/guide-time]
    CHECK(position.getPtr()[1] > position.getPtr()[0]);
  }

  TEST_CASE("dsp class guide: sequencing") {
    // [guide-sequencing]
    DSP::eventSequencer sequencer;
    sequencer.add(0, 0.25f, "note 60", 7); // sequence 0, at a quarter
    sequencer.add(0, 0.75f, "note 67", 7);
    sequencer.play(true);

    DSP::phasor clock; // the sequence's position, 0 to 1
    sequencer(clock(400.f));
    for (UInt i = 0; i < sequencer.fired(); ++i) {
      const DSP::eventSequencer::firing& event = sequencer.firedEvent(i);
      HandleEvent(event.text, event.length, event.offset); // your code
    }
    // [/guide-sequencing]
    CHECK(sequencer.fired() > 0);
    CHECK(handledEvents == sequencer.fired());
  }

  TEST_CASE("dsp class guide: voices") {
    // [guide-voices]
    DSP::voiceAllocator voices(8); // a pool of 8 voices
    DSP::voiceAllocator::allocation note = voices.noteOn(60);
    // Start the note on voice note.voice. When note.stolen is true, that
    // voice was playing note.stolenPitch, which has to stop first.
    int released = voices.noteOff(60); // the voice that held 60, now free
    // [/guide-voices]
    CHECK(note.voice >= 0);
    CHECK(released == note.voice);
  }

} // TEST_SUITE("dsp")
