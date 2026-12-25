/*
  ==============================================================================

    nameHolder.hpp
    Who holds the process-wide names of sample buffers, buffer sets and cue
    lists, and how a holder gives them up (issue #1459). Internal: not part of
    the public API.

  ==============================================================================
*/

#ifndef YSE_DSP_SAMPLING_NAMEHOLDER_HPP
#define YSE_DSP_SAMPLING_NAMEHOLDER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace YSE {
  namespace DSP {

    class sampleBuffer;
    class sampleBufferSet;
    class fileStreamCues;

    namespace detail {

      // A claim on a named object has gone. Called without a registry lock.
      // Only a set has something to do (nameHolder::setClaimGone).
      inline void ClaimGone(const std::shared_ptr<sampleBuffer>&) {}
      inline void ClaimGone(const std::shared_ptr<fileStreamCues>&) {}
      void ClaimGone(const std::shared_ptr<sampleBufferSet>& set);

      // One holder's claim on a named object. The holder's shares all point at
      // the claim (an aliasing shared_ptr), so the claim lives exactly as long
      // as any of them, and with it the object and the name.
      template <class T> struct nameClaim {
        explicit nameClaim(std::shared_ptr<T> o) : object(std::move(o)) {}
        ~nameClaim() {
          ClaimGone(object);
        }
        nameClaim(const nameClaim&) = delete;
        nameClaim& operator=(const nameClaim&) = delete;
        nameClaim(nameClaim&&) = delete;
        nameClaim& operator=(nameClaim&&) = delete;

        const std::shared_ptr<T> object;
      };

      /**
       *  @brief The names of one kind of object, and who claims each.
       *
       *  A name is taken while a claim on it lives. A share that is no claim
       *  (one looked up by id for a background task, one a holder that let go
       *  still has) keeps the object but not its name.
       *
       *  Not locked: the owning registry's lock guards every member. A claim
       *  or an object must not go under that lock, because their destructors
       *  take it, so nothing here drops a share that may be the last one:
       *  what may be is handed to the caller.
       */
      template <class T> class nameTable {
      public:
        using share = std::shared_ptr<T>;

        // What a holder that let go still sees: the names as they were then,
        // and the objects it has named since. Null before it let go. A set
        // that lost its name shares the view of the patcher that let it go.
        using view = std::shared_ptr<std::unordered_map<std::string, std::weak_ptr<T>>>;

        // The object called `name`, as a share that claims nothing; null when
        // the name is free.
        share find(const std::string& name) const {
          auto it = names.find(name);
          return it != names.end() && Taken(it->second) ? it->second.object.lock() : nullptr;
        }

        // The same as `holder`'s claim.
        share claim(std::uint64_t holder, const std::string& name) {
          auto it = names.find(name);
          if (it == names.end() || !Taken(it->second)) return nullptr;
          share object = it->second.object.lock();
          return object != nullptr ? Claim(it->second, holder, std::move(object)) : nullptr;
        }

        // `object` as `holder`'s claim while it has its name, else as it is.
        share claimIfNamed(std::uint64_t holder, const std::string& name, const share& object) {
          auto it = names.find(name);
          if (it == names.end() || !Same(it->second.object, object) || !Taken(it->second))
            return object;
          return Claim(it->second, holder, object);
        }

        // Give the free name `name` to `object`, claimed by `holder`. An
        // object that still lives but lost the name to this one goes into
        // `lost`.
        share add(std::uint64_t holder, const std::string& name, const share& object, share& lost) {
          entry& e = names[name];
          lost = e.object.lock();
          e.object = object;
          e.slots.clear();
          return Claim(e, holder, object);
        }

        // The names as they are now.
        view look() const {
          auto v = std::make_shared<typename view::element_type>();
          for (const auto& n : names)
            if (Taken(n.second)) v->emplace(n.first, n.second.object);
          return v;
        }

        // The object `v` knows as `name`, or null.
        static share seen(const view& v, const std::string& name) {
          auto it = v->find(name);
          return it == v->end() ? nullptr : it->second.lock();
        }

        // Drop every claim of `holder`. The objects that lose their name by it
        // go into `lost`.
        void drop(std::uint64_t holder, std::vector<share>& lost) {
          for (auto it = names.begin(); it != names.end();) {
            std::vector<slot>& slots = it->second.slots;
            const auto kept = std::remove_if(slots.begin(), slots.end(),
                                             [&](const slot& s) { return s.holder == holder; });
            const bool dropped = kept != slots.end();
            slots.erase(kept, slots.end());
            if (!dropped || Taken(it->second)) {
              ++it;
              continue;
            }
            if (share object = it->second.object.lock()) lost.push_back(std::move(object));
            it = names.erase(it);
          }
        }

        // Free the name of `object` when its last claim has gone. False when
        // it is still taken, or was lost before.
        bool sweep(const std::string& name, const share& object) {
          auto it = names.find(name);
          if (it == names.end() || !Same(it->second.object, object) || Taken(it->second))
            return false;
          names.erase(it);
          return true;
        }

        // An object called `name` is being destroyed. Only an expired entry is
        // its own: the name may already belong to a new object.
        void forget(const std::string& name) {
          auto it = names.find(name);
          if (it != names.end() && it->second.object.expired()) names.erase(it);
        }

        bool taken(const std::string& name) const {
          auto it = names.find(name);
          return it != names.end() && Taken(it->second);
        }

        std::size_t count() const {
          return static_cast<std::size_t>(std::count_if(
              names.begin(), names.end(), [](const auto& n) { return Taken(n.second); }));
        }

      private:
        struct slot {
          std::uint64_t holder;
          std::weak_ptr<nameClaim<T>> claim;
        };
        struct entry {
          std::weak_ptr<T> object;
          std::vector<slot> slots; // one per holder; an expired one has let go
        };

        static bool Taken(const entry& e) {
          return std::any_of(e.slots.begin(), e.slots.end(),
                             [](const slot& s) { return !s.claim.expired(); });
        }

        static bool Same(const std::weak_ptr<T>& a, const share& b) {
          return !a.owner_before(b) && !b.owner_before(a);
        }

        static share Claim(entry& e, std::uint64_t holder, share object) {
          for (const slot& s : e.slots) {
            if (s.holder != holder) continue;
            if (std::shared_ptr<nameClaim<T>> held = s.claim.lock())
              return share(held, held->object.get());
          }
          e.slots.erase(std::remove_if(e.slots.begin(), e.slots.end(),
                                       [](const slot& s) { return s.claim.expired(); }),
                        e.slots.end());
          // Room first: a claim made here must not go again under the lock.
          e.slots.reserve(e.slots.size() + 1);
          auto made = std::make_shared<nameClaim<T>>(std::move(object));
          e.slots.push_back({holder, made});
          return share(made, made->object.get());
        }

        std::unordered_map<std::string, entry> names;
      };

    } // namespace detail

    /**
     *  @brief One holder of process-wide names: the host, a patcher, or a
     *         buffer set for the buffers it holds (issue #1459).
     *
     *  Sample buffers, buffer sets and cue lists are shared by name across
     *  the process, and a name stays taken while somebody holds the object.
     *  A patcher that is being closed can live on for a while, and its
     *  objects with it, so holding alone cannot say whether a name is still
     *  wanted. This says who holds: every object of a patcher names things
     *  through the patcher's holder, and ``letGo`` gives up all of them at
     *  once while the objects keep what they hold.
     *
     *  After ``letGo`` the holder lives in a namespace of its own: the names
     *  as they were at that moment, so its background tasks still find the
     *  old buffers by name, and new objects for names that were free. It
     *  never takes a process-wide name again.
     *
     *  Every member locks and may allocate: control and background threads
     *  only. The implementations sit beside the registries they lock:
     *  sampleBuffer.cpp, sampleBufferSet.cpp and fileStreamPlayer.cpp.
     */
    class nameHolder {
    public:
      nameHolder();
      ~nameHolder() = default;
      nameHolder(const nameHolder&) = delete;
      nameHolder& operator=(const nameHolder&) = delete;
      nameHolder(nameHolder&&) = delete;
      nameHolder& operator=(nameHolder&&) = delete;

      /** @brief The holder behind the public registries: the host program,
       *         and an object outside a patcher. It never lets go. */
      static nameHolder& host();

      /** @brief A number no other holder has. */
      std::uint64_t id() const {
        return holderId;
      }

      /** @brief The buffer called @p name, claimed, and made when the name is
       *         free. */
      std::shared_ptr<sampleBuffer> acquireBuffer(const std::string& name, bool* created = nullptr);
      /** @brief The buffer called @p name or null, without a claim: for a
       *         task, which must not keep a name taken while it runs. */
      std::shared_ptr<sampleBuffer> findBuffer(const std::string& name) const;
      /** @brief The buffer with this id or null, without a claim. */
      static std::shared_ptr<sampleBuffer> bufferById(std::uint64_t id);

      /** @brief ``sampleBufferSet::acquire`` for this holder. */
      std::shared_ptr<sampleBufferSet> acquireSet(const std::string& name, bool* created = nullptr);
      /** @brief The set with this id or null, without a claim. */
      static std::shared_ptr<sampleBufferSet> setById(std::uint64_t id);

      /** @brief ``fileStreamCues::acquire`` for this holder. */
      std::shared_ptr<fileStreamCues> acquireCues(const std::string& name);
      /** @brief The cue list called @p name or null, without a claim. */
      std::shared_ptr<fileStreamCues> findCues(const std::string& name) const;

      /**
       *  @brief Give up every name, for good. A name nobody else holds is
       *         free when this returns; one somebody else holds stays theirs.
       *         Again: nothing.
       */
      void letGo();

      /** @brief What the last claim on @p set does as it goes: when that
       *         frees the set's name, its buffers' names go too. */
      static void setClaimGone(const std::shared_ptr<sampleBufferSet>& set);

    private:
      // letGo's steps, each under its own registry's lock.
      void CloseBuffers();
      void LetGoSets();
      void LetGoCues();
      void DropBuffers();
      // letGo for a set's holder, which holds buffers only: from now on it
      // names them as `other`, which let go before, does.
      void Follow(const nameHolder& other);

      const std::uint64_t holderId;
      // Each guarded by the lock of the registry it is a view of, the map a
      // buffer view points at included. Null until letGo.
      detail::nameTable<sampleBuffer>::view bufferView;
      detail::nameTable<sampleBufferSet>::view setView;
      detail::nameTable<fileStreamCues>::view cueView;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_SAMPLING_NAMEHOLDER_HPP
