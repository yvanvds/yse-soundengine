
#include "outlet.h"
#include "inlet.h"
#include "pObject.h"
#include "graphState.h"
#include "genericObjects/gSubpatcher.h"
#include "../dsp/buffer.hpp"

using namespace YSE::PATCHER;

namespace {
  // Wait-free recursion guard for the synchronous message send path (issue
  // #236). A feedback cycle in the message graph — e.g. a gSend/gReceive pair
  // whose receive output is wired back into the send's inlet, or a purely
  // local cycle among generic objects — has no natural termination: a single
  // value entering the cycle recurses through outlet::Send* until the stack
  // overflows (STATUS_STACK_OVERFLOW). Every fan-out edge, whether it travels
  // the local wiring, the in-patcher PassData dispatch, or the global bus,
  // passes back through outlet::Send*, so a depth ceiling here breaks any
  // cycle regardless of the route taken.
  //
  // RT-safety: the counter is thread_local, so each thread (control/GUI and
  // each audio render thread) tracks its own send depth independently. Reading
  // and mutating it is a plain TLS load/store — no allocation, no lock, no
  // syscall — so this is safe on the audio-thread fan-out path where PassData
  // dispatches synchronously (T_DSP). When the ceiling is reached the fan-out
  // is dropped, terminating the cycle instead of crashing.
  //
  // The ceiling is chosen well above any realistic acyclic fan-out depth (a
  // message chain that deep is already pathological) yet low enough that the
  // bounded stack usage stays comfortably within the smallest render-thread
  // stack.
  constexpr unsigned int kMaxSendDepth = 64;
  thread_local unsigned int tSendDepth = 0;

  // The depth alone does not end a cycle that branches (issue #1573): two
  // patchers with one name, each with `.r a` into `.s a`, send every value on by
  // the patcher and by the bus, so 64 levels are 2^64 sends. So the sends of one
  // outermost send may meet the ceiling this often, and are all dropped after
  // that. Only a cycle meets it at all, and this is far more than one that does
  // not branch does.
  constexpr unsigned int kMaxCeilingHits = 1024;
  thread_local unsigned int tCeilingHits = 0;

  // RAII depth tracker. ``allowed`` is false when constructing this frame would
  // exceed the ceiling, in which case the caller must not fan out.
  struct SendDepthGuard {
    bool allowed;
    SendDepthGuard() : allowed(tSendDepth < kMaxSendDepth && tCeilingHits < kMaxCeilingHits) {
      if (tSendDepth >= kMaxSendDepth) ++tCeilingHits;
      ++tSendDepth;
    }
    ~SendDepthGuard() {
      if (--tSendDepth == 0) tCeilingHits = 0;
    }
  };
} // namespace

void YSE::PATCHER::CountUnsent() {
  // Outside a send there is no cycle, and nothing that sets the count back to 0.
  if (tSendDepth != 0) ++tCeilingHits;
}

outlet::outlet(pObject* owner, YSE::OUT_TYPE type) : type(type), owner(owner) {}

outlet::~outlet() {
  // Exactly UnwireFromPeers, and it has to be (issue #537).
  //
  // This used to walk `connections` in place, which is unsound for the same
  // reason UnwireFromPeers spells out below: `inlet::Disconnect` calls straight
  // back into this outlet's `Disconnect`, which erases the peer being processed
  // and shifts the rest of the vector down. The loop's `i++` then stepped over
  // whatever moved into the freed slot, so an outlet with N peers detached only
  // every second one and left the others holding a pointer to storage about to
  // be freed. The next of those inlets to be destroyed called `Disconnect` on
  // it — a heap-use-after-free that ASan caught the first time a standalone
  // test rig gave one outlet two peers.
  //
  // A real patcher never reached it: every deletion path in
  // patcherImplementation (DeleteObject, the #234 replacement, Clear) calls
  // pObject::UnwireFromPeers first, so by the time the destructor ran the
  // vectors were already empty. That is what kept it latent, and it is also why
  // the destructor must not be the one place with its own weaker version.
  UnwireFromPeers();
}

bool outlet::OwnedBy(const GraphState* graph) const {
  return graph != nullptr && graphId >= 0 &&
         static_cast<size_t>(graphId) < graph->outletTargets.size() &&
         graph->outletOwner[graphId] == this;
}

// Resolve this outlet's fan-out through the caller's graphReadScope: the
// block's pinned GraphState on the thread rendering it, the pinned published
// one on any other thread (issues #226, #962, #963). Either way an immutable
// snapshot, never the live ``connections`` vector that a structural edit on
// another control thread rewrites under mtx. See graphReadScope for the two
// fallbacks an outlet the snapshot does not own takes; the live wiring is only
// read where nothing else writes it — a standalone object, a rig never added
// to its patcher, or an object deleted (and unwired) since. That holds only as
// long as nothing outside the edit can reach an object before its publish,
// which is why a .r joins the named bus after it (issue #1512).
const std::vector<YSE::PATCHER::inlet*>& outlet::resolveTargets(const graphReadScope& scope) const {
  const GraphState* graph = scope.Graph();
  if (OwnedBy(graph)) return graph->outletTargets[graphId];
  if (graph != nullptr && graphId >= 0) {
    const GraphState* latest = scope.Latest();
    if (latest != graph && OwnedBy(latest)) return latest->outletTargets[graphId];
  }
  return connections;
}

// Every send of a message is a dispatch frame, like an inlet's: when nothing is being
// dispatched, all the cords of the outlet get one event and not one each (issue #1705).

void outlet::SendBang(YSE::THREAD thread) {
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const messageEventScope event;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetBang(thread);
  }
}

void outlet::SendFloat(float value, YSE::THREAD thread) {
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const messageEventScope event;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetFloat(value, thread);
  }
}

void outlet::SendInt(int value, YSE::THREAD thread) {
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const messageEventScope event;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetInt(value, thread);
  }
}

void outlet::SendList(const std::string& value, YSE::THREAD thread) {
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const messageEventScope event;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetList(value, thread);
  }
}

void outlet::SendMessage(const std::string& value, YSE::THREAD thread) {
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const messageEventScope event;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetMessage(value, thread);
  }
}

void outlet::SendBuffer(YSE::DSP::buffer* value, YSE::THREAD thread) {
  // A link carries no samples (issue #1038); its target must not count it as
  // a signal arriving.
  if (link) return;
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetBuffer(value, thread);
  }
}

void outlet::SendSilence(YSE::THREAD thread) {
  if (link || type != OUT_TYPE::BUFFER) return;
  SendDepthGuard guard;
  if (!guard.allowed) return;
  const graphReadScope scope(owner);
  const auto& targets = resolveTargets(scope);
  for (unsigned int i = 0; i < targets.size(); i++) {
    targets[i]->SetSilence(thread);
  }
}

void outlet::SendSubpatchMute(unsigned int mask, bool on) {
  // Only a snapshot knows which subpatcher a boundary object stands for: the
  // containment annotation is control-side and may be rewritten under mtx
  // while this runs on the audio thread (issue #1137).
  const graphReadScope scope(owner);
  const GraphState* graph = scope.Graph();
  if (!OwnedBy(graph)) {
    graph = (graph != nullptr && graphId >= 0) ? scope.Latest() : nullptr;
    if (!OwnedBy(graph)) return;
  }
  const auto bits = static_cast<std::uint8_t>(mask);
  for (const inlet* in : graph->outletTargets[graphId]) {
    const int id = in->GraphId();
    if (id < 0 || static_cast<size_t>(id) >= graph->inletSubpatcher.size() ||
        graph->inletOwner[id] != in) {
      continue;
    }
    gSubpatcher* subpatcher = graph->inletSubpatcher[id];
    if (subpatcher != nullptr) subpatcher->SetMute(bits, on);
  }
}

void outlet::ArmBang() {
  if (type == OUT_TYPE::BUFFER) return;
  armed = armedKind::BANG;
  owner->MarkOutletArmed();
}

void outlet::ArmFloat(float value) {
  if (type == OUT_TYPE::BUFFER) return;
  armed = armedKind::FLOAT;
  armedFloat = value;
  owner->MarkOutletArmed();
}

void outlet::ArmInt(int value) {
  if (type == OUT_TYPE::BUFFER) return;
  armed = armedKind::INT;
  armedInt = value;
  owner->MarkOutletArmed();
}

void outlet::FlushArmed(YSE::THREAD thread) {
  // Disarm before sending, so anything armed while the send runs lands in the
  // next flush instead of being cleared here.
  const armedKind kind = armed;
  armed = armedKind::NONE;
  switch (kind) {
  case armedKind::BANG:
    SendBang(thread);
    break;
  case armedKind::FLOAT:
    SendFloat(armedFloat, thread);
    break;
  case armedKind::INT:
    SendInt(armedInt, thread);
    break;
  case armedKind::NONE:
    break;
  }
}

void outlet::UnwireFromPeers() {
  // Clear first so any reentrant inlet->Disconnect(this) (the buffer/dsp
  // branch calls back into this outlet) finds nothing to erase mid-iteration.
  std::vector<inlet*> conns;
  conns.swap(connections);
  for (unsigned int i = 0; i < conns.size(); i++) {
    conns[i]->Disconnect(this);
  }
}

void outlet::Connect(inlet* in) {
  for (unsigned int i = 0; i < connections.size(); i++) {
    if (connections[i] == in) return;
  }
  connections.push_back(in);
}

void outlet::Disconnect(inlet* in) {
  for (unsigned int i = 0; i < connections.size(); i++) {
    if (connections[i] == in) {
      connections.erase(connections.begin() + i);
    }
  }
}

void outlet::DumpJSON(nlohmann::json::value_type& json) {
  json["Count"] = connections.size();
  for (unsigned int i = 0; i < connections.size(); i++) {
    json[std::to_string(i)]["Object"] = connections[i]->GetObjectID();
    json[std::to_string(i)]["Inlet"] = connections[i]->GetPosition();
  }
}

unsigned int outlet::GetConnections() {
  return static_cast<unsigned int>(connections.size());
}

unsigned int outlet::GetTarget(unsigned int connection) {
  if (connection < connections.size()) {
    return connections[connection]->GetObjectID();
  }
  // Not 0 — object IDs start at 0 (issue #730), so 0 is a real target and
  // would be indistinguishable from "there is no such edge". This is the same
  // answer pObject::GetConnectionTarget gives for an outlet that does not
  // exist, so one function has one unanswerable-query value (issue #737).
  return pObject::kNoObjectID;
}

unsigned int outlet::GetTargetInlet(unsigned int connection) {
  if (connection < connections.size()) {
    return connections[connection]->GetPosition();
  }
  // Not 0 — inlet 0 is the leftmost inlet and the one most edges arrive at, so
  // it cannot double as "there is no such edge" (issue #736). Same answer
  // pObject::GetConnectionTargetInlet gives for an outlet that does not exist,
  // so one function has one unanswerable-query value.
  return pObject::kNoInletIndex;
}

void outlet::SetDoc(const std::string& label, const std::string& doc, const std::string& range) {
  docLabel = label;
  docDescription = doc;
  docRange = range;
}
