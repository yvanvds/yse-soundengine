#pragma once
#include "../dsp/sampling/nameHolder.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

/*
  What a patch and the voices made from it share (issue #1479,
  docs/design/patcher_voice.md).

  The patch the host edits is the *source*. Every `SYNTH::patcherVoice` plays a
  *copy*: a patcherImplementation of its own, built from the source's
  *definition*. The voiceSource is owned by the source and by every voice, so the
  host may destroy the patcher at any moment. The voices then keep the last
  definition.
*/

namespace YSE {
  class pathResolver;

  namespace PATCHER {
    class patcherImplementation;

    /** @brief A patch as text, to build a copy from. */
    struct voiceDefinition {
      /** @brief Goes up when the text or the name differs from the one before. */
      std::uint64_t revision = 0;
      /** @brief The objects by their own storage IDs, which a copy keeps. */
      std::string json;
      /** @brief The name of the source, the automatic one included. */
      std::string name;
      int channels = 1;
      /** @brief The parameters of the patch with their current values. */
      std::vector<std::pair<std::string, float>> parameters;
    };

    class voiceSource {
    public:
      voiceSource(patcherImplementation& live, std::uint64_t busOrigin);
      ~voiceSource() = default;
      voiceSource(const voiceSource&) = delete;
      voiceSource& operator=(const voiceSource&) = delete;
      voiceSource(voiceSource&&) = delete;
      voiceSource& operator=(voiceSource&&) = delete;

      /** @brief Who holds the process-wide names of the source and of every
       *         copy (issue #1459): one ``letGo`` frees them for all. */
      DSP::nameHolder& Names() {
        return names_;
      }

      /** @brief The bus origin the source and its copies share, so what one
       *         voice publishes does not reach the ``.r`` of another. */
      std::uint64_t BusOrigin() const {
        return busOrigin_;
      }

      /** @brief The source as it is now, or as it was when it went. Null for a
       *         source that went before anything asked. Any thread that may
       *         block; never under a patcher's mtx. */
      std::shared_ptr<const voiceDefinition> Definition();

      /**
       *  @brief The source is about to go. When @p keep, voices still need it:
       *         the last definition is taken, and what the source shares by name
       *         stays alive for copies that are still to be made. Again: nothing.
       */
      void Detach(bool keep);

      /** @brief A copy starts to exist: it gets the host's path resolver, now
       *         and when that changes. */
      void Join(patcherImplementation& copy);
      void Leave(patcherImplementation& copy);

      /** @brief Pass the host's path resolver on to every copy. Returns once no
       *         thread is inside the one it replaced on a copy's behalf. */
      void SetPathResolver(pathResolver* resolver, unsigned int timeoutMs);

      /** @brief Name the objects of a copy that do nothing there, once per
       *         definition however many voices there are. */
      void ReportIdle(std::uint64_t revision, const std::string& objects);

      /** @brief A copy refused to write a file. Logs the first time after each
       *         new definition. Any thread, the audio callback included. */
      void ReportRefusedWrite();

    private:
      // Taken before the source's mtx, so never by code that holds one.
      std::mutex definitionMutex_;
      patcherImplementation* live_;
      std::shared_ptr<const voiceDefinition> last_;
      // Sample buffers, buffer sets and cue lists of a source that is gone.
      std::vector<std::shared_ptr<const void>> kept_;
      std::uint64_t reportedIdle_ = 0;

      // Taken after the source's mtx and before that of a copy.
      std::mutex copiesMutex_;
      std::vector<patcherImplementation*> copies_;
      pathResolver* resolver_ = nullptr;
      unsigned int resolveTimeoutMs_ = 0;

      std::atomic<bool> refusedWrite_{false};

      const std::uint64_t busOrigin_;
      DSP::nameHolder names_;
    };

  } // namespace PATCHER
} // namespace YSE
