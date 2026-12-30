#pragma once
#include "../pObject.h"
#include "../../internal/namedBus.h"

#include <atomic>

/*
  Named-receive endpoint inside a patcher.

  Forwards values that arrive through the in-patcher `PassData` path *and*
  through the global named bus (issue #122). The bus subscription is keyed
  on "patcher.<patcherName>.<dataName>"; matching producers in *any* patcher with
  the same name reach this receiver. The subscription starts once the patcher
  has published the snapshot that holds the object (`Join`, issue #1512): a
  delivery runs on the update thread, which must not meet an object another
  thread is still wiring. It ends as the patcher removes the object (`Leave`,
  issue #1491), on the thread that removes it and before the reclaimer gets it.
  A bus delivery holds the patcher's pin, so one that is running then finishes
  before the object is freed. The subscription ignores publishes tagged with
  its own patcher's bus origin (issue #943): those already arrived through
  PassData, so each value reaches this object once.
*/

namespace YSE {
  namespace PATCHER {

    PATCHER_CLASS(gReceive, YSE::OBJ::G_RECEIVE)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntValue)
    _FLOAT_IN(SetFloatValue)
    _BANG_IN(SetBangValue)
    _LIST_IN(SetListValue)

    // Refuses — logs and clears — a dataName longer than
    // patcherImplementation::MAX_SLOT_NAME_LENGTH, gSend's rule, so a .r keeps
    // subscribing to the address its .s publishes whole (issue #922).
    _PARM_PARSE

  public:
    ~gReceive() override;

    // Leaves the old parent's bus address. The new one's is taken by Join().
    void SetParent(pObject* parent) override;

    // Take the place on the bus that SetParent asked for, once per SetParent.
    // RebuildAndPublish calls this after the swap, under the patcher's mtx, so
    // every delivery finds this object in the published snapshot and reads its
    // cords there, not from the live wiring.
    void Join() {
      if (!joining) return;
      joining = false;
      subscribeFromParent();
    }

    // Leave the bus for good: the patcher is about to retire this object.
    // Control thread or background pool, under the patcher's mtx. Never waits
    // for a delivery in progress, which may itself want mtx.
    void Leave() {
      joining = false;
      unsubscribeIfNeeded();
    }

    // Re-subscribe under the current parent patcher's name. Called by
    // `patcherImplementation::SetName` when the patcher is renamed so
    // existing receivers keep working under the new bus prefix, and by
    // `patcherImplementation::JoinSession` when a new session has a new bus
    // (issue #1645).
    void Resubscribe();
    // The rename hook (issue #893): a patcher rename re-anchors this object.
    void OnPatcherRenamed() override {
      Resubscribe();
    }

    // Whether this object hands what the bus brings to the synth voices made from
    // its patcher (issue #1480). They take it by name, so one of the .r objects
    // with that name does. Control thread, under the patcher's mtx.
    void PassOn(bool on) {
      passesOn.store(on, std::memory_order_relaxed);
    }

  private:
    void unsubscribeIfNeeded();
    void subscribeFromParent();
    void SendFromBus(const YSE::INTERNAL::BusValue& v);

    YSE::INTERNAL::SubHandle busHandle = 0; // 0 == not subscribed
    std::atomic<bool> passesOn{false};
    // Has a parent, but no published snapshot holds it yet. Under the
    // patcher's mtx, like busHandle.
    bool joining = false;
    // `globalOnly` mirrors the gSend flag but on the receive side it has
    // no behavioural effect today — the bus subscription is unconditional.
    // The parameter slot is reserved so the symmetric DSL surface stays
    // stable when later iterations of issue #119 add receive-side filters.
    int globalOnly = 0;
  };
}
}
