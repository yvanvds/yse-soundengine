/*
  ==============================================================================

    patcherVoice.cpp
    A patch as the sound of a YSE::synth voice (issue #1479).

  ==============================================================================
*/

#include "patcherVoice.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <string>

#include "../headers/constants.hpp"
#include "../implementations/logImplementation.h"
#include "../patcher/patcher.hpp"
#include "../patcher/patcherImplementation.h"
#include "../patcher/voiceNote.h"
#include "../patcher/voiceSource.h"

namespace YSE {
  namespace SYNTH {

    namespace {

      // How long a voice takes to fade when it is cut off or ended from outside.
      constexpr Flt kFadeSeconds = 0.005f;
      // Below this level (-90 dBFS) for this long, a released voice is over.
      constexpr Flt kSilence = 3.1623e-5f;
      constexpr Dbl kSilenceSeconds = 0.1;

      int Samples(Flt seconds) {
        return std::max(1, static_cast<int>(seconds * static_cast<Flt>(SAMPLERATE)));
      }

      bool Silent(DSP::buffer& block) {
        const Flt* p = block.getPtr();
        for (UInt i = 0; i < block.getLength(); i++) {
          // Not a number is not silent.
          if (!(std::fabs(p[i]) < kSilence)) return false;
        }
        return true;
      }

      // Only the start values of the controllers: a patch has no use for the keys.
      class patchKeyboard final : public keyboardState {
      public:
        explicit patchKeyboard(std::shared_ptr<PATCHER::voiceSource> source)
          : source_(std::move(source)) {
          // A synth has one for the voices of a patch, or more when they are on
          // several MIDI channels. Then it counts for more, which only costs time in
          // an offline render (issue #1689).
          source_->StoreUser().players.fetch_add(1, std::memory_order_relaxed);
        }
        ~patchKeyboard() override {
          source_->StoreUser().players.fetch_sub(1, std::memory_order_relaxed);
        }
        patchKeyboard(const patchKeyboard&) = delete;
        patchKeyboard& operator=(const patchKeyboard&) = delete;
        patchKeyboard(patchKeyboard&&) = delete;
        patchKeyboard& operator=(patchKeyboard&&) = delete;

        bool noteOn(int, Flt, const Flt*, const noteLink&) override {
          return true;
        }
        void noteOff(int) override {}
        void allNotesOff() override {}
        bool slurs() const override {
          return false;
        }
        void startControllers(Flt* controllers) const override {
          source_->StartControllers(controllers);
        }
        // An edit can bring another .voicectl (issue #1480).
        std::uint64_t startRevision() const override {
          return source_->StartRevision();
        }
        const void* instrument() const override {
          return source_.get();
        }

      private:
        std::shared_ptr<PATCHER::voiceSource> source_;
      };

    } // namespace

    patcherVoice::patcherVoice(patcher& source) : dspVoice(1) {
      if (source.pimpl == nullptr) {
        INTERNAL::LogImpl().emit(
            E_ERROR, "patcherVoice: the patcher has not been created; the voice is silent");
        return;
      }
      source_ = source.pimpl->Voices();
      source_->AddVoice();
      source.pimpl->ServeVoices();
    }

    patcherVoice::patcherVoice(const patcherVoice& prototype)
      : dspVoice(prototype), source_(prototype.source_), releaseLimit_(prototype.releaseLimit_) {
      if (source_ == nullptr) return;
      source_->AddVoice();
      try {
        slot_ = PATCHER::voiceSource::Join(source_, graph_);
      } catch (const std::exception& e) {
        INTERNAL::LogImpl().emit(E_ERROR,
                                 std::string("patcherVoice: cannot copy the patch; the voice is "
                                             "silent: ") +
                                     e.what());
      }
    }

    patcherVoice::~patcherVoice() {
      if (slot_ != nullptr) source_->Leave(*slot_);
      PATCHER::patcherImplementation::Discard(graph_);
      if (source_ != nullptr) source_->RemoveVoice();
    }

    patcherVoice& patcherVoice::releaseLimit(Flt seconds) {
      releaseLimit_ = seconds > 0.f ? seconds : 0.f;
      return *this;
    }

    dspVoice* patcherVoice::clone() {
      return new patcherVoice(*this);
    }

    std::unique_ptr<keyboardState> patcherVoice::createKeyboardState() const {
      if (graph_ == nullptr) return nullptr;
      return std::make_unique<patchKeyboard>(source_);
    }

    void patcherVoice::place(int number, int voices) {
      if (graph_ == nullptr) return;
      graph_->Note()->number = number;
      graph_->Note()->voices = voices;
      source_->Place(*slot_, number, voices);
    }

    void patcherVoice::frequency(Flt midiNote) {
      dspVoice::frequency(midiNote);
      midiNote_.store(midiNote, std::memory_order_relaxed);
    }

    bool patcherVoice::restarts() const {
      return slot_ != nullptr && slot_->pending.load(std::memory_order_relaxed) == nullptr;
    }

    void patcherVoice::takenAway() {
      if (!playing_) return;
      playing_ = false;
      cut_ = true;
      graph_->EndRun();
    }

    void patcherVoice::suspended() {
      // Nothing empties the queues of the copy until the sound renders again. Out
      // of its run, whoever sends to it does (issue #1480).
      if (graph_ != nullptr) graph_->EndRun();
    }

    void patcherVoice::TakeNewest() {
      if (slot_->pending.load(std::memory_order_relaxed) == nullptr) return;
      // The pool has not freed the one before yet. Then this note plays as the
      // last one did.
      if (slot_->retired.load(std::memory_order_acquire) != nullptr) return;
      PATCHER::patcherImplementation* next =
          slot_->pending.exchange(nullptr, std::memory_order_acq_rel);
      if (next == nullptr) return;
      graph_->EndRun();
      slot_->retired.store(graph_, std::memory_order_release);
      graph_ = next;
      // It never had a gate, and nothing of the note before is in it.
      playing_ = false;
      gateOpen_ = false;
      cut_ = false;
    }

    bool patcherVoice::Start(bool goesOn) {
      PATCHER::voiceNote& note = *graph_->Note();
      note.start = true;
      note.reopen = cut_ || gateOpen_;
      note.gate = true;
      note.ForgetAnswer();
      if (!graph_->RenderNote()) return false;
      playing_ = true;
      released_ = false;
      gateOpen_ = true;
      if (goesOn) {
        // Up again from the level that a fade is at.
        fadeIn_ = fadeLength_ -
                  (fadeLength_ - fadeIn_) * (fadeOut_ > 0 ? fadeOut_ : fadeLength_) / fadeLength_;
      } else {
        fadeLength_ = Samples(kFadeSeconds);
        fadeIn_ = cut_ ? fadeLength_ : 0;
      }
      fadeOut_ = 0;
      cut_ = false;
      silent_ = 0.;
      sinceRelease_ = 0.;
      return true;
    }

    void patcherVoice::End(SOUND_STATUS& intent) {
      playing_ = false;
      intent = SS_STOPPED;
      graph_->EndRun();
    }

    void patcherVoice::Fade(DSP::buffer& out) {
      if (fadeIn_ == 0 && fadeOut_ == 0) return;
      Flt* p = out.getPtr();
      const Flt step = 1.f / static_cast<Flt>(fadeLength_);
      const bool ending = fadeOut_ > 0;
      for (UInt i = 0; i < out.getLength(); i++) {
        if (fadeIn_ > 0) p[i] *= 1.f - static_cast<Flt>(fadeIn_--) * step;
        if (ending) p[i] *= fadeOut_ > 0 ? static_cast<Flt>(--fadeOut_) * step : 0.f;
      }
    }

    void patcherVoice::process(SOUND_STATUS& intent) {
      DSP::buffer& out = samples[0];
      out = 0.f;
      if (graph_ == nullptr) {
        intent = SS_STOPPED;
        return;
      }

      const bool starts = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool goesOn = intent == SS_WANTSTORESTART && playing_;
      if (starts && !goesOn) TakeNewest();

      PATCHER::voiceNote& note = *graph_->Note();
      note.pitch = midiNote_.load(std::memory_order_relaxed);
      note.velocity = getVelocity();
      note.pressure = getAftertouch();
      note.bend = getPitchWheel();
      note.timbre = getTimbre();
      note.semitones = getPitchBend();
      note.controllers = controllers();

      if (starts) {
        // A control thread can hold the graph for a moment. The note waits for
        // the next block then: the intent stays.
        if (!Start(goesOn)) return;
        intent = SS_PLAYING;
      } else {
        if (!playing_) {
          // It ended while the synth faded it out for another note.
          intent = SS_STOPPED;
          return;
        }
        if (intent != SS_PLAYING && !released_) {
          released_ = true;
          note.gate = false;
          gateOpen_ = false;
          // Nothing in the patch hears the release.
          if (!note.gateConnected) fadeOut_ = fadeLength_;
        }
        if (!graph_->RenderNote()) return;
      }

      for (const DSP::buffer& channel : graph_->output)
        out += channel;

      const Dbl length = static_cast<Dbl>(out.getLength());
      const bool silent = Silent(out);

      if (note.Over()) {
        // Over its whole length, for a patch that says it too early.
        if (!silent) {
          cut_ = true;
          Fade(out);
          Flt* p = out.getPtr();
          for (UInt i = 0; i < out.getLength(); i++)
            p[i] *= 1.f - static_cast<Flt>(i + 1) / static_cast<Flt>(length);
        }
        End(intent);
        return;
      }

      if (released_) {
        sinceRelease_ += length;
        if (releaseLimit_ > 0.f && fadeOut_ == 0 &&
            sinceRelease_ >= static_cast<Dbl>(releaseLimit_) * static_cast<Dbl>(SAMPLERATE)) {
          fadeOut_ = fadeLength_;
          cut_ = true; // it still sounds, so the next note fades in
        }
      }

      const bool fading = fadeOut_ > 0;
      Fade(out);
      if (fading) {
        if (fadeOut_ == 0) End(intent);
        return;
      }

      // Only without a ~thispoly that said something: the key is up and nothing
      // has been heard for a while.
      if (!released_ || note.Answers()) return;
      silent_ = silent ? silent_ + length : 0.;
      if (silent_ >= kSilenceSeconds * static_cast<Dbl>(SAMPLERATE)) End(intent);
    }

  } // namespace SYNTH
} // namespace YSE
