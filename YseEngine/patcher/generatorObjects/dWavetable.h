#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "../pObject.h"
#include "../io/fileBacklog.h"
#include "../io/fileScheduler.h"
#include "../../dsp/generators/wavetableOscillator.hpp"
#include "../../dsp/generators/wavetableSet.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~wavetable``: an oscillator that moves through a set of waveforms, wrapping
     *         ``DSP::wavetableOscillator`` and ``DSP::wavetableSet`` (issue #1597).
     *
     *  The wrapper only maps pins, messages, arguments and files onto the DSP classes.
     *
     *  - Inlet 0: the frequency in Hz; inlet 1: the position in the set; inlet 2: the amount
     *    of the warp; inlet 3: the phase input. Each is a number or a signal; the number is
     *    used while no signal is connected (#1036).
     *  - Any inlet takes words, in any letter case: a built-in set (``saw``, ``pulse``,
     *    ``vowels``), a warp (``none``, ``bend``, ``sync``, ``mirror``, ``phase``),
     *    ``frequency``, ``position`` and ``amount`` with a number, ``read <file>`` with
     *    ``frame <samples>`` after it for the length of a frame, ``reset``, and up to three
     *    bare numbers for the frequency, the position and the amount. One message can have
     *    several of these.
     *  - Outlet: the signal.
     *  - Parameter: ``set``, the creation arguments: the same words and numbers. A first word
     *    that is none of these is a file.
     *
     *  ### Sets are made in the background
     *
     *  A message packs the set it asks for into a fixed record for the patcher's
     *  ``fileScheduler`` (wait-free, no allocation); a file name goes through the host's path
     *  resolver (issue #1255). The task finds the oscillator by id, so it survives the
     *  object's deletion. It makes the set and gives it to the oscillator, which fades to it.
     *  A further task lets go of the old one. The set of the arguments is there at once: a
     *  file is read when the object joins its patcher, as ``~buffer`` does, unless the host
     *  resolves paths.
     *
     *  **Saving.** The arguments are saved, and the set that a message gave in place of the
     *  one they name. The other messages are not.
     *
     *  Settings reach the audio thread through atomics, read at the start of each block.
     */
    PATCHER_CLASS(dWavetable, YSE::OBJ::D_WAVETABLE)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_CLEAR
    _PARM_PARSE

    _FLOAT_IN(SetNumber)
    _INT_IN(SetNumberInt)

    ~dWavetable() override;

    void SetParent(pObject* newParent) override;
    void DeliverFileResult(const fileResult& result, YSE::THREAD thread) override;
    bool DumpState(nlohmann::json::value_type& json) override;
    void RestoreState(const nlohmann::json::value_type& json) override;

    /** @brief The DSP class. Its audio-thread state only while no block runs (tests). */
    DSP::wavetableOscillator& Oscillator();

    /** @brief Sets that were asked for and could not be made. Diagnostics and tests. */
    std::uint64_t FailedTasks() const {
      return failed.load(std::memory_order_relaxed);
    }

  private:
    struct shared; // the oscillator and what it plays, for the object and its tasks
    struct setTask;

    // A set that words ask for: a file, or one of the built-in ones.
    struct request {
      std::string_view file;
      int builtIn = -1;
      float frame = 0.f; // the length of one in the file; 0 when it is not given
      bool Any() const {
        return builtIn >= 0 || !file.empty();
      }
    };
    // Where in a list of words and numbers the reading is.
    struct reader {
      std::atomic<float>* named = nullptr; // what the word before a number was for
      bool wantsFile = false; // the word before was `read`
      bool wantsFrame = false; // or `frame`
      int bare = 0; // how many numbers had no word
      request set;
    };
    // Reads one word or number. False when it means nothing: the rest is skipped then.
    bool Read(std::string_view token, reader& at);
    std::atomic<float>* Number(int inlet);

    // Control thread: makes the set now, or asks for it when the host resolves paths.
    void Load(const request& set);
    // Any thread, no allocation. `text` is what a log line calls it.
    bool Submit(const request& set, const char* text, std::size_t textLength);
    bool Submit(setTask& task, bool resolve, const char* text, std::size_t textLength);

    // The background pool: these never touch the object.
    static bool RunTask(char* args, std::size_t argBytes);
    static bool RunPathTask(char* args, std::size_t argBytes, const char* path);

    std::shared_ptr<shared> state; // made at construction, never replaced
    std::uint64_t id = 0; // how a task finds it

    std::vector<std::string> arguments;
    std::string argumentFile; // empty for a built-in set
    int argumentSet = DSP::wavetableSet::SINE_TO_SAW;
    float argumentFrame = 0.f;
    bool filePending = false; // until SetParent reads it

    std::atomic<float> frequency{DSP::wavetableOscillator::DEFAULT_FREQUENCY};
    std::atomic<float> position{0.f};
    std::atomic<float> amount{0.f};
    std::atomic<float> phase{0.f};
    std::atomic<int> warp{DSP::wavetableOscillator::NONE};
    std::atomic<bool> resetRequested{false};

    std::atomic<bool> collectQueued{false};
    std::atomic<std::uint64_t> failed{0};
    fileLossNotice notice; // a lost request's log line (issue #1377)
  };

} // namespace PATCHER
} // namespace YSE
