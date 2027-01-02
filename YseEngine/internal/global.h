/*
  ==============================================================================

    global.h
    Created: 27 Jan 2014 10:18:27pm
    Author:  yvan

  ==============================================================================
*/

#ifndef GLOBAL_H_INCLUDED
#define GLOBAL_H_INCLUDED

#include <cstdint>
#include <memory>

#include "../headers/types.hpp"
#include "../classes.hpp"
#include "threadPool.h"
#include "renderScheduler.h"

namespace YSE {

  namespace INTERNAL {

    class NamedBus;

    class global {
    public:
      bool isActive() {
        return active;
      }

      // True between the end of system::initShared() and the start of
      // system::close(). Within a session, SAMPLERATE is immutable: the device
      // writers in portaudioDeviceManager.cpp / oboeImplementation.cpp assert
      // !isSampleRateLocked() before mutating SAMPLERATE. Lookup tables and
      // other SAMPLERATE-derived caches across the engine rely on this
      // contract.
      bool isSampleRateLocked() {
        return sampleRateLocked;
      }

      // Which *kind* of session is up: true between init() and close(), false
      // between initOffline() and close(), and false whenever no session is
      // active at all (issue #719).
      //
      // The engine used to record only *that* a session was active, never
      // whether the host asked for a device, so nothing downstream could tell
      // the two apart. That is invisible in a fresh process — initOffline()
      // skips Pa_Initialize, and every PortAudio call then fails closed — but
      // Pa_Initialize runs once per process and the only call that undoes it
      // (managerObject::terminate()) is private and destructor-only. So in any
      // process that ever called init(), an offline session's resume() found a
      // real default output device and opened a stream on it, which breaks
      // renderOffline()'s single-threaded contract (deviceManager.h) by putting
      // a live callback thread beside the caller's own render loop.
      //
      // Control thread only (system::initShared / close / openDevice write it,
      // system::resume reads it); atomic to match `active` next to it.
      bool isDeviceSession() {
        return sessionHasDevice;
      }

      void addSlowJob(threadPoolJob* job);

      // Wait until every slow job is done; see threadPool::awaitIdle(). For an
      // offline render.
      std::uint64_t awaitSlowJobs();

      // While one with `on` exists on a thread, addSlowJob() there also waits, as
      // awaitSlowJobs() does. So what is asked for in the middle of an offline
      // block is there at once, and not at a moment in that block or a later one
      // that depends on the speed of the machine (issue #1684). First it waits
      // for its turn, because another patch may hear what the job does (issue
      // #1686). The thread may hold nothing that a slow job waits for, or a task
      // that renders before this one.
      class slowJobsAtOnce {
      public:
        explicit slowJobsAtOnce(bool on);
        ~slowJobsAtOnce();
        slowJobsAtOnce(const slowJobsAtOnce&) = delete;
        slowJobsAtOnce& operator=(const slowJobsAtOnce&) = delete;
        slowJobsAtOnce(slowJobsAtOnce&&) = delete;
        slowJobsAtOnce& operator=(slowJobsAtOnce&&) = delete;

      private:
        const bool before;
      };

      // The task-graph render scheduler (issue #859). The audio thread builds
      // the channel graph into it and runs one block per callback (see
      // CHANNEL::managerObject::render()).
      renderScheduler& renderer() {
        return render;
      }

      // Render worker count, applied now (issue #857). Internal hook for the
      // render golden test and the render benchmarks; the public knob is
      // requestRenderWorkers() below. -1 restores the auto-sized default
      // (renderScheduler::autoWorkerCount()); 0 means no render workers at all
      // — the rendering thread runs the whole task graph itself. Also becomes
      // the request, so it persists across System::close()/init().
      //
      // Control thread only, and only while nothing renders: an offline session
      // between renderOffline() calls, or no live audio callback. It joins and
      // re-spawns the render workers (see renderScheduler::setWorkerCount).
      void setRenderWorkerCount(Int numThreads);
      // Resolved worker count currently in effect.
      Int renderWorkerCount() const;

      // The render thread-count setting (issue #861, System().renderThreads()).
      // Any negative value means auto. Applied at once when that is safe — no
      // session, or an offline session, whose renderOffline() runs on the
      // calling thread — and otherwise stored for the next init(): a live
      // device callback may be rendering, and re-sizing joins the workers.
      // Persists across close()/init(). Control thread.
      void requestRenderWorkers(Int numThreads);
      Int requestedRenderWorkers() const {
        return renderWorkersRequest.load();
      }

      // System().update() asks for a tick of the managers, which the next block takes.
      // A flag and not a count: calls that nothing rendered (a paused device, a host
      // that loads) gave each later block a tick of its own, in which nothing had
      // moved, and so wrong velocities (issue #1733).
      void flagForUpdate() {
        update = true;
      }
      bool needsUpdate() {
        return update;
      }
      // Before the work of the tick, so that what is asked for meanwhile gets the next.
      bool takeUpdate() {
        return update.exchange(false);
      }

      // Global named bus (issue #121). Constructed lazily in init() and
      // destroyed in close() so no subscriber and no queued message persists
      // across an init/close cycle. The handle counters are the deliberate
      // exception: they are process-global (issues #389, #716) precisely so
      // the next session cannot reissue a value a surviving subscriber still
      // holds. Calling namedBus() before init() or after close() is a
      // programming error.
      NamedBus& namedBus();

      // Embedded-CPython lifecycle (issue #124). These are no-ops unless the
      // engine was built with YSE_ENABLE_PYTHON; the interpreter and the
      // script thread it owns are file-static in global.cpp so this header
      // carries no Python dependency and no macro-dependent layout. Called by
      // system::init / update / close around the audio-device boundary —
      // start after the device opens, stop before it closes.
      void startScripting();
      void wakeScripting();
      void stopScripting();

      // Scripting C-API bridge (issue #125). The C API (yse_python.cpp) is the
      // only consumer; these stay in INTERNAL so the C ABI surface never leaks
      // a C++ type. All are no-ops (or trivial stores) unless the engine was
      // built with YSE_ENABLE_PYTHON, and they carry no Python dependency.

      // Sink invoked on the main thread, once per Error result drained from the
      // script runtime's outbound queue in drainScriptResults(). The string is
      // the formatted traceback and is valid only for the duration of the call.
      using ScriptErrorSink = void (*)(const char* traceback, void* userdata);

      // Install (or clear, with nullptr) the error sink. Stored with the
      // project's atomic-swap callback convention so the C API can install or
      // replace it concurrently with a dispatch already in flight.
      void setScriptErrorSink(ScriptErrorSink sink, void* userdata);

      // Enqueue UTF-8 source for asynchronous evaluation on the script thread.
      // The runtime takes a copy; the caller may free its buffer on return.
      void pushScript(std::string source);

      // Drain every completed result; for each Error, invoke the installed sink
      // with its traceback. Called from system::update() on the main thread.
      void drainScriptResults();

      global();
      ~global();

    private:
      void init();
      void close();

      threadPool slowThreads;
      renderScheduler render;

      std::unique_ptr<NamedBus> bus;

      // See requestRenderWorkers(); -1 = auto.
      aInt renderWorkersRequest{-1};

      aBool update;
      aBool active; // set true after System().init(), false at System().close()
      aBool sampleRateLocked;
      // See isDeviceSession(). Set from initShared()'s openDevice argument,
      // promoted by a successful system::openDevice(), cleared at close().
      aBool sessionHasDevice;

      friend class YSE::system; // system needs access to the init and close method
    };

    global& Global();
  } // namespace INTERNAL
} // namespace YSE

#endif // GLOBAL_H_INCLUDED
