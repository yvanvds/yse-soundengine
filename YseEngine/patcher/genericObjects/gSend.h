#pragma once
#include "../../internal/namedBus.h"
#include "../namedStore.h"
#include "../pObject.h"
#include "../startWrites.h"
#include <memory>

namespace YSE {
  namespace PATCHER {

    PATCHER_CLASS(gSend, YSE::OBJ::G_SEND)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntValue)
    _FLOAT_IN(SetFloatValue)
    _BANG_IN(SetBangValue)
    _LIST_IN(SetListValue)

    // Refuses — logs and clears — a dataName longer than
    // patcherImplementation::MAX_SLOT_NAME_LENGTH, so the bus address fits
    // NamedBus::kNameCapacity whole (issue #922). Control thread only.
    _PARM_PARSE

    // Cache the bus address ("patcher.<patcherName>.<dataName>") the moment the
    // parent is known, so the audio-path publishes never concatenate a
    // std::string on the callback thread (issue #187).
    void SetParent(pObject* parent) override;

    // Recompute the cached address after a patcher rename. Mirrors
    // gReceive::Resubscribe(); called from patcherImplementation::SetName so
    // sends keep matching the re-anchored receivers.
    void RefreshBusAddress();
    // The rename hook (issue #893): a patcher rename re-anchors this object.
    void OnPatcherRenamed() override {
      RefreshBusAddress();
    }

    // What a load sends on the bus goes out once for the patch and its synth voices
    // (issues #1581, #1584).
    std::shared_ptr<startWrites> LoadSends() const override {
      return loadSends;
    }
    void ShareLoadSends(const std::shared_ptr<startWrites>& sends) override {
      if (sends != nullptr) loadSends = sends;
    }

  private:
    // `physical` is CallingThread's answer; on T_DSP nothing is allocated.
    void Publish(const INTERNAL::BusValue& value, YSE::THREAD physical);

    // 0 = also fire the in-patcher PassData/PassBang path (default),
    // 1 = publish only to the global bus. Parsed from the second
    // constructor argument (issue #122).
    int globalOnly = 0;
    // See LoadSends(). Never null.
    std::shared_ptr<startWrites> loadSends = std::make_shared<startWrites>();

    // Precomputed "patcher.<patcherName>.<dataName>" bus address. Replaced on the
    // control thread (SetParent / RefreshBusAddress) while a message may be
    // reading it (issue #1435); empty until a parent is assigned.
    addressBinding busAddress_;
  };
}
}