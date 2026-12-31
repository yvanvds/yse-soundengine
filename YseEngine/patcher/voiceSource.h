#pragma once
#include "../dsp/sampling/nameHolder.hpp"
#include "../headers/types.hpp"
#include "../internal/namedBus.h"
#include "messageCause.h"
#include "startWrites.h"
#include "storeUsers.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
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

  The copies follow the source (issue #1480), in two ways:

  - What only changes a number (a `SetParams`, a message, a value from the bus, a
    name) is a `voiceMessage`. The source posts it, and every copy gets it, in the
    order they were posted.
  - Anything else changes the structure. Edited() marks it, and once the edits
    pause a job on the background pool builds a new copy for every voice. The voice
    finds it in its `voiceSlot` when it starts a note.

  Locks, in the order they are taken: definitionMutex_, the source's mtx,
  copiesMutex_, a copy's mtx. Nothing is ever sent into a copy under one of them,
  because what it causes may come back here. The audio thread takes none.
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
      struct object {
        unsigned int id; ///< the storage ID, which the copy keeps
        /** @brief Its ``InstanceTag()``. A copy finds an object by this: an ID can
         *         come back on another one. */
        std::uint64_t instance;
        std::uint64_t startsAs; ///< its ``StartsAs()``
        std::shared_ptr<startWrites> loadSends; ///< its ``LoadSends()``
      };
      std::vector<object> objects;
      /** @brief ``voiceSource::Edits()`` when this was taken. */
      std::uint64_t edits = 0;
    };

    /** @brief Something the host sent to the source, for the copies as well. */
    struct voiceMessage {
      enum class Target : std::uint8_t {
        Receiver, ///< whatever ``PassData`` finds under ``name``
        Parameter, ///< the parameter ``name``
        Inlet, ///< inlet ``inlet`` of the object ``instance``
        Arguments, ///< the arguments of the object ``instance``, in ``text``
        PatcherName ///< the name of the patcher, in ``text``
      };
      enum class Value : std::uint8_t { Bang, Int, Float, List };

      Target target = Target::Receiver;
      Value value = Value::Bang;
      std::string name;
      std::uint64_t instance = 0;
      int inlet = 0;
      int number = 0;
      float real = 0.f;
      std::string text;
      /** @brief 0 from the host or a note; one more for what the source or a copy
       *         sent because of one of these. */
      int depth = 0;
      /** @brief ``messageCause::message`` of what it causes. Send() gives it. */
      std::uint64_t id = 0;

      static voiceMessage To(Target target, const std::string& name);
      static voiceMessage To(std::uint64_t instance, int inlet);
      static voiceMessage Arguments(std::uint64_t instance, const std::string& args);
      static voiceMessage Rename(const std::string& name);

      voiceMessage With() const {
        return *this;
      }
      voiceMessage With(int v) const;
      voiceMessage With(float v) const;
      voiceMessage With(const std::string& v) const;
      /** @brief Take the value of @p v. False for one that a patch has no use
       *         for. */
      bool Take(const INTERNAL::BusValue& v);

      bool SameTarget(const voiceMessage& other) const;
      bool SameValue(const voiceMessage& other) const;
    };

    /** @brief How a voice gets its next copy, and gives the old one back. The two
     *         pointers are the only thing a voice and the background pool share. */
    struct voiceSlot {
      /** @brief The newest copy, until the voice takes it at the start of a note. */
      std::atomic<patcherImplementation*> pending{nullptr};
      /** @brief The one it played before, until the pool frees it. */
      std::atomic<patcherImplementation*> retired{nullptr};

    private:
      friend class voiceSource;
      // All under copiesMutex_.
      std::uint64_t built = 0; // the edits its newest copy has
      int number = 1;
      int voices = 1;
      bool gone = false;
    };

    class voiceSource {
    public:
      using clock = std::chrono::steady_clock;
      /** @brief New copies are made this long after the last edit... */
      static constexpr std::chrono::milliseconds EDIT_PAUSE{30};
      /** @brief ...or after the first, when the edits do not pause. */
      static constexpr std::chrono::milliseconds EDIT_LIMIT{250};
      /** @brief Messages kept for a copy that cannot take them now. Past this
       *         the last one for each target stays. */
      static constexpr std::size_t WAITING_MAX = 256;
      /** @brief How often a message goes round through a ``.s <name> 1`` that it
       *         reaches in a copy or in the source. */
      static constexpr int DEPTH_MAX = 8;
      /** @brief How often one thread looks for more to deliver. All that its own
       *         messages cause fits in it. Without a limit, another thread that
       *         sends all the time would keep it here. */
      static constexpr int ROUNDS_MAX = 2 * DEPTH_MAX;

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
       *  @brief The source is about to go. When voices still need it, the last
       *         definition is taken, and what the source shares by name stays
       *         alive for copies that are still to be made. No message reaches the
       *         copies after this. True when there are voices. Again: nothing.
       */
      bool Detach();

      /** @brief Pass the host's path resolver on to every copy. Returns once no
       *         thread is inside the one it replaced on a copy's behalf. */
      void SetPathResolver(pathResolver* resolver, unsigned int timeoutMs);

      /** @brief Name the objects of a copy that do nothing there, once per list
       *         of them however many voices there are. */
      void ReportIdle(const std::string& objects);

      /** @brief A copy refused to write a file. Logs the first time after each
       *         new definition. Any thread, the audio callback included. */
      void ReportRefusedWrite();

      // ---- The voices ----

      /** @brief The source gets its first voice: from here on its edits and
       *         messages count. Under its mtx. */
      static void Activate(const std::shared_ptr<voiceSource>& source);
      /** @brief Have UpdateAll() look at this patch from here on, with or without
       *         voices. Again: nothing. Any thread that may block. */
      static void List(const std::shared_ptr<voiceSource>& source);
      bool Active() const {
        return active_.load(std::memory_order_acquire);
      }

      /** @brief A ``patcherVoice`` exists, the prototype included; or no longer. */
      void AddVoice() {
        voices_.fetch_add(1, std::memory_order_relaxed);
      }
      void RemoveVoice() {
        voices_.fetch_sub(1, std::memory_order_relaxed);
      }
      /** @brief There are voices that still follow the source. */
      bool HasFollowers();
      /** @brief The source and its copies as the user of a store with a name (issue
       *         #1689). They are one: a synth renders its voices one after the
       *         other, and mostly nothing renders the source. */
      storeUser& StoreUser() {
        return storeUser_;
      }

      /** @brief A voice that plays, with its first copy in @p first: null when
       *         there is no patch. Throws what building one throws; there is no
       *         slot then. Any thread that may block. */
      static std::shared_ptr<voiceSlot> Join(const std::shared_ptr<voiceSource>& source,
                                             patcherImplementation*& first);
      /** @brief The voice goes, and so does what waits in its slot. */
      void Leave(voiceSlot& slot);
      /** @brief For the ``~thispoly`` of the copies still to come. */
      void Place(voiceSlot& slot, int number, int voices);
      /** @brief A copy is about to go: nothing more is sent to it. */
      void Forget(const patcherImplementation& copy);

      // ---- The start values of the controllers ----

      /** @brief Take the start values of the ``.voicectl`` objects in the source.
       *         Never those of a copy, which may not have the last ones yet. */
      void UpdateStartControllers();
      /** @brief Write them into 128 @p values; no value leaves its place as it
       *         is. Audio thread too. */
      void StartControllers(Flt* values) const;
      /** @brief Goes up when they change. */
      std::uint64_t StartRevision() const {
        return startRevision_.load(std::memory_order_acquire);
      }

      // ---- Messages ----

      /** @brief Put @p message in line for every copy. Also under the source's
       *         mtx. Flush() sends it. */
      void Post(voiceMessage message);
      /** @brief Send every copy what is in line for it. Never under a lock. Does
       *         nothing when this thread is already inside a Send() or Flush() of
       *         this source, which then does it. */
      void Flush();

      /** @brief Have the source take a message by calling @p take, and then the
       *         copies, by posting what @p make returns. @p source is null for a
       *         patcher that passes nothing on. */
      template <typename Make, typename Take>
      static void Send(const std::shared_ptr<voiceSource>& source, Make&& make, Take&& take) {
        if (source == nullptr) {
          std::forward<Take>(take)();
          return;
        }
        // Posted first, so what the source sends on because of it comes after.
        voiceMessage message = make();
        const numbered from = source->Number(message);
        source->Post(std::move(message));
        source->Apply(from, std::forward<Take>(take));
      }

      /** @brief The two halves of Send(), for a message that has to be posted under
       *         the lock of the source. Number() gives it its id, and is called
       *         before Post(). What it returns is for Apply(), which has the source
       *         take the message and then the copies. Apply() never under a lock. */
      struct numbered {
        int depth;
        messageCause cause;
      };
      numbered Number(voiceMessage& message) const {
        message.id = NextMessage();
        return {Depth(), {Causing(), message.id}};
      }
      template <typename Take> void Apply(const numbered& from, Take&& take) {
        {
          const sending frame(*this, from.depth);
          const causing by(from.cause);
          std::forward<Take>(take)();
        }
        Flush();
      }

      /** @brief While this lives, what this thread posts for any source waits for
       *         the next Update(). Around the delivery of what the audio threads
       *         sent: every voice sends back the same. */
      class gathering {
      public:
        gathering() : outer_(Gathering()) {
          Gathering() = true;
        }
        ~gathering() {
          Gathering() = outer_;
        }
        gathering(const gathering&) = delete;
        gathering& operator=(const gathering&) = delete;
        gathering(gathering&&) = delete;
        gathering& operator=(gathering&&) = delete;

      private:
        const bool outer_;
      };

      /** @brief While this lives, what this thread sends is because of @p cause.
       *         Its depth is one more than that of the message. Audio thread too. */
      class causing {
      public:
        explicit causing(const messageCause& cause) : outer_(Cause()) {
          Cause() = cause;
        }
        ~causing() {
          Cause() = outer_;
        }
        causing(const causing&) = delete;
        causing& operator=(const causing&) = delete;
        causing(causing&&) = delete;
        causing& operator=(causing&&) = delete;

      private:
        const messageCause outer_;
      };
      /** @brief What the innermost ``causing`` on this thread says, or none. */
      static messageCause& Cause();
      /** @brief Its depth. */
      static int Causing() {
        return Cause().depth;
      }
      /** @brief The bus origin for a value that every ``.r`` hears: 0, or in what a
       *         message to the voices causes, one that tells its depth. So a patch
       *         that sends to itself ends, also by way of the audio thread. */
      static std::uint64_t EchoOrigin() {
        const int depth = Causing();
        return depth == 0 ? 0 : ECHO | static_cast<std::uint64_t>(depth);
      }
      /** @brief The same for what a load sends (issue #1581): one that also tells
       *         of which patch it is. */
      std::uint64_t LoadOrigin() const {
        return ECHO | (busOrigin_ << DEPTH_BITS) | static_cast<std::uint64_t>(Causing());
      }
      /** @brief What the bus is delivering has LoadOrigin(). Every copy has it from
       *         its own load, so it is not passed on to them. */
      bool DeliversLoad() const {
        return INTERNAL::NamedBus::delivering() >> DEPTH_BITS == (ECHO >> DEPTH_BITS | busOrigin_);
      }

      // ---- Structure ----

      /** @brief The structure of the source changed. Under its mtx. */
      void Edited();
      std::uint64_t Edits() const {
        return edits_.load(std::memory_order_acquire);
      }

      /** @brief ``System::update()``: whatever is due for every patch that has
       *         voices, or objects with a ``pObject::WantsIdlePoll()``. @p now
       *         only differs in a test. */
      static void UpdateAll(clock::time_point now = clock::now());
      /** @brief The same for this one, at @p now. */
      void Update(clock::time_point now);
      /** @brief The same in an offline render, before a block: whatever the pool
       *         finished for a patch that nothing renders is delivered, what that
       *         asks for in turn too, and every edit has its new copies, without a
       *         pause (issue #1684). Waits for the pool. */
      static void UpdateOffline();
      /** @brief Wait for the job that Update() asked of the background pool, or
       *         do it here when there is no pool. For a test. */
      static void FinishJob();

    private:
      // One copy and what still has to be sent to it.
      struct follower {
        patcherImplementation* copy = nullptr; // null until there is one
        bool ready = false; // built, and has everything up to then
        bool busy = false; // a thread is sending to it
        bool full = false; // had no room; tried again at the next chance
        std::deque<std::shared_ptr<const voiceMessage>> waiting;
      };
      using followerRef = std::shared_ptr<follower>;

      // This thread is sending a message with this depth for `source`: one posted
      // from here is one deeper, and is sent by whoever is outside.
      class sending {
      public:
        sending(const voiceSource& source, int depth, bool toCopy = false);
        ~sending();
        sending(const sending&) = delete;
        sending& operator=(const sending&) = delete;
        sending(sending&&) = delete;
        sending& operator=(sending&&) = delete;

        const voiceSource& source;
        const sending* const outer;
        const int depth;
        // A copy is taking it, or it follows from what one sent.
        const bool ofCopy;
      };
      static const sending*& Innermost();
      static bool& Gathering();
      static std::uint64_t NextMessage();
      // An origin that is not of a patcher: none counts that far. The depth is in
      // the lowest bits.
      static constexpr std::uint64_t ECHO = std::uint64_t{1} << 63;
      static constexpr unsigned int DEPTH_BITS = 8;
      // The depth of a message that is posted here and now.
      int Depth() const;
      // The one of this source on this thread, or null.
      const sending* Sending() const;

      // Send as many of `messages` as there is room for, and take those out.
      void Deliver(patcherImplementation& copy,
                   std::deque<std::shared_ptr<const voiceMessage>>& messages);
      static void Keep(std::deque<std::shared_ptr<const voiceMessage>>& waiting,
                       std::shared_ptr<const voiceMessage> message);

      // Before its definition is taken: messages from then on wait for the copy.
      followerRef Enroll();
      void Withdraw(const followerRef& enrolled);
      // Another thread may be sending to a copy that nobody wants after all.
      struct discard {
        void operator()(patcherImplementation* copy) const;
      };
      using copyOwner = std::unique_ptr<patcherImplementation, discard>;
      static copyOwner Build(const std::shared_ptr<voiceSource>& self, const followerRef& enrolled,
                             const voiceDefinition& definition);
      // On the background pool, one at a time: free the copies the voices gave
      // back, and build new ones.
      class poolJob;
      static void WorkAll();
      static void Work(const std::shared_ptr<voiceSource>& self);
      // Under copiesMutex_: a voice has an older structure than the source, and it
      // is time to do something about it.
      bool Due(clock::time_point now) const;
      // Under definitionMutex_, with a source.
      void TakeUnlocked();
      void TakeStartControllersUnlocked();

      std::mutex definitionMutex_;
      patcherImplementation* live_;
      std::shared_ptr<const voiceDefinition> last_;
      // Sample buffers, buffer sets and cue lists of a source that is gone.
      std::vector<std::shared_ptr<const void>> kept_;
      std::string reportedIdle_;

      std::mutex copiesMutex_;
      std::vector<followerRef> followers_;
      std::vector<std::shared_ptr<voiceSlot>> slots_;
      pathResolver* resolver_ = nullptr;
      unsigned int resolveTimeoutMs_ = 0;
      bool detached_ = false;
      // The first edit no job has seen, and the last.
      std::optional<clock::time_point> firstEdit_;
      clock::time_point lastEdit_;
      bool buildAsked_ = false;

      // Written under the source's mtx.
      std::atomic<std::uint64_t> edits_{0};
      std::atomic<bool> active_{false};
      std::atomic<bool> listed_{false};
      std::atomic<int> voices_{0};
      std::atomic<bool> refusedWrite_{false};

      // Below 0: none. Written under definitionMutex_.
      std::array<std::atomic<Flt>, 128> startControllers_;
      std::atomic<std::uint64_t> startRevision_{0};

      const std::uint64_t busOrigin_;
      storeUser storeUser_;
      DSP::nameHolder names_;
    };

  } // namespace PATCHER
} // namespace YSE
