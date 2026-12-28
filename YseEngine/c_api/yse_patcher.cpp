#include "yse_c/yse_patcher.h"
#include "yse_c_internal.hpp"

#include "../patcher/patcher.hpp"
#include "../patcher/patcherImplementation.h"
#include "../patcher/pHandle.hpp"
#include "../patcher/pObject.h"
#include "../patcher/pRegistry.h"
#include "../patcher/pEnums.h"
#include "../patcher/inlet.h"
#include "../patcher/outlet.h"
#include "../patcher/parameters.h"
#include "../headers/enums.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
  // ── Send-callback bridge (issue #907) ───────────────────────────────
  //
  // The engine hands a patcher's unmatched sends to a C++ oscHandler. This is
  // that handler for a C host: it copies the message into one malloc'd block
  // the receiver owns and calls the host's function pointer.
  //
  // It runs on whichever non-audio thread emitted the message — the host's,
  // or the timer worker behind a millisecond `.metro` — so the host may be
  // installing on one thread while it dispatches on another. The (cb,
  // user_data) pair is therefore one immutable node behind one atomic pointer
  // (#902, #916), reclaimed with the MIDI raw bridge's handshake: a dispatch
  // bumps `readers`, loads the pair, copies both fields to its stack and drops
  // `readers` again before it allocates or calls out; an install exchanges the
  // pointer and waits for `readers` to read zero before freeing what it swapped
  // out. All seq_cst, so either the installer sees the increment or the
  // dispatch loads the new pair. No user code is inside that window, so a
  // callback that re-installs from inside itself does not wait on itself.
  //
  // The bridge itself lives exactly as long as the handle. It is installed in
  // the engine while a callback is set and detached while none is, so a
  // cleared callback also stops yse_patcher_pass_* from answering 1 for a name
  // nothing receives. Its lifetime past a detach is what keeps a dispatch that
  // already loaded it safe; the engine's SetOscHandler grace period (no other
  // thread still inside the old handler on return) is what lets destroy free
  // it.
  struct SendPair {
    YsePatcherSendCallback cb;
    void* user_data;
  };

  class SendBridge final : public YSE::oscHandler {
  public:
    SendBridge() = default;
    SendBridge(const SendBridge&) = delete;
    SendBridge& operator=(const SendBridge&) = delete;
    SendBridge(SendBridge&&) = delete;
    SendBridge& operator=(SendBridge&&) = delete;
    ~SendBridge() override {
      delete pair.load(std::memory_order_acquire);
    }

    void Send(const std::string& to) override {
      Deliver(to, YSE_OUT_BANG, 0, 0.f, nullptr);
    }
    void Send(const std::string& to, int value) override {
      Deliver(to, YSE_OUT_INT, value, 0.f, nullptr);
    }
    void Send(const std::string& to, float value) override {
      Deliver(to, YSE_OUT_FLOAT, 0, value, nullptr);
    }
    void Send(const std::string& to, const std::string& value) override {
      Deliver(to, YSE_OUT_LIST, 0, 0.f, &value);
    }

    std::atomic<SendPair*> pair{nullptr};
    std::atomic<unsigned int> readers{0};

  private:
    void Deliver(const std::string& to, YseOutType kind, int i, float f,
                 const std::string* s) noexcept {
      readers.fetch_add(1, std::memory_order_seq_cst);
      const SendPair* current = pair.load(std::memory_order_seq_cst);
      YsePatcherSendCallback cb = current != nullptr ? current->cb : nullptr;
      void* user = current != nullptr ? current->user_data : nullptr;
      readers.fetch_sub(1, std::memory_order_release);
      if (cb == nullptr) return;
      // One block: the address, then (for a list) the payload. A Dart
      // NativeCallable.listener runs after this returns, so the strings must
      // outlive the call; freeing the address releases both.
      const size_t addressSize = to.size() + 1;
      const size_t total = addressSize + (s != nullptr ? s->size() + 1 : 0);
      auto* block = static_cast<char*>(std::malloc(total));
      if (block == nullptr) return;
      std::memcpy(block, to.c_str(), addressSize);
      char* payload = nullptr;
      if (s != nullptr) {
        payload = block + addressSize;
        std::memcpy(payload, s->c_str(), s->size() + 1);
      }
      cb(user, block, kind, i, f, payload);
    }
  };

  // ── Path-resolver bridge (issue #1255) ──────────────────────────────
  //
  // The engine asks a C++ pathResolver where a file the patch names lives.
  // This is that resolver for a C host: it copies the request into one
  // malloc'd block the receiver owns and calls the host's function pointer.
  // The answer comes back through yse_patcher_resolve_reply, which needs no
  // bridge at all — the engine matches it by request id.
  //
  // It runs on the background file thread while the host may install on
  // another, so the (cb, user_data) pair is one immutable node behind one
  // atomic pointer, reclaimed with SendBridge's reader-count handshake: no
  // user code is inside that window, so a callback that re-installs from
  // inside itself does not wait on itself. Never on the audio thread, so the
  // malloc per request is fine.
  //
  // The bridge lives exactly as long as the handle; it is installed in the
  // engine while a callback is set. The engine's SetPathResolver grace period
  // (no thread still inside the old resolver on return) is what lets destroy
  // free it.
  struct PathPair {
    YsePatcherPathResolverCallback cb;
    void* user_data;
  };

  class PathBridge final : public YSE::pathResolver {
  public:
    PathBridge() = default;
    PathBridge(const PathBridge&) = delete;
    PathBridge& operator=(const PathBridge&) = delete;
    PathBridge(PathBridge&&) = delete;
    PathBridge& operator=(PathBridge&&) = delete;
    ~PathBridge() override {
      delete pair.load(std::memory_order_acquire);
    }

    void Resolve(const YSE::pathRequest& request) override {
      readers.fetch_add(1, std::memory_order_seq_cst);
      const PathPair* current = pair.load(std::memory_order_seq_cst);
      YsePatcherPathResolverCallback cb = current != nullptr ? current->cb : nullptr;
      void* user = current != nullptr ? current->user_data : nullptr;
      readers.fetch_sub(1, std::memory_order_release);
      if (cb == nullptr) {
        // Cleared between the engine's load and this one: refuse now rather
        // than leave the request to its timeout.
        YSE::patcher::ResolveReply(request.id, nullptr);
        return;
      }
      // One block: the name, then the object type. Freeing the name releases
      // both. The name is a scheduler slot's path and the type a literal, so
      // both end within PATH_CAPACITY; each read stops there regardless, and
      // each copy is terminated here rather than trusted to carry one.
      constexpr size_t cap = YSE::PATCHER::fileScheduler::PATH_CAPACITY;
      const char* type = request.objectType != nullptr ? request.objectType : "";
      const size_t nameLength = strnlen(request.name, cap - 1);
      const size_t typeLength = strnlen(type, cap - 1);
      auto* block = static_cast<char*>(std::malloc(nameLength + 1 + typeLength + 1));
      if (block == nullptr) {
        YSE::patcher::ResolveReply(request.id, nullptr);
        return;
      }
      std::memcpy(block, request.name, nameLength);
      block[nameLength] = '\0';
      char* objectType = block + nameLength + 1;
      std::memcpy(objectType, type, typeLength);
      objectType[typeLength] = '\0';
      cb(user, self, request.id, block, static_cast<YsePathAccess>(request.access), objectType,
         request.objectId);
    }

    std::atomic<PathPair*> pair{nullptr};
    std::atomic<unsigned int> readers{0};
    YsePatcher* self = nullptr;
  };

  // Refuses every file. A patcher that had a path resolver keeps this one when
  // its handle goes: a sound or the voices of a synth can play the patch on, and
  // the host has not allowed them the engine's own rules for file names.
  class RefusePaths final : public YSE::pathResolver {
  public:
    void Resolve(const YSE::pathRequest& request) override {
      YSE::patcher::ResolveReply(request.id, nullptr);
    }
  };

  RefusePaths& refusePaths() {
    static RefusePaths* const instance =
        new RefusePaths(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
    return *instance;
  }

  // What a YsePatcher* points at: the engine patcher plus its bridges.
  struct YsePatcherImpl {
    YSE::patcher cpp;
    SendBridge bridge;
    PathBridge paths;
    // Set once yse_patcher_init succeeds. The engine patcher no-ops every
    // call made before create() and has no public "created" query, so this
    // is what lets yse_patcher_parse_json report YSE_ERR_NOT_INITIALIZED
    // instead of a silent success (issue #910). Control thread only, like
    // init and parse themselves.
    bool initialized = false;
  };

  inline YsePatcherImpl* to_impl(YsePatcher* p) {
    return reinterpret_cast<YsePatcherImpl*>(p);
  }
  inline YSE::patcher* to_cpp(YsePatcher* p) {
    return &to_impl(p)->cpp;
  }
  inline YSE::pHandle* to_cpp(YsePHandle* h) {
    return reinterpret_cast<YSE::pHandle*>(h);
  }
  inline YsePHandle* to_c(YSE::pHandle* h) {
    return reinterpret_cast<YsePHandle*>(h);
  }

  size_t copy_string(const std::string& src, char* buf, size_t cap) {
    if (buf != nullptr && cap > 0) {
      const size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
      std::memcpy(buf, src.data(), n);
      buf[n] = '\0';
    }
    return src.size();
  }

  // The snprintf-style GUI-value read (issue #1338). A GUI-value poll can be
  // destructive (`.b` clears the press it reports) and a value can move between
  // calls (`~scope`), so a size query that polled and a fill that polled again
  // handed the press to the query and a different value to the fill. A read
  // that does not fit — the NULL size query or a buffer that is too small — is
  // held on the handle instead, and the next read of the same value (the whole
  // state, or the same cell) returns it without polling; a read that fits
  // releases it. A read of the other form drops it and polls: mixing the two
  // forms on one object is already outside the contract.
  template <typename Poll>
  size_t read_gui_value(YSE::pHandle* h, bool whole, unsigned int cell, char* buf, size_t cap,
                        Poll&& poll) {
    YSE::pHandle::HeldGuiValue& held = h->heldGuiValue;
    const bool same = held.held && held.whole == whole && (whole || held.cell == cell);
    held.held = false;
    std::string value = same ? std::move(held.value) : poll();
    const size_t len = copy_string(value, buf, cap);
    if (buf == nullptr || len >= cap) {
      held.whole = whole;
      held.cell = cell;
      held.value = std::move(value);
      held.held = true;
    }
    return len;
  }

  // ── Registry metadata cache ─────────────────────────────────────────
  // Built lazily on the first metadata API call by instantiating every
  // registered object once and copying its in-code doc fields into a
  // process-static structure. Strings are owned by the cache; their
  // c_str() pointers stay valid until process exit, which is the
  // lifetime contract the header documents.
  //
  // Main-thread only — std::call_once / function-local static
  // initialisation is fine here because none of these calls are reached
  // from the audio callback.

  struct InletMeta {
    std::string label;
    std::string doc;
    std::string range;
    unsigned int accepts;
  };
  struct OutletMeta {
    std::string label;
    std::string doc;
    std::string range;
    YseOutType type;
    bool link; // a link outlet (issue #1410): reports BUFFER, carries no samples
  };
  struct ParamMeta {
    std::string name;
    std::string defaultValue;
    std::string doc;
    std::string range;
    bool variadic;
  };
  struct TypeMeta {
    std::string name;
    std::string description;
    YsePCategory category;
    bool isDsp;
    bool requiresMidiDevice;
    std::vector<std::string> dspClasses;
    std::vector<InletMeta> inlets;
    std::vector<OutletMeta> outlets;
    std::vector<ParamMeta> params;
  };

  YsePCategory mapCategory(YSE::PATCHER::pCategory c) {
    using YSE::PATCHER::pCategory;
    switch (c) {
    case pCategory::UNSET:
      return YSE_PCAT_UNSET;
    case pCategory::OSC:
      return YSE_PCAT_OSC;
    case pCategory::FILTER:
      return YSE_PCAT_FILTER;
    case pCategory::MATH:
      return YSE_PCAT_MATH;
    case pCategory::GENERIC:
      return YSE_PCAT_GENERIC;
    case pCategory::GUI:
      return YSE_PCAT_GUI;
    case pCategory::TIME:
      return YSE_PCAT_TIME;
    case pCategory::MIDI:
      return YSE_PCAT_MIDI;
    case pCategory::ROUTING:
      return YSE_PCAT_ROUTING;
    case pCategory::CONTROL:
      return YSE_PCAT_CONTROL;
    case pCategory::LIST:
      return YSE_PCAT_LIST;
    case pCategory::STRING:
      return YSE_PCAT_STRING;
    case pCategory::COLLECTION:
      return YSE_PCAT_COLLECTION;
    case pCategory::DICT:
      return YSE_PCAT_DICT;
    case pCategory::ARRAY:
      return YSE_PCAT_ARRAY;
    case pCategory::RANDOM:
      return YSE_PCAT_RANDOM;
    case pCategory::IO:
      return YSE_PCAT_IO;
    case pCategory::ENCAPSULATION:
      return YSE_PCAT_ENCAPSULATION;
    case pCategory::SEQUENCE:
      return YSE_PCAT_SEQUENCE;
    case pCategory::ANALYSIS:
      return YSE_PCAT_ANALYSIS;
    case pCategory::DYNAMICS:
      return YSE_PCAT_DYNAMICS;
    case pCategory::SAMPLING:
      return YSE_PCAT_SAMPLING;
    case pCategory::SPECTRAL:
      return YSE_PCAT_SPECTRAL;
    case pCategory::DELAY:
      return YSE_PCAT_DELAY;
    case pCategory::COUNT_:
      break; // sentinel, not a category (drift guard in yse_enums_check.cpp)
    }
    return YSE_PCAT_UNSET;
  }

  const char* categoryName(YsePCategory c) {
    switch (c) {
    case YSE_PCAT_UNSET:
      return "UNSET";
    case YSE_PCAT_OSC:
      return "OSC";
    case YSE_PCAT_FILTER:
      return "FILTER";
    case YSE_PCAT_MATH:
      return "MATH";
    case YSE_PCAT_GENERIC:
      return "GENERIC";
    case YSE_PCAT_GUI:
      return "GUI";
    case YSE_PCAT_TIME:
      return "TIME";
    case YSE_PCAT_MIDI:
      return "MIDI";
    case YSE_PCAT_ROUTING:
      return "ROUTING";
    case YSE_PCAT_CONTROL:
      return "CONTROL";
    case YSE_PCAT_LIST:
      return "LIST";
    case YSE_PCAT_STRING:
      return "STRING";
    case YSE_PCAT_COLLECTION:
      return "COLLECTION";
    case YSE_PCAT_DICT:
      return "DICT";
    case YSE_PCAT_ARRAY:
      return "ARRAY";
    case YSE_PCAT_RANDOM:
      return "RANDOM";
    case YSE_PCAT_IO:
      return "IO";
    case YSE_PCAT_ENCAPSULATION:
      return "ENCAPSULATION";
    case YSE_PCAT_SEQUENCE:
      return "SEQUENCE";
    case YSE_PCAT_ANALYSIS:
      return "ANALYSIS";
    case YSE_PCAT_DYNAMICS:
      return "DYNAMICS";
    case YSE_PCAT_SAMPLING:
      return "SAMPLING";
    case YSE_PCAT_SPECTRAL:
      return "SPECTRAL";
    case YSE_PCAT_DELAY:
      return "DELAY";
    }
    return "UNKNOWN";
  }

  const char* outTypeName(YseOutType t) {
    switch (t) {
    case YSE_OUT_INVALID:
      return "INVALID";
    case YSE_OUT_BANG:
      return "BANG";
    case YSE_OUT_FLOAT:
      return "FLOAT";
    case YSE_OUT_INT:
      return "INT";
    case YSE_OUT_BUFFER:
      return "BUFFER";
    case YSE_OUT_LIST:
      return "LIST";
    case YSE_OUT_ANY:
      return "ANY";
    }
    return "UNKNOWN";
  }

  struct MetaCache {
    std::vector<TypeMeta> types;
    std::unordered_map<std::string, size_t> indexByName;
  };

  const MetaCache& buildCache() {
    static const MetaCache cache = [] {
      MetaCache c;
      auto names = YSE::PATCHER::Register().AllNames();
      c.types.reserve(names.size());
      for (const auto& name : names) {
        std::unique_ptr<YSE::PATCHER::pObject> obj(YSE::PATCHER::Register().Get(name));
        if (!obj) continue;

        TypeMeta tm;
        tm.name = name;
        tm.description = obj->GetDescription();
        tm.category = mapCategory(obj->GetCategory());
        tm.isDsp = obj->IsDSPObject();
        tm.requiresMidiDevice = YSE::PATCHER::Register().RequiresMidiDevice(name);
        tm.dspClasses = obj->GetDspClasses();

        tm.inlets.reserve(static_cast<size_t>(obj->NumInputs()));
        for (int i = 0; i < obj->NumInputs(); ++i) {
          auto* port = obj->GetInlet(i);
          InletMeta im;
          if (port) {
            im.label = port->GetDocLabel();
            im.doc = port->GetDocDescription();
            im.range = port->GetRange();
            im.accepts = port->GetAcceptedTypes();
          } else {
            im.accepts = 0;
          }
          tm.inlets.push_back(std::move(im));
        }

        tm.outlets.reserve(static_cast<size_t>(obj->NumOutputs()));
        for (int i = 0; i < obj->NumOutputs(); ++i) {
          auto* port = obj->GetOutlet(i);
          OutletMeta om;
          om.type = static_cast<YseOutType>(obj->GetOutputType(static_cast<unsigned int>(i)));
          om.link = port != nullptr && port->IsLink();
          if (port) {
            om.label = port->GetDocLabel();
            om.doc = port->GetDocDescription();
            om.range = port->GetRange();
          }
          tm.outlets.push_back(std::move(om));
        }

        const auto& paramDocs = obj->GetParamDocs();
        tm.params.reserve(paramDocs.size());
        for (const auto& pd : paramDocs) {
          ParamMeta pm;
          pm.name = pd.name;
          pm.defaultValue = pd.defaultValue;
          pm.doc = pd.doc;
          pm.range = pd.range;
          pm.variadic = pd.variadic;
          tm.params.push_back(std::move(pm));
        }

        c.indexByName.emplace(tm.name, c.types.size());
        c.types.push_back(std::move(tm));
      }
      return c;
    }();
    return cache;
  }

  // The metadata entry points reach the cache through these two, so the one
  // step that allocates — building it, or the std::string key a lookup makes —
  // is behind the ABI exception barrier (issue #901). A build that threw is
  // retried on the next call: a function-local static whose initialiser throws
  // is left uninitialised.
  const MetaCache* cacheOrNull() noexcept {
    return yse_c::guard("yse_patcher metadata", static_cast<const MetaCache*>(nullptr),
                        [] { return &buildCache(); });
  }

  const TypeMeta* findType(const char* type_name) noexcept {
    if (!type_name) return nullptr;
    return yse_c::guard("yse_patcher metadata", static_cast<const TypeMeta*>(nullptr),
                        [type_name]() -> const TypeMeta* {
                          const auto& cache = buildCache();
                          auto it = cache.indexByName.find(type_name);
                          if (it == cache.indexByName.end()) return nullptr;
                          return &cache.types[it->second];
                        });
  }

} // namespace

YSE::patcher* yse_c::patcher_from_handle(YsePatcher* h) {
  return h != nullptr ? to_cpp(h) : nullptr;
}

bool yse_c::patcher_is_initialized(YsePatcher* h) {
  return h != nullptr && to_impl(h)->initialized;
}

extern "C" {

YSE_C_API YsePatcher* yse_patcher_create(void) {
  try {
    auto* impl = new YsePatcherImpl();
    impl->paths.self = reinterpret_cast<YsePatcher*>(impl);
    return reinterpret_cast<YsePatcher*>(impl);
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("patcher_create: unknown C++ exception");
    return nullptr;
  }
}

YSE_C_API void yse_patcher_destroy(YsePatcher* p) {
  if (!p) return;
  YsePatcherImpl* impl = to_impl(p);
  // Detach the bridge first. A patcher loaded into a sound outlives this
  // handle (the sound keeps rendering its graph, timers included), so the
  // engine must stop reaching the bridge before it is freed below; on return
  // no other thread is still inside it (issue #907).
  impl->cpp.SetOscHandler(nullptr);
  // The same for the path resolver (issue #1255): on return no file job is
  // inside the bridge. A request it already posted can still be answered,
  // since yse_patcher_resolve_reply never touches this handle. Without a
  // resolver, the voices a synth made of the patch would open its files under
  // the engine's own rules from here on (issue #1481).
  const bool resolved = impl->paths.pair.load(std::memory_order_seq_cst) != nullptr;
  impl->cpp.SetPathResolver(resolved ? &refusePaths() : nullptr);
  delete impl;
}

YSE_C_API YseStatus yse_patcher_set_send_callback(YsePatcher* p, YsePatcherSendCallback cb,
                                                  void* user_data) {
  if (!p) return YSE_ERR_INVALID_HANDLE;
  YsePatcherImpl* impl = to_impl(p);
  // The install allocates, so it runs inside the ABI exception barrier.
  return yse_c::guard("yse_patcher_set_send_callback", YSE_ERR_EXCEPTION, [&] {
    SendBridge& bridge = impl->bridge;
    SendPair* next = cb != nullptr ? new SendPair{cb, user_data} : nullptr;
    SendPair* old = bridge.pair.exchange(next, std::memory_order_seq_cst);
    // The engine sees the bridge exactly while a pair is set. Re-read after
    // each install so two threads re-installing at once still leave the engine
    // agreeing with whichever pair won.
    YSE::oscHandler* wanted = nullptr;
    do {
      wanted = bridge.pair.load(std::memory_order_seq_cst) != nullptr ? &bridge : nullptr;
      impl->cpp.SetOscHandler(wanted);
    } while ((bridge.pair.load(std::memory_order_seq_cst) != nullptr ? &bridge : nullptr) !=
             wanted);
    if (old != nullptr) {
      // Quiescence: once no dispatch is between its increment and decrement of
      // `readers`, none can still be reading `old` (see SendBridge).
      while (bridge.readers.load(std::memory_order_seq_cst) != 0)
        std::this_thread::yield();
      delete old;
    }
    return YSE_OK;
  });
}

YSE_C_API void yse_patcher_free_message(char* address) {
  std::free(address);
}

YSE_C_API YseStatus yse_patcher_set_path_resolver(YsePatcher* p, YsePatcherPathResolverCallback cb,
                                                  void* user_data, unsigned int timeout_ms) {
  if (!p) return YSE_ERR_INVALID_HANDLE;
  YsePatcherImpl* impl = to_impl(p);
  // The install allocates, so it runs inside the ABI exception barrier.
  return yse_c::guard("yse_patcher_set_path_resolver", YSE_ERR_EXCEPTION, [&] {
    PathBridge& bridge = impl->paths;
    PathPair* next = cb != nullptr ? new PathPair{cb, user_data} : nullptr;
    PathPair* old = bridge.pair.exchange(next, std::memory_order_seq_cst);
    // The engine sees the bridge exactly while a pair is set; re-read after
    // each install so two threads re-installing at once still leave the engine
    // agreeing with whichever pair won.
    YSE::pathResolver* wanted = nullptr;
    do {
      wanted = bridge.pair.load(std::memory_order_seq_cst) != nullptr ? &bridge : nullptr;
      impl->cpp.SetPathResolver(wanted, timeout_ms);
    } while ((bridge.pair.load(std::memory_order_seq_cst) != nullptr ? &bridge : nullptr) !=
             wanted);
    if (old != nullptr) {
      // Quiescence: once no dispatch is between its increment and decrement of
      // `readers`, none can still be reading `old` (see PathBridge).
      while (bridge.readers.load(std::memory_order_seq_cst) != 0)
        std::this_thread::yield();
      delete old;
    }
    return YSE_OK;
  });
}

YSE_C_API YseStatus yse_patcher_resolve_reply(unsigned int request_id, const char* path) {
  return yse_c::guard("yse_patcher_resolve_reply", YSE_ERR_EXCEPTION, [&] {
    // A path the engine cannot carry still answers the request — as a
    // refusal, so the object fails now rather than at the timeout. The scan
    // stops at PATH_CAPACITY: a host string that is longer, or that never
    // terminates, is refused without being read past what the engine takes.
    const bool usable = path != nullptr && path[0] != '\0' &&
                        strnlen(path, YSE::PATCHER::fileScheduler::PATH_CAPACITY) <
                            YSE::PATCHER::fileScheduler::PATH_CAPACITY;
    const bool waiting = YSE::patcher::ResolveReply(request_id, usable ? path : nullptr);
    if (!waiting) {
      yse_c::set_last_error("yse_patcher_resolve_reply: no request " + std::to_string(request_id) +
                            " is waiting (answered, timed out, or its patcher is gone)");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (path != nullptr && !usable) {
      yse_c::set_last_error("yse_patcher_resolve_reply: path is empty or longer than " +
                            std::to_string(YSE::PATCHER::fileScheduler::PATH_CAPACITY - 1) +
                            " bytes; request refused");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

YSE_C_API YseStatus yse_patcher_init(YsePatcher* p, int main_outputs) {
  if (!p) {
    yse_c::set_last_error("yse_patcher_init: patcher handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  // The engine sizes its output list with this count, so a negative one would
  // surface as a length_error from deep inside the constructor.
  if (main_outputs < 0) {
    yse_c::set_last_error("yse_patcher_init: main_outputs must not be negative");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return yse_c::guard("yse_patcher_init", YSE_ERR_EXCEPTION, [&] {
    to_cpp(p)->create(main_outputs);
    to_impl(p)->initialized = true;
    return YSE_OK;
  });
}

YSE_C_API int yse_patcher_is_mounted(const YsePatcher* p) {
  if (!p) return 0;
  return reinterpret_cast<const YsePatcherImpl*>(p)->cpp.IsMounted() ? 1 : 0;
}

YSE_C_API void yse_patcher_release_shared_names(YsePatcher* p) {
  if (!p) return;
  yse_c::guard_void("yse_patcher_release_shared_names", [&] { to_cpp(p)->ReleaseSharedNames(); });
}

YSE_C_API unsigned int yse_patcher_file_requests_in_flight(const YsePatcher* p) {
  if (!p) return 0;
  return reinterpret_cast<const YsePatcherImpl*>(p)->cpp.FileRequestsInFlight();
}

YSE_C_API unsigned long long yse_patcher_file_requests_dropped(const YsePatcher* p) {
  if (!p) return 0;
  return reinterpret_cast<const YsePatcherImpl*>(p)->cpp.FileRequestsDropped();
}

// The engine's name() refuses rather than throws (issue #921) — it logs and
// keeps the old name — so a refusal is read back off name() afterwards instead
// of re-checking the length here, which would restate the engine's rule in a
// second place. "" (and NULL) restores the auto-name and always succeeds.
YSE_C_API YseStatus yse_patcher_set_name(YsePatcher* p, const char* name) {
  if (!p) return YSE_ERR_INVALID_HANDLE;
  const char* requested = name ? name : "";
  return yse_c::guard("yse_patcher_set_name", YSE_ERR_EXCEPTION, [&] {
    YSE::patcher& patcher = *to_cpp(p);
    patcher.name(requested);
    if (requested[0] != '\0' && patcher.name() != requested) {
      yse_c::set_last_error(
          std::string("yse_patcher_set_name: name \"") + requested + "\" refused (longer than " +
          std::to_string(YSE::PATCHER::patcherImplementation::MAX_PATCHER_NAME_LENGTH) +
          " characters); name unchanged");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

YSE_C_API size_t yse_patcher_get_name(YsePatcher* p, char* buf, size_t cap) {
  if (!p) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_patcher_get_name", buf, cap,
                             [&] { return copy_string(to_cpp(p)->name(), buf, cap); });
}

YSE_C_API YsePHandle* yse_patcher_create_object(YsePatcher* p, const char* type, const char* args) {
  if (!p || !type) return nullptr;
  try {
    return to_c(to_cpp(p)->CreateObject(type, args ? std::string(args) : std::string()));
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("patcher_create_object: unknown C++ exception");
    return nullptr;
  }
}

YSE_C_API void yse_patcher_delete_object(YsePatcher* p, YsePHandle* obj) {
  if (!p || !obj) return;
  yse_c::guard_void("yse_patcher_delete_object", [&] { to_cpp(p)->DeleteObject(to_cpp(obj)); });
}

YSE_C_API void yse_patcher_clear(YsePatcher* p) {
  if (!p) return;
  yse_c::guard_void("yse_patcher_clear", [&] { to_cpp(p)->Clear(); });
}

YSE_C_API void yse_patcher_connect(YsePatcher* p, YsePHandle* from, int outlet, YsePHandle* to,
                                   int inlet) {
  if (!p || !from || !to) return;
  yse_c::guard_void("yse_patcher_connect",
                    [&] { to_cpp(p)->Connect(to_cpp(from), outlet, to_cpp(to), inlet); });
}

YSE_C_API YsePatcherConnectResult yse_patcher_connect_ex(YsePatcher* p, YsePHandle* from,
                                                         int outlet, YsePHandle* to, int inlet) {
  if (!p || !from || !to) return YSE_CONNECT_INVALID_HANDLE;
  return yse_c::guard("yse_patcher_connect_ex", YSE_CONNECT_ERROR, [&] {
    return static_cast<YsePatcherConnectResult>(
        to_cpp(p)->Connect(to_cpp(from), outlet, to_cpp(to), inlet));
  });
}

YSE_C_API void yse_patcher_disconnect(YsePatcher* p, YsePHandle* from, int outlet, YsePHandle* to,
                                      int inlet) {
  if (!p || !from || !to) return;
  yse_c::guard_void("yse_patcher_disconnect",
                    [&] { to_cpp(p)->Disconnect(to_cpp(from), outlet, to_cpp(to), inlet); });
}

YSE_C_API int yse_patcher_is_valid_object(const char* type) {
  if (!type) return 0;
  return yse_c::guard("yse_patcher_is_valid_object", 0,
                      [&] { return YSE::patcher::IsValidObject(type) ? 1 : 0; });
}

// Subpatchers (issue #545). A NULL `container` is meaningful here rather than a
// no-op — it is how an object is moved back out to the top level — so only the
// patcher and the object itself are null-checked.
YSE_C_API void yse_patcher_set_container(YsePatcher* p, YsePHandle* obj, YsePHandle* container) {
  if (!p || !obj) return;
  yse_c::guard_void("yse_patcher_set_container",
                    [&] { to_cpp(p)->SetContainer(to_cpp(obj), to_cpp(container)); });
}

// These three, and the object-list queries further down, take the patcher's
// std::mutex, whose lock() may throw std::system_error — so they run behind
// the barrier too, not only the calls that allocate (issue #953).
YSE_C_API YsePHandle* yse_patcher_get_container(YsePatcher* p, YsePHandle* obj) {
  if (!p || !obj) return nullptr;
  return yse_c::guard("yse_patcher_get_container", static_cast<YsePHandle*>(nullptr),
                      [&] { return to_c(to_cpp(p)->GetContainer(to_cpp(obj))); });
}

YSE_C_API int yse_patcher_subpatcher_inlets(YsePatcher* p, YsePHandle* container) {
  if (!p || !container) return 0;
  return yse_c::guard("yse_patcher_subpatcher_inlets", 0,
                      [&] { return to_cpp(p)->SubpatcherInlets(to_cpp(container)); });
}

YSE_C_API int yse_patcher_subpatcher_outlets(YsePatcher* p, YsePHandle* container) {
  if (!p || !container) return 0;
  return yse_c::guard("yse_patcher_subpatcher_outlets", 0,
                      [&] { return to_cpp(p)->SubpatcherOutlets(to_cpp(container)); });
}

YSE_C_API size_t yse_patcher_dump_json(YsePatcher* p, char* buf, size_t cap) {
  if (!p) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_patcher_dump_json", buf, cap,
                             [&] { return copy_string(to_cpp(p)->DumpJSON(), buf, cap); });
}

YSE_C_API YseStatus yse_patcher_parse_json(YsePatcher* p, const char* content) {
  return yse_patcher_parse_json_ex(p, content, nullptr);
}

YSE_C_API YseStatus yse_patcher_parse_json_ex(YsePatcher* p, const char* content,
                                              unsigned int* dropped_cords) {
  if (dropped_cords) *dropped_cords = 0;
  if (!p) {
    yse_c::set_last_error("yse_patcher_parse_json: patcher handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  if (!content) {
    yse_c::set_last_error("yse_patcher_parse_json: content is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (!to_impl(p)->initialized) {
    yse_c::set_last_error("yse_patcher_parse_json: patcher not initialized (call yse_patcher_init "
                          "first); nothing was loaded");
    return YSE_ERR_NOT_INITIALIZED;
  }
  // Malformed JSON, or a record missing a field the loader needs, throws out of
  // the engine's parser; the barrier turns that into YSE_ERR_EXCEPTION with
  // the parser's message.
  return yse_c::guard("yse_patcher_parse_json", YSE_ERR_EXCEPTION, [&] {
    const unsigned int dropped = to_cpp(p)->ParseJSON(content);
    if (dropped_cords) *dropped_cords = dropped;
    return YSE_OK;
  });
}

YSE_C_API unsigned int yse_patcher_objects(YsePatcher* p) {
  if (!p) return 0;
  return yse_c::guard("yse_patcher_objects", 0u, [&] { return to_cpp(p)->Objects(); });
}
YSE_C_API YsePHandle* yse_patcher_get_handle_from_list(YsePatcher* p, unsigned int idx) {
  if (!p) return nullptr;
  return yse_c::guard("yse_patcher_get_handle_from_list", static_cast<YsePHandle*>(nullptr),
                      [&] { return to_c(to_cpp(p)->GetHandleFromList(idx)); });
}
YSE_C_API YsePHandle* yse_patcher_get_handle_from_id(YsePatcher* p, unsigned int id) {
  if (!p) return nullptr;
  return yse_c::guard("yse_patcher_get_handle_from_id", static_cast<YsePHandle*>(nullptr),
                      [&] { return to_c(to_cpp(p)->GetHandleFromID(id)); });
}

YSE_C_API int yse_patcher_pass_bang(YsePatcher* p, const char* to) {
  if (!p || !to) return 0;
  return yse_c::guard("yse_patcher_pass_bang", 0, [&] { return to_cpp(p)->PassBang(to) ? 1 : 0; });
}
YSE_C_API int yse_patcher_pass_int(YsePatcher* p, int value, const char* to) {
  if (!p || !to) return 0;
  return yse_c::guard("yse_patcher_pass_int", 0,
                      [&] { return to_cpp(p)->PassData(value, std::string(to)) ? 1 : 0; });
}
YSE_C_API int yse_patcher_pass_float(YsePatcher* p, float value, const char* to) {
  if (!p || !to) return 0;
  return yse_c::guard("yse_patcher_pass_float", 0,
                      [&] { return to_cpp(p)->PassData(value, std::string(to)) ? 1 : 0; });
}
YSE_C_API int yse_patcher_pass_string(YsePatcher* p, const char* value, const char* to) {
  if (!p || !to || !value) return 0;
  return yse_c::guard("yse_patcher_pass_string", 0, [&] {
    return to_cpp(p)->PassData(std::string(value), std::string(to)) ? 1 : 0;
  });
}

// ─── parameters (issue #1481) ────────────────────────────────────────

YSE_C_API unsigned int yse_patcher_get_parameter_count(YsePatcher* p) {
  if (!p) return 0;
  return yse_c::guard("yse_patcher_get_parameter_count", 0u,
                      [&] { return to_cpp(p)->Parameters(); });
}

YSE_C_API size_t yse_patcher_get_parameter_name(YsePatcher* p, unsigned int index, char* buf,
                                                size_t cap) {
  return yse_c::guard_string("yse_patcher_get_parameter_name", buf, cap, [&] {
    YSE::patcherParameter info; // an empty name when there is no such parameter
    if (p) to_cpp(p)->GetParameterInfo(index, info);
    return copy_string(info.name, buf, cap);
  });
}

YSE_C_API size_t yse_patcher_get_parameter_unit(YsePatcher* p, unsigned int index, char* buf,
                                                size_t cap) {
  return yse_c::guard_string("yse_patcher_get_parameter_unit", buf, cap, [&] {
    YSE::patcherParameter info;
    if (p) to_cpp(p)->GetParameterInfo(index, info);
    return copy_string(info.unit, buf, cap);
  });
}

YSE_C_API YseStatus yse_patcher_get_parameter_range(YsePatcher* p, unsigned int index,
                                                    float* default_value, float* minimum,
                                                    float* maximum) {
  if (!p) {
    yse_c::set_last_error("yse_patcher_get_parameter_range: patcher handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  return yse_c::guard("yse_patcher_get_parameter_range", YSE_ERR_EXCEPTION, [&] {
    YSE::patcherParameter info;
    if (!to_cpp(p)->GetParameterInfo(index, info)) {
      yse_c::set_last_error("yse_patcher_get_parameter_range: the patch has no parameter " +
                            std::to_string(index));
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (default_value) *default_value = info.defaultValue;
    if (minimum) *minimum = info.minimum;
    if (maximum) *maximum = info.maximum;
    return YSE_OK;
  });
}

YSE_C_API YseStatus yse_patcher_set_parameter(YsePatcher* p, const char* name, float value) {
  if (!p) {
    yse_c::set_last_error("yse_patcher_set_parameter: patcher handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  if (!name) {
    yse_c::set_last_error("yse_patcher_set_parameter: name is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return yse_c::guard("yse_patcher_set_parameter", YSE_ERR_EXCEPTION, [&] {
    if (!to_cpp(p)->SetParameter(name, value)) {
      yse_c::set_last_error(
          std::string("yse_patcher_set_parameter: the patch has no parameter \"") + name +
          "\", or the value is not a finite number");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

YSE_C_API YseStatus yse_patcher_get_parameter(YsePatcher* p, const char* name, float* value) {
  if (!p) {
    yse_c::set_last_error("yse_patcher_get_parameter: patcher handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  if (!name || !value) {
    yse_c::set_last_error("yse_patcher_get_parameter: name or value is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return yse_c::guard("yse_patcher_get_parameter", YSE_ERR_EXCEPTION, [&] {
    if (!to_cpp(p)->GetParameter(name, *value)) {
      yse_c::set_last_error(
          std::string("yse_patcher_get_parameter: the patch has no parameter \"") + name + "\"");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

// ─── handle accessors ────────────────────────────────────────────────

YSE_C_API size_t yse_phandle_get_type(YsePHandle* h, char* buf, size_t cap) {
  if (!h) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_phandle_get_type", buf, cap, [&] {
    const char* s = to_cpp(h)->Type();
    return copy_string(s ? std::string(s) : std::string(), buf, cap);
  });
}
YSE_C_API size_t yse_phandle_get_name(YsePHandle* h, char* buf, size_t cap) {
  if (!h) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_phandle_get_name", buf, cap,
                             [&] { return copy_string(to_cpp(h)->GetName(), buf, cap); });
}
YSE_C_API size_t yse_phandle_get_params(YsePHandle* h, char* buf, size_t cap) {
  if (!h) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_phandle_get_params", buf, cap,
                             [&] { return copy_string(to_cpp(h)->GetParams(), buf, cap); });
}
YSE_C_API size_t yse_phandle_get_gui_value(YsePHandle* h, char* buf, size_t cap) {
  if (!h) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_phandle_get_gui_value", buf, cap, [&] {
    return read_gui_value(to_cpp(h), true, 0, buf, cap, [&] { return to_cpp(h)->GetGuiValue(); });
  });
}
YSE_C_API unsigned int yse_phandle_get_gui_value_count(YsePHandle* h) {
  // 0 rather than 1 on NULL: a handle that names no object has no cells, and
  // a host looping `for (i = 0; i < count; ++i)` must not be handed a cell to
  // read off a null handle.
  if (!h) return 0;
  return to_cpp(h)->GetGuiValueCount();
}
YSE_C_API size_t yse_phandle_get_gui_value_at(YsePHandle* h, unsigned int index, char* buf,
                                              size_t cap) {
  if (!h) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  // An out-of-range index is the object's own answer (""), not an error here:
  // the count can change under a live SetParams between a host's count read
  // and its cell reads, so "past the end" is a normal outcome of a legitimate
  // poll rather than a caller mistake. See pObject.h.
  return yse_c::guard_string("yse_phandle_get_gui_value_at", buf, cap, [&] {
    return read_gui_value(to_cpp(h), false, index, buf, cap,
                          [&] { return to_cpp(h)->GetGuiValueAt(index); });
  });
}
YSE_C_API int yse_phandle_gui_value_is_settable(YsePHandle* h) {
  if (!h) return 0;
  return to_cpp(h)->GuiValueIsSettable() ? 1 : 0;
}
// One object's saved state (issue #1350). Not guard_string: its failure answer
// is 0, which here is a real answer — "nothing saved" — so every failure, a
// busy store or a throw, comes back as YSE_PHANDLE_STATE_UNREADABLE instead.
YSE_C_API size_t yse_phandle_get_state(YsePHandle* h, char* buf, size_t cap) {
  if (buf && cap > 0) buf[0] = '\0';
  if (!h) return 0;
  return yse_c::guard("yse_phandle_get_state", YSE_PHANDLE_STATE_UNREADABLE, [&] {
    std::string state;
    if (!to_cpp(h)->GetState(state)) {
      yse_c::set_last_error("yse_phandle_get_state: the object stayed busy through every retry; "
                            "try again");
      return YSE_PHANDLE_STATE_UNREADABLE;
    }
    return copy_string(state, buf, cap);
  });
}
YSE_C_API int yse_phandle_set_state(YsePHandle* h, const char* json) {
  if (!h) {
    yse_c::set_last_error("yse_phandle_set_state: handle is NULL");
    return 0;
  }
  if (!json) {
    yse_c::set_last_error("yse_phandle_set_state: json is NULL");
    return 0;
  }
  return yse_c::guard("yse_phandle_set_state", 0, [&] {
    if (!to_cpp(h)->SetState(json)) {
      yse_c::set_last_error("yse_phandle_set_state: the object could not be rebuilt");
      return 0;
    }
    return 1;
  });
}
YSE_C_API size_t yse_phandle_get_gui_property(YsePHandle* h, const char* key, char* buf,
                                              size_t cap) {
  if (!h || !key) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_phandle_get_gui_property", buf, cap,
                             [&] { return copy_string(to_cpp(h)->GetGuiProperty(key), buf, cap); });
}
YSE_C_API void yse_phandle_set_gui_property(YsePHandle* h, const char* key, const char* value) {
  if (!h || !key) return;
  yse_c::guard_void("yse_phandle_set_gui_property", [&] {
    to_cpp(h)->SetGuiProperty(key, value ? std::string(value) : std::string());
  });
}

// All four setters run the target's handler — and whatever it sends on to —
// synchronously on this thread, and that cascade may allocate or reach a C++
// oscHandler that throws, so every one of them is behind the barrier, not only
// the list setter (issue #953).
YSE_C_API void yse_phandle_set_bang(YsePHandle* h, unsigned int inlet) {
  if (!h) return;
  yse_c::guard_void("yse_phandle_set_bang", [&] { to_cpp(h)->SetBang(inlet); });
}
YSE_C_API void yse_phandle_set_int(YsePHandle* h, unsigned int inlet, int v) {
  if (!h) return;
  yse_c::guard_void("yse_phandle_set_int", [&] { to_cpp(h)->SetIntData(inlet, v); });
}
YSE_C_API void yse_phandle_set_float(YsePHandle* h, unsigned int inlet, float v) {
  if (!h) return;
  yse_c::guard_void("yse_phandle_set_float", [&] { to_cpp(h)->SetFloatData(inlet, v); });
}
YSE_C_API void yse_phandle_set_list(YsePHandle* h, unsigned int inlet, const char* v) {
  if (!h || !v) return;
  yse_c::guard_void("yse_phandle_set_list", [&] { to_cpp(h)->SetListData(inlet, v); });
}
// A malformed argument string (a non-number for a numeric param) throws out of
// the re-parse; the barrier reports it through yse_last_error() and the object
// keeps its previous params.
YSE_C_API void yse_phandle_set_params(YsePHandle* h, const char* args) {
  if (!h || !args) return;
  yse_c::guard_void("yse_phandle_set_params", [&] { to_cpp(h)->SetParams(args); });
}

YSE_C_API int yse_phandle_get_inputs(YsePHandle* h) {
  return h ? to_cpp(h)->GetInputs() : 0;
}
YSE_C_API int yse_phandle_get_outputs(YsePHandle* h) {
  return h ? to_cpp(h)->GetOutputs() : 0;
}
// On a subpatcher these two resolve the pin through its boundary objects under
// the owning patcher's std::mutex (issue #545 / #942), so they share the
// barrier of the mtx-taking patcher queries above (issue #953). The remaining
// accessors read fixed-size fields or vector sizes and cannot throw.
YSE_C_API int yse_phandle_is_dsp_input(YsePHandle* h, unsigned int inlet) {
  if (!h) return 0;
  return yse_c::guard("yse_phandle_is_dsp_input", 0,
                      [&] { return to_cpp(h)->IsDSPInput(inlet) ? 1 : 0; });
}
YSE_C_API YseOutType yse_phandle_output_data_type(YsePHandle* h, unsigned int pin) {
  if (!h) return YSE_OUT_INVALID;
  return yse_c::guard("yse_phandle_output_data_type", YSE_OUT_INVALID,
                      [&] { return static_cast<YseOutType>(to_cpp(h)->OutputDataType(pin)); });
}
// Issue #1410. The inlet one resolves a subpatcher's pin like
// yse_phandle_is_dsp_input, so it shares that barrier; the outlet one reads a
// flag fixed at construction and is guarded for symmetry.
YSE_C_API int yse_phandle_is_link_output(YsePHandle* h, unsigned int pin) {
  if (!h) return 0;
  return yse_c::guard("yse_phandle_is_link_output", 0,
                      [&] { return to_cpp(h)->IsLinkOutput(pin) ? 1 : 0; });
}
YSE_C_API int yse_phandle_accepts_link_input(YsePHandle* h, unsigned int inlet) {
  if (!h) return 0;
  return yse_c::guard("yse_phandle_accepts_link_input", 0,
                      [&] { return to_cpp(h)->AcceptsLinkInput(inlet) ? 1 : 0; });
}
// Object IDs are per-patcher and start at 0 (issue #730), so 0 is the first
// object in every patch and cannot also mean "no object" — these two answer
// YSE_PATCHER_ID_NONE instead of the header's blanket 0-on-NULL (issue #732).
YSE_C_API unsigned int yse_phandle_get_id(YsePHandle* h) {
  return h ? to_cpp(h)->GetID() : YSE_PATCHER_ID_NONE;
}

YSE_C_API unsigned int yse_phandle_get_connections(YsePHandle* h, unsigned int outlet) {
  return h ? to_cpp(h)->GetConnections(outlet) : 0;
}
// The sentinel this file hands out is the engine's own, so a caller can compare
// yse_phandle_get_id against yse_phandle_get_connection_target without either
// side translating. If the engine ever changes its mind, this stops the build
// rather than letting the ABI's published value drift away from it.
static_assert(YSE_PATCHER_ID_NONE == YSE::PATCHER::pObject::kNoObjectID,
              "YSE_PATCHER_ID_NONE must be pObject::kNoObjectID");
YSE_C_API unsigned int yse_phandle_get_connection_target(YsePHandle* h, unsigned int outlet,
                                                         unsigned int connection) {
  // #732 added the two range checks here because the engine indexed
  // `outputs[outlet]` unguarded and asking it about a nonexistent outlet was
  // itself an out-of-bounds read. #737 moved that guard into the engine, where
  // every caller gets it, and made it answer kNoObjectID — the same number as
  // YSE_PATCHER_ID_NONE — for both an absent outlet and an absent connection.
  // Repeating the checks here would only restate what the callee now
  // guarantees, in a second place that can fall out of step with it.
  return h ? to_cpp(h)->GetConnectionTarget(outlet, connection) : YSE_PATCHER_ID_NONE;
}
// Same discipline as YSE_PATCHER_ID_NONE above, for the other domain: the
// number the ABI publishes is the engine's own, so a drift stops the build.
// The two sentinels are the same number by choice, not by accident — see
// pObject::kNoInletIndex for why they agree and still get separate names.
static_assert(YSE_PATCHER_INLET_NONE == YSE::PATCHER::pObject::kNoInletIndex,
              "YSE_PATCHER_INLET_NONE must be pObject::kNoInletIndex");
YSE_C_API unsigned int yse_phandle_get_connection_target_inlet(YsePHandle* h, unsigned int outlet,
                                                               unsigned int connection) {
  // The engine answers kNoInletIndex for an absent outlet and for an absent
  // connection (issue #736), so the only case left for the wrapper is the NULL
  // handle — no bounds check here, for the same reason
  // yse_phandle_get_connection_target carries none.
  return h ? to_cpp(h)->GetConnectionTargetInlet(outlet, connection) : YSE_PATCHER_INLET_NONE;
}

// ─── registry metadata ───────────────────────────────────────────────

YSE_C_API int yse_patcher_get_type_count(void) {
  const MetaCache* cache = cacheOrNull();
  return cache ? static_cast<int>(cache->types.size()) : 0;
}

YSE_C_API const char* yse_patcher_get_type_name(int index) {
  const MetaCache* cache = cacheOrNull();
  if (!cache || index < 0 || static_cast<size_t>(index) >= cache->types.size()) return "";
  return cache->types[static_cast<size_t>(index)].name.c_str();
}

YSE_C_API const char* yse_patcher_get_type_description(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return t ? t->description.c_str() : "";
}

YSE_C_API YsePCategory yse_patcher_get_type_category(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return t ? t->category : YSE_PCAT_UNSET;
}

YSE_C_API int yse_patcher_get_type_is_dsp(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return (t && t->isDsp) ? 1 : 0;
}

YSE_C_API int yse_patcher_get_inlet_count(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return t ? static_cast<int>(t->inlets.size()) : 0;
}

YSE_C_API void yse_patcher_get_inlet_info(const char* type_name, int idx, const char** label,
                                          const char** doc, const char** range,
                                          unsigned int* accepts_bitmask) {
  const TypeMeta* t = findType(type_name);
  if (!t || idx < 0 || static_cast<size_t>(idx) >= t->inlets.size()) {
    if (label) *label = "";
    if (doc) *doc = "";
    if (range) *range = "";
    if (accepts_bitmask) *accepts_bitmask = 0;
    return;
  }
  const InletMeta& in = t->inlets[static_cast<size_t>(idx)];
  if (label) *label = in.label.c_str();
  if (doc) *doc = in.doc.c_str();
  if (range) *range = in.range.c_str();
  if (accepts_bitmask) *accepts_bitmask = in.accepts;
}

YSE_C_API int yse_patcher_get_outlet_count(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return t ? static_cast<int>(t->outlets.size()) : 0;
}

YSE_C_API void yse_patcher_get_outlet_info(const char* type_name, int idx, const char** label,
                                           const char** doc, const char** range, YseOutType* type) {
  const TypeMeta* t = findType(type_name);
  if (!t || idx < 0 || static_cast<size_t>(idx) >= t->outlets.size()) {
    if (label) *label = "";
    if (doc) *doc = "";
    if (range) *range = "";
    if (type) *type = YSE_OUT_INVALID;
    return;
  }
  const OutletMeta& out = t->outlets[static_cast<size_t>(idx)];
  if (label) *label = out.label.c_str();
  if (doc) *doc = out.doc.c_str();
  if (range) *range = out.range.c_str();
  if (type) *type = out.type;
}

YSE_C_API int yse_patcher_get_param_count(const char* type_name) {
  const TypeMeta* t = findType(type_name);
  return t ? static_cast<int>(t->params.size()) : 0;
}

YSE_C_API void yse_patcher_get_param_info(const char* type_name, int idx, const char** name,
                                          const char** doc, const char** default_value,
                                          const char** range) {
  const TypeMeta* t = findType(type_name);
  if (!t || idx < 0 || static_cast<size_t>(idx) >= t->params.size()) {
    if (name) *name = "";
    if (doc) *doc = "";
    if (default_value) *default_value = "";
    if (range) *range = "";
    return;
  }
  const ParamMeta& pm = t->params[static_cast<size_t>(idx)];
  if (name) *name = pm.name.c_str();
  if (doc) *doc = pm.doc.c_str();
  if (default_value) *default_value = pm.defaultValue.c_str();
  if (range) *range = pm.range.c_str();
}

YSE_C_API int yse_patcher_get_param_variadic(const char* type_name, int idx) {
  const TypeMeta* t = findType(type_name);
  if (!t || idx < 0 || static_cast<size_t>(idx) >= t->params.size()) return 0;
  return t->params[static_cast<size_t>(idx)].variadic ? 1 : 0;
}

YSE_C_API int yse_patcher_get_outlet_is_link(const char* type_name, int idx) {
  const TypeMeta* t = findType(type_name);
  if (!t || idx < 0 || static_cast<size_t>(idx) >= t->outlets.size()) return 0;
  return t->outlets[static_cast<size_t>(idx)].link ? 1 : 0;
}

YSE_C_API char* yse_patcher_get_metadata_json(void) {
  // Mirrors tools/dump_patcher_metadata/main.cpp exactly so binding-side
  // consumers can swap between the file-on-disk snapshot and the in-memory
  // string without noticing the difference.
  try {
    nlohmann::json root = nlohmann::json::object();
    const auto& cache = buildCache();
    for (const auto& tm : cache.types) {
      nlohmann::json entry = nlohmann::json::object();
      entry["name"] = tm.name;
      entry["category"] = categoryName(tm.category);
      entry["is_dsp"] = tm.isDsp;
      entry["requires_midi_device"] = tm.requiresMidiDevice;
      entry["dsp_classes"] = tm.dspClasses;
      entry["description"] = tm.description;

      nlohmann::json inlets = nlohmann::json::array();
      for (size_t i = 0; i < tm.inlets.size(); ++i) {
        const auto& in = tm.inlets[i];
        nlohmann::json p = nlohmann::json::object();
        p["index"] = static_cast<int>(i);
        p["label"] = in.label;
        p["doc"] = in.doc;
        p["range"] = in.range;
        nlohmann::json accepts = nlohmann::json::array();
        if (in.accepts & YSE_IN_ACCEPTS_BUFFER) accepts.push_back("BUFFER");
        if (in.accepts & YSE_IN_ACCEPTS_FLOAT) accepts.push_back("FLOAT");
        if (in.accepts & YSE_IN_ACCEPTS_INT) accepts.push_back("INT");
        if (in.accepts & YSE_IN_ACCEPTS_BANG) accepts.push_back("BANG");
        if (in.accepts & YSE_IN_ACCEPTS_LIST) accepts.push_back("LIST");
        if (in.accepts & YSE_IN_ACCEPTS_LINK) accepts.push_back("LINK");
        p["accepts"] = std::move(accepts);
        inlets.push_back(std::move(p));
      }
      entry["inlets"] = std::move(inlets);

      nlohmann::json outlets = nlohmann::json::array();
      for (size_t i = 0; i < tm.outlets.size(); ++i) {
        const auto& out = tm.outlets[i];
        nlohmann::json p = nlohmann::json::object();
        p["index"] = static_cast<int>(i);
        p["label"] = out.label;
        p["doc"] = out.doc;
        p["range"] = out.range;
        p["type"] = outTypeName(out.type);
        p["link"] = out.link;
        outlets.push_back(std::move(p));
      }
      entry["outlets"] = std::move(outlets);

      nlohmann::json params = nlohmann::json::array();
      for (const auto& pm : tm.params) {
        nlohmann::json p = nlohmann::json::object();
        p["name"] = pm.name;
        p["default"] = pm.defaultValue;
        p["doc"] = pm.doc;
        p["range"] = pm.range;
        p["variadic"] = pm.variadic;
        params.push_back(std::move(p));
      }
      entry["params"] = std::move(params);

      root[tm.name] = std::move(entry);
    }
    const std::string serialized = root.dump(2);
    char* buf = static_cast<char*>(std::malloc(serialized.size() + 1));
    if (!buf) {
      yse_c::set_last_error("yse_patcher_get_metadata_json: out of memory");
      return nullptr;
    }
    std::memcpy(buf, serialized.data(), serialized.size());
    buf[serialized.size()] = '\0';
    return buf;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("yse_patcher_get_metadata_json: unknown C++ exception");
    return nullptr;
  }
}

} // extern "C"
