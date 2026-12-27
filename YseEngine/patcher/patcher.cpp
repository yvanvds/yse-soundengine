
#include "patcher.hpp"
#include "patcherImplementation.h"
#include "pRegistry.h"
#include "../implementations/logImplementation.h"

using namespace YSE;

namespace {
  // What the host sends to a name, for the patcher and for the synth voices made
  // from it (issue #1480).
  template <typename... Value>
  bool Pass(PATCHER::patcherImplementation& to, const std::string& name, const Value&... value) {
    using PATCHER::voiceMessage;
    bool found = false;
    PATCHER::voiceSource::Send(
        to.Forward(),
        [&] { return voiceMessage::To(voiceMessage::Target::Receiver, name).With(value...); },
        [&] {
          if constexpr (sizeof...(Value) == 0) {
            found = to.PassBang(name, T_GUI);
          } else {
            found = to.PassData(value..., name, T_GUI);
          }
        });
    return found;
  }
} // namespace

patcher::patcher() : pimpl(nullptr) {}

patcher::~patcher() {
  if (pimpl != nullptr) {
    INTERNAL::LogImpl().emit(E_DEBUG, "Deleting Patcher.");
    // Before the release: once a mounted graph is handed over, the sound side
    // may delete it at any moment.
    pimpl->head.store(nullptr);
    // A mounted graph lives on until the audio thread lets go of it, which
    // without a device is never, and the voices made from it until their synth
    // does. Their names must not (issue #1459).
    try {
      if (pimpl->DetachVoices() || pimpl->IsMounted()) pimpl->ReleaseSharedNames();
    } catch (...) {
      INTERNAL::EmitNoThrow(E_ERROR, "patcher: could not release the shared names");
    }
    // One exchange decides who deletes the graph (issue #1359): here when no
    // sound holds it, else the sound manager when it releases the sound.
    if (pimpl->ReleaseFromHost()) delete pimpl;
  }
}

void patcher::create(int mainOutputs) {
  if (pimpl != nullptr) return;
  pimpl = new PATCHER::patcherImplementation(mainOutputs, this);
  if (pimpl != nullptr) {
    INTERNAL::LogImpl().emit(E_DEBUG, "Patcher Created.");
    if (!pendingName.empty()) {
      pimpl->SetName(pendingName);
      pendingName.clear();
    }
    if (pendingHandler != nullptr) {
      pimpl->SetHandler(pendingHandler);
      pendingHandler = nullptr;
    }
    if (pendingResolver != nullptr) {
      pimpl->SetPathResolver(pendingResolver, pendingResolveTimeoutMs);
      pendingResolver = nullptr;
    }
    // Inserts built before the graph existed render it once it does (issue
    // #1409).
    if (pendingInserts != 0) {
      pimpl->AttachInserts(pendingInserts);
      pendingInserts = 0;
    }
  } else {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher could not be Created.");
  }
}

bool patcher::IsMounted() const {
  // ~implementationObject's ReleaseFromSound() is its last touch of the
  // patcher (soundImplementation.cpp), so an acquire load that reads false
  // also sees everything the sound side did with the graph before it let go.
  return pimpl != nullptr && pimpl->IsMounted();
}

patcher& patcher::name(const std::string& n) {
  if (pimpl != nullptr) {
    pimpl->SetName(n);
  } else if (n.size() > PATCHER::patcherImplementation::MAX_PATCHER_NAME_LENGTH) {
    // The same refusal SetName() applies (issue #921), made here so name()
    // never reports a name create() is then going to drop.
    INTERNAL::LogImpl().emit(
        E_ERROR, "patcher: name \"" + n + "\" is longer than " +
                     std::to_string(PATCHER::patcherImplementation::MAX_PATCHER_NAME_LENGTH) +
                     " characters; ignored");
  } else {
    // Stash until create() runs. The impl is what owns the canonical name.
    pendingName = n;
  }
  return *this;
}

const std::string& patcher::name() const {
  if (pimpl != nullptr) return pimpl->Name();
  return pendingName;
}

void patcher::ReleaseSharedNames() {
  if (pimpl != nullptr) pimpl->ReleaseSharedNames();
}

pHandle* patcher::CreateObject(const std::string& type, const std::string& args) {
  if (pimpl == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "Unable to create object: " + type);
    return nullptr;
  }
  return pimpl->CreateObject(type, args);
}

void patcher::DeleteObject(pHandle* obj) {
  if (pimpl == nullptr) return;
  pimpl->DeleteObject(obj);
}

void patcher::Clear() {
  if (pimpl == nullptr) return;
  pimpl->Clear();
}

YSE::CONNECT_RESULT patcher::Connect(pHandle* from, int outlet, pHandle* to, int inlet) {
  if (pimpl == nullptr) return CR_NOT_INITIALIZED;
  return pimpl->Connect(from, outlet, to, inlet);
}

void patcher::Disconnect(pHandle* from, int outlet, pHandle* to, int inlet) {
  if (pimpl == nullptr) return;
  pimpl->Disconnect(from, outlet, to, inlet);
}

void patcher::SetContainer(pHandle* obj, pHandle* container) {
  if (pimpl == nullptr) return;
  pimpl->SetObjectContainer(obj, container);
}

YSE::pHandle* patcher::GetContainer(pHandle* obj) {
  if (pimpl == nullptr) return nullptr;
  return pimpl->GetObjectContainer(obj);
}

int patcher::SubpatcherInlets(pHandle* container) {
  if (pimpl == nullptr) return 0;
  return pimpl->SubpatcherInlets(container);
}

int patcher::SubpatcherOutlets(pHandle* container) {
  if (pimpl == nullptr) return 0;
  return pimpl->SubpatcherOutlets(container);
}

bool patcher::IsValidObject(const char* type) {
  return YSE::PATCHER::Register().IsValidObject(type);
}

std::string patcher::DumpJSON() {
  if (pimpl == nullptr) return "";
  std::string result = pimpl->DumpJSON();
  return result;
}

unsigned int patcher::ParseJSON(const std::string& content) {
  if (pimpl == nullptr) return 0;
  return pimpl->ParseJSON(content);
}

unsigned int patcher::Objects() {
  if (pimpl == nullptr) return 0;
  return pimpl->Objects();
}

YSE::pHandle* patcher::GetHandleFromList(unsigned int obj) {
  if (pimpl == nullptr) return nullptr;
  return pimpl->GetHandleFromList(obj);
}

YSE::pHandle* patcher::GetHandleFromID(unsigned int objID) {
  if (pimpl == nullptr) return nullptr;
  return pimpl->GetHandleFromID(objID);
}

bool patcher::PassBang(const std::string& to) {
  if (pimpl == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "PassBang called on nullptr to " + to);
    return false;
  }
  return Pass(*pimpl, to);
}

bool patcher::PassData(int value, const std::string& to) {
  if (pimpl == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "PassData (int) called on nullptr to " + to);
    return false;
  }
  return Pass(*pimpl, to, value);
}

bool patcher::PassData(float value, const std::string& to) {
  if (pimpl == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "PassData (float) called on nullptr to " + to);
    return false;
  }
  return Pass(*pimpl, to, value);
}

bool patcher::PassData(const std::string& value, const std::string& to) {
  if (pimpl == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "PassData (string) called on nullptr to " + to);
    return false;
  }
  return Pass(*pimpl, to, value);
}

unsigned int patcher::Parameters() {
  if (pimpl == nullptr) return 0;
  return pimpl->Parameters();
}

bool patcher::GetParameterInfo(unsigned int index, patcherParameter& info) {
  return pimpl != nullptr && pimpl->GetParameterInfo(index, info);
}

bool patcher::SetParameter(const std::string& name, float value) {
  return pimpl != nullptr && pimpl->SetParameter(name, value);
}

bool patcher::GetParameter(const std::string& name, float& value) {
  return pimpl != nullptr && pimpl->GetParameter(name, value);
}

void patcher::SetOscHandler(oscHandler* handler) {
  if (pimpl == nullptr) {
    // Before create(): nothing can dispatch yet, so keeping it is enough.
    pendingHandler = handler;
    return;
  }
  pimpl->SetHandler(handler);
}

void patcher::SetPathResolver(pathResolver* resolver, unsigned int timeoutMs) {
  if (pimpl == nullptr) {
    // Before create(): no file job can ask yet, so keeping it is enough.
    pendingResolver = resolver;
    pendingResolveTimeoutMs = timeoutMs;
    return;
  }
  pimpl->SetPathResolver(resolver, timeoutMs);
}

unsigned int patcher::FileRequestsInFlight() const {
  if (pimpl == nullptr) return 0;
  // The table is built once and lives as long as the patcher (EnsureFileIO).
  const PATCHER::fileScheduler* io = pimpl->FileIO();
  return io != nullptr ? static_cast<unsigned int>(io->InFlightCount()) : 0;
}

unsigned long long patcher::FileRequestsDropped() const {
  if (pimpl == nullptr) return 0;
  const PATCHER::fileScheduler* io = pimpl->FileIO();
  return io != nullptr ? static_cast<unsigned long long>(io->Dropped()) : 0;
}

bool patcher::ResolveReply(unsigned int requestId, const char* path) {
  return PATCHER::fileScheduler::Reply(requestId, path);
}
