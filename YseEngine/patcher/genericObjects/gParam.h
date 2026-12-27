#pragma once
#include "../messageCause.h"
#include "../pObject.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

/*
  The public parameters of a patch (issue #1495, docs/design/patcher_voice.md,
  "Parameters"): `.param` sends one as a number, `~param` (dParam.h) as a
  signal.

  The value of a parameter is not in the object but in a `parameterCell`, one
  per name, which the patcher owns and every `.param` and `~param` of that name
  holds. The host, a `.s` and the named bus write the cell; nothing is queued,
  so a knob turned while nothing renders cannot fill anything up. Each `.param`
  remembers which write it sent last. The patcher asks all of them at the top of
  every block, and whoever is behind sends the value then. `~param` reads the
  cell as it renders.

  The cell takes the place on the bus, not the object. It joins after the
  publish that first holds one of its objects and leaves with the last of them
  (patcherImplementation::SyncParameterBus), as a `.r` does (issues #1491,
  #1512). A delivery from the bus only writes the cell, and the subscription
  owns a share of it, so one that is running needs neither the patcher nor an
  object of it.
*/

namespace YSE {
  namespace PATCHER {

    /** @brief What the arguments of a `.param` or `~param` declare. */
    struct parameterDeclaration {
      /** False for an object with only a name, which follows the declared one. */
      bool valid = false;
      float defaultValue = 0.f;
      float minimum = 0.f;
      float maximum = 1.f;
      float rampMs = 0.f;
      std::string unit;
    };

    /**
     *  @brief The current value of one parameter, shared by every object with
     *         its name.
     *
     *  Every function but Declare and Undeclare may be called on any thread, the
     *  audio thread included: they are lock-free and allocate nothing.
     */
    class parameterCell {
    public:
      struct state {
        float value;
        /** Goes up with every write, one of the same value included. */
        std::uint32_t count;
        /** What the last write came from (issue #1577). */
        messageCause cause;
      };

      /** @brief The ramp of a `~param` whose declaration names none, in ms. */
      static constexpr float DEFAULT_RAMP_MS = 20.f;

      state Load() const;
      /** @brief Whether an object in the patch declares this parameter. Until
       *         one does it takes no values. */
      bool Declared() const {
        return declared_.load(std::memory_order_acquire);
      }
      float RampMs() const {
        return ramp_.load(std::memory_order_relaxed);
      }

      /** @brief Write @p value, clamped to the range, and what this thread's
       *         ``voiceSource::Cause()`` is. False, and nothing written, while
       *         undeclared or for a value that is not finite. */
      bool Set(float value);
      /** @brief Have every `.param` send the value again. */
      void Touch();

      /**
       *  @brief Take the range, the default and the ramp of @p from.
       *
       *  The first declaration sets the value to the default. A later one
       *  leaves the value alone, clamped to the new range, unless it still is
       *  the old default: then it becomes the new one. Control thread, under
       *  the patcher's mtx.
       */
      void Declare(const parameterDeclaration& from);
      /** @brief No object declares it any more. Same threads as Declare. */
      void Undeclare() {
        declared_.store(false, std::memory_order_release);
      }

    private:
      // The value and the count in one word, so a reader never pairs one with
      // the other's successor; the two ends of the range likewise. The depth of the
      // cause is in there too: a voice may be writing its own value while it gets
      // one of the patch, and only for its own may it change a store with a name.
      // The rest of the cause only has to be that of this write or a later one.
      std::atomic<std::uint64_t> state_{0};
      std::atomic<std::uint64_t> message_{0};
      std::atomic<std::uint64_t> start_{0};
      std::atomic<std::uint64_t> range_{0};
      std::atomic<float> ramp_{DEFAULT_RAMP_MS};
      std::atomic<bool> declared_{false};
      // Declare's own.
      bool everDeclared_ = false;
      float default_ = 0.f;
    };

    /** @brief What `.param` and `~param` share: the arguments, the cell and
     *         the inlet. */
    class parameterObject : public pObject {
    public:
      _NO_MESSAGES

      /** @brief The cell of this object's name. Never null: an object without
       *         a patcher or a name has one of its own. Fixed once the object
       *         is published. */
      parameterCell& Cell() const {
        return *cell_;
      }
      const parameterDeclaration& Declaration() const {
        return declaration_;
      }

      /** @brief Another object already declares this name. Logged, once, when
       *         that says something else. Control thread, under the patcher's
       *         mtx. */
      void DeclaredBy(const parameterDeclaration& other);

      /** @brief Takes the cell of its name from the new patcher. */
      void SetParent(pObject* parent) override;

      /** @brief Send the value if it was written since this object last sent
       *         it. Only the thread that renders the patcher. */
      virtual void SendIfNew(THREAD thread) {
        (void)thread;
      }
      /** @brief SendIfNew() has something to send. Any thread. */
      virtual bool HasNew() const {
        return false;
      }

      /** @brief The patch is a synth voice and a note starts in this block (issue
       *         #1480). The render thread. */
      virtual void NoteStarts() {}

    protected:
      explicit parameterObject(bool isDSPObject);

      // The inlet, its documentation and the arguments; `ramp` for a ~param.
      void Shape(bool ramp);

      /** @brief Send the value from here, whether or not it is new. Any
       *         thread. */
      virtual void SendNow(THREAD thread) {
        (void)thread;
      }

    private:
      void ClearParams();
      void ParseParams();
      _BANG_IN(SetBang)
      _INT_IN(SetInt)
      _FLOAT_IN(SetFloat)
      _LIST_IN(SetList)

      // After a write through the inlet: send at once from here, and while
      // rendering from every other object with the name too. The others follow
      // at the next block otherwise.
      void Written(THREAD thread);

      std::string defaultArg_;
      std::string minimumArg_;
      std::string maximumArg_;
      std::string unitArg_;
      std::string rampArg_;
      parameterDeclaration declaration_;
      bool reported_ = false;
      std::shared_ptr<parameterCell> cell_;
    };

    class gParam : public parameterObject {
    public:
      gParam();
      const char* Type() const override {
        return YSE::OBJ::G_PARAM;
      }
      CREATE(gParam)
      _NO_CALCULATE

      void SetParent(pObject* parent) override;

      /** @brief The patch has loaded: send the value, as `.loadbang` does. */
      void Loadbang(THREAD thread) override;

      /** @brief A voice of a `~poly` made while the patch plays gets no
       *         Loadbang, so it owes its cords the value. */
      void JoinVoice(polyVoice* voice) override;

      /** @brief Take over from the object a new set of arguments replaces, a
       *         value it had not sent yet included. Before the publish, under
       *         the patcher's mtx. */
      void Succeed(const gParam& old);

      void SendIfNew(THREAD thread) override;
      bool HasNew() const override;

    protected:
      void SendNow(THREAD thread) override;

    private:
      // No count is this large, so SendIfNew sends.
      static constexpr std::uint64_t OWED = ~std::uint64_t{0};
      // The count of the write this object sent last.
      std::atomic<std::uint64_t> sent_{0};
      bool inVoice_ = false;
      // Whether the cell had a declaration when this object joined it.
      bool joinedDeclared_ = false;
    };

  } // namespace PATCHER
} // namespace YSE
