/**
  @file
  yse_patcher.h — Max/MSP-style modular DSP/event graph.
  C ABI mirror of YseEngine/patcher/{patcher,pHandle,pObjectList}.hpp.

  A YsePatcher owns its YsePHandle objects — never destroy handles
  directly, use yse_patcher_delete_object().

  Outgoing messages reach the host through yse_patcher_set_send_callback
  (the C mirror of patcher::SetOscHandler), besides the bus.

  Object type identifiers are the same strings YSE::OBJ exposes
  ("~sine", ".+", "~lp", etc.). See patcher/pObjectList.hpp upstream.

  Convention: every void-returning function in this header is a null-safe
  no-op when called with a NULL handle (patcher or phandle). Status
  queries return 0 / false / NULL on NULL — except the handful where 0 is
  itself a valid answer and would be indistinguishable from the failure:
  yse_phandle_output_data_type answers YSE_OUT_INVALID, the two
  object-ID queries (yse_phandle_get_id,
  yse_phandle_get_connection_target) answer YSE_PATCHER_ID_NONE, and
  yse_phandle_get_connection_target_inlet answers YSE_PATCHER_INLET_NONE.
*/

#ifndef YSE_C_PATCHER_H_INCLUDED
#define YSE_C_PATCHER_H_INCLUDED

#include "yse_common.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YsePatcher
#define YSE_C_HANDLE_YsePatcher
/** Owned — release with yse_patcher_destroy. Voices that a synth made of it
   (yse_synth_add_voices_patcher) do not need it to live: they play on. */
typedef struct YsePatcher YsePatcher;
#endif
#ifndef YSE_C_HANDLE_YsePHandle
#define YSE_C_HANDLE_YsePHandle
/** Borrowed — owned by the parent YsePatcher. Release with
   yse_patcher_delete_object(patcher, handle); never call a destroy on
   the handle directly. */
typedef struct YsePHandle YsePHandle;
#endif

/** "No such object" — the answer from every function in this header that
   returns a patcher object ID but has nothing to report.

   Object IDs are per-patcher and start at 0 (issue #730), so 0 is the ID
   of the first object in every patch and cannot double as a failure
   marker. This value matches the engine's pObject::kNoStorageID, which is
   what an object belonging to no patcher reports, and it is never a real
   object's ID: a patcher issues the smallest number none of its live
   objects holds (issue #733), so the largest ID it can hand out is its
   live object count — 2^32 objects would have to fit in memory at once.

   yse_patcher_get_handle_from_id(p, YSE_PATCHER_ID_NONE) is NULL. */
#define YSE_PATCHER_ID_NONE 0xFFFFFFFFu

/** "No such inlet" — the answer from yse_phandle_get_connection_target_inlet
   when it has no edge to report an inlet for (issue #736).

   Inlet 0 is the leftmost inlet and the one most connections in a patch
   arrive at, so it cannot double as a failure marker any more than object
   ID 0 can. This value matches the engine's pObject::kNoInletIndex and is
   never a real inlet: an object would have to declare 2^32 of them.

   A separate name from YSE_PATCHER_ID_NONE on purpose, though the two hold
   the same number. An inlet index is not an object ID; comparing an inlet
   against the ID sentinel should read wrong at the call site even while it
   happens to work. Bindings should mirror both names rather than collapse
   them. */
#define YSE_PATCHER_INLET_NONE 0xFFFFFFFFu

/* ─── patcher lifecycle ────────────────────────────────────────────── */

YSE_C_API YsePatcher* yse_patcher_create(void);
YSE_C_API void yse_patcher_destroy(YsePatcher* p);

/** Give the patcher `main_outputs` audio outputs. YSE_OK on success (and on
   a repeat call, which the engine ignores: the first count stays);
   YSE_ERR_INVALID_HANDLE on a NULL patcher, YSE_ERR_INVALID_ARGUMENT on a
   negative count, YSE_ERR_EXCEPTION if the engine threw. Every failure
   leaves its reason in yse_last_error(). Control thread only. */
YSE_C_API YseStatus yse_patcher_init(YsePatcher* p, int main_outputs);

/** Non-zero while a sound loaded with yse_sound_load_patcher still owns this
   patcher (issue #1351). 0 before yse_patcher_init, for a patcher no sound
   ever played, and on NULL.

   It does not drop to 0 when yse_sound_destroy returns: the engine releases
   the sound's implementation later, on its own pool, and letting go of the
   patcher is the last thing it does. While this reads non-zero,
   yse_patcher_destroy only detaches the patch and the engine frees it later
   on that pool. Once it reads 0 the host owns the patch again, and
   yse_patcher_destroy frees it, with everything its objects hold, on the
   calling thread. A host that wants to choose that thread polls this after
   yse_sound_destroy, while the engine keeps running (audio playing,
   yse_system_update called as usual), before destroying the patcher. Any
   non-audio thread. */
YSE_C_API int yse_patcher_is_mounted(const YsePatcher* p);

/** Give up the process-wide names of this patcher's objects, for a patcher
   that is being closed but cannot be destroyed yet (issue #1459).

   Sample buffers (`~buffer` and every object that names one), buffer sets
   (`~polybuffer`) and cue lists (`~sflist`, `~sfplay`) are shared by name
   across every patcher and the host. While a closing patcher waits for its
   file requests, or for a sound to let go of it, a new patch with a
   `~buffer drums` would adopt its samples. After this call it gets a new,
   empty `drums`.

   The patcher keeps what it has: it goes on sounding, and a file request
   still waiting or running uses the old buffers. A name that something else
   also holds stays taken, with its samples: another patcher that has not
   called this, or a handle the host got from
   yse_dsp_sample_buffer_acquire, yse_dsp_sample_set_acquire,
   yse_dsp_file_stream_cues_acquire or their find functions. The names are free
   when the call returns; nothing has to render.

   There is no way back: a buffer the patcher names afterwards is the one it
   knew by that name at the call, or one of its own. The names `.coll`,
   `.dict`, `.array` and `.value` share follow the patcher's name instead:
   yse_patcher_set_name(p, NULL) frees those.

   yse_patcher_destroy does this itself when a sound still holds the graph, or
   a synth has voices of it. Those voices hold the names together with the
   patcher, so one call frees them for all.
   Nothing on NULL, before yse_patcher_init, or when called again. Control
   thread only. */
YSE_C_API void yse_patcher_release_shared_names(YsePatcher* p);

/* ─── naming ──────────────────────────────────────────────────────── */

/** Name the patcher (issue #896). The name scopes every bus slot and shared
   store inside it: they are addressed as "patcher.<name>.<slot>". Two
   patchers with the same name share those slots; uniqueness is not
   enforced. Renaming re-anchors every name-scoped object transparently.
   The name holds for every session: after close and a new init the patcher is
   on the bus again without a new call.

   NULL or "" restores the auto-generated "patcher_<N>" name. Called before
   yse_patcher_init, the name is stashed and applied at init; NULL / ""
   there drops a stashed name so init keeps the auto-name.

   A name longer than 55 characters is refused: YSE_ERR_INVALID_ARGUMENT,
   the reason in yse_last_error(), and the current name kept.
   YSE_ERR_INVALID_HANDLE on a NULL patcher. Control thread only. */
YSE_C_API YseStatus yse_patcher_set_name(YsePatcher* p, const char* name);

/** The current name, snprintf style — returns the full length and accepts a
   NULL buffer as a size query. Before yse_patcher_init this is the stashed
   name, or "" when there is none: the auto-name is assigned at init. */
YSE_C_API size_t yse_patcher_get_name(YsePatcher* p, char* buf, size_t cap);

/* ─── object management ───────────────────────────────────────────── */

YSE_C_API YsePHandle* yse_patcher_create_object(YsePatcher* p, const char* type, const char* args);
YSE_C_API void yse_patcher_delete_object(YsePatcher* p, YsePHandle* obj);
YSE_C_API void yse_patcher_clear(YsePatcher* p);

/** Draw / remove a cord. Both handles must be objects of `p`: a NULL handle,
   or one created by another patcher, is ignored (the engine logs the
   refusal) and the graph is left unchanged. */
YSE_C_API void yse_patcher_connect(YsePatcher* p, YsePHandle* from, int outlet, YsePHandle* to,
                                   int inlet);

/** yse_patcher_connect, answering what it did with the cord (issue #1410):
   YSE_CONNECT_OK when it is drawn, otherwise the reason it was refused —
   the same reason the engine logs. A refused cord leaves the graph as it
   was. YSE_CONNECT_INVALID_HANDLE on a NULL patcher or handle,
   YSE_CONNECT_NOT_INITIALIZED before yse_patcher_init, and
   YSE_CONNECT_ERROR, with the reason in yse_last_error(), if the engine
   threw. Control thread only. */
YSE_C_API YsePatcherConnectResult yse_patcher_connect_ex(YsePatcher* p, YsePHandle* from,
                                                         int outlet, YsePHandle* to, int inlet);
YSE_C_API void yse_patcher_disconnect(YsePatcher* p, YsePHandle* from, int outlet, YsePHandle* to,
                                      int inlet);

YSE_C_API int yse_patcher_is_valid_object(const char* type);

/* ─── subpatchers ─────────────────────────────────────────────────── */

/** A subpatcher is an object of type "patcher" that other objects are
   placed *inside*, so the parent patch addresses the group as one object
   (issue #545). Its boundary is made of ".inlet" / ".outlet" objects for
   message pins and "~inlet" / "~outlet" objects for signal pins (issue
   #764). Both rates share ONE index space: inlet N of a subpatcher is the
   ".inlet" or "~inlet" inside it whose index is N — a ".inlet 0" beside a
   "~inlet 1" presents two inlets, and one index cannot be claimed at both
   rates. yse_patcher_connect resolves that for you — connecting to a
   subpatcher records an ordinary edge straight to the boundary object.

   Containment is addressing, not storage. A nested object is an ordinary
   object in the patcher's one flat graph: it takes part in the same
   single atomic graph swap on every edit, and the audio thread's cost
   does not grow with nesting depth. */

/** Put obj inside the subpatcher `container`, or pass NULL for `container`
   to move obj back out to the top level. Refused (logged, no change) when
   container is not a "patcher" object in this patcher, when either handle
   belongs elsewhere, or when the move would put a subpatcher inside
   itself or one of its own descendants.

   Publishes no new graph — containment changes no edge and no pin. What
   it changes is what yse_patcher_connect / _disconnect mean when handed
   the subpatcher, and what yse_patcher_delete_object takes with it: a
   deleted subpatcher takes its contents, transitively. */
YSE_C_API void yse_patcher_set_container(YsePatcher* p, YsePHandle* obj, YsePHandle* container);

/** The subpatcher obj is inside, or NULL when it is at the top level (and
   NULL on a NULL argument). Borrowed, like every other handle here. */
YSE_C_API YsePHandle* yse_patcher_get_container(YsePatcher* p, YsePHandle* obj);

/** How many inlets / outlets a subpatcher presents to its parent: one past
   the highest index claimed by a boundary object among its contents —
   ".inlet" and "~inlet" (resp. ".outlet" and "~outlet") alike, counted in
   their one shared numbering — so a sparsely numbered boundary reports the range a parent
   can address rather than the number of boundary objects. 0 when the
   handle is not a subpatcher.

   A "patcher" object owns no pins of its own, so yse_phandle_get_inputs
   answers 0 for one — these are the questions to ask instead. */
YSE_C_API int yse_patcher_subpatcher_inlets(YsePatcher* p, YsePHandle* container);
YSE_C_API int yse_patcher_subpatcher_outlets(YsePatcher* p, YsePHandle* container);

/* ─── persistence ─────────────────────────────────────────────────── */

YSE_C_API size_t yse_patcher_dump_json(YsePatcher* p, char* buf, size_t cap);

/** Load a patch previously produced by yse_patcher_dump_json. Loading adds
   to the patcher: objects already in it are kept, and the loaded ones are
   created next to them. Call yse_patcher_clear first to replace the patch
   (issue #939). YSE_OK on
   success; YSE_ERR_INVALID_HANDLE on a NULL patcher,
   YSE_ERR_INVALID_ARGUMENT on NULL content, YSE_ERR_NOT_INITIALIZED before
   yse_patcher_init, and YSE_ERR_EXCEPTION when the content is malformed
   JSON or not a patch. Every failure leaves its reason in
   yse_last_error() and the patcher exactly as it was: nothing of the file
   is loaded (issue #938). Control thread only. */
YSE_C_API YseStatus yse_patcher_parse_json(YsePatcher* p, const char* content);

/** yse_patcher_parse_json, also reporting in *dropped_cords how many saved
   cords did not come back (issue #1410): cords yse_patcher_connect_ex would
   refuse — one that closes a signal loop, crosses a ~poly or ~pfft
   boundary, or names a pin the object no longer has — and cords to an
   object the load could not create. Each one is logged with its reason.
   *dropped_cords is 0 on every failure. dropped_cords may be NULL. */
YSE_C_API YseStatus yse_patcher_parse_json_ex(YsePatcher* p, const char* content,
                                              unsigned int* dropped_cords);

/* ─── enumeration ─────────────────────────────────────────────────── */

YSE_C_API unsigned int yse_patcher_objects(YsePatcher* p);
YSE_C_API YsePHandle* yse_patcher_get_handle_from_list(YsePatcher* p, unsigned int idx);
YSE_C_API YsePHandle* yse_patcher_get_handle_from_id(YsePatcher* p, unsigned int id);

/* ─── message I/O ─────────────────────────────────────────────────── */

/** Deliver a value to the ".r <to>" receivers in this patcher. 1 when one
   exists — or when a send callback is installed (see below): a message no
   receiver answers is then handed to the callback instead, and still
   reports 1. 0 when neither takes it, and on a NULL argument.
   While the patcher plays, the value waits for the next block. While nothing
   renders it (no sound or insert has it, or its sound is stopped, paused or
   virtual), it is delivered before the call returns, on this thread.
   When a synth has voices of this patcher (yse_synth_add_voices_patcher), the
   value reaches all of them, and so does everything sent with yse_phandle_set_*
   to an object of it. There is no call for a single voice. */
YSE_C_API int yse_patcher_pass_bang(YsePatcher* p, const char* to);
YSE_C_API int yse_patcher_pass_int(YsePatcher* p, int value, const char* to);
YSE_C_API int yse_patcher_pass_float(YsePatcher* p, float value, const char* to);
YSE_C_API int yse_patcher_pass_string(YsePatcher* p, const char* value, const char* to);

/* ─── parameters (issue #1481) ────────────────────────────────────── */

/** The parameters a patch declares with its `.param` and `~param` objects, so
   that a host can draw a control for each in a patch it did not write. They
   are listed in the order the objects are saved, one per name, those inside
   subpatchers included. An edit can change the list, so read it again after one.
   Not to be confused with yse_patcher_get_param_count and its companions, which
   describe the arguments of an object type.

   All of this works from yse_patcher_init on, for every patcher: one in a
   sound, one that an insert wraps as an effect, one that a synth has voices of
   (yse_synth_add_voices_patcher), or one that nothing plays. Any thread but the
   audio callback. */

/** How many parameters the patch has. 0 on NULL. */
YSE_C_API unsigned int yse_patcher_get_parameter_count(YsePatcher* p);

/** The name of parameter `index`, snprintf style: returns the full length and
   accepts a NULL buffer as a size query. "" and 0 past the last and on NULL. */
YSE_C_API size_t yse_patcher_get_parameter_name(YsePatcher* p, unsigned int index, char* buf,
                                                size_t cap);

/** What the number means, such as "Hz", in the same way. Also "" when the patch
   does not say. */
YSE_C_API size_t yse_patcher_get_parameter_unit(YsePatcher* p, unsigned int index, char* buf,
                                                size_t cap);

/** The value parameter `index` starts at, and the lowest and highest it takes.
   Pass NULL for what you do not need. YSE_ERR_INVALID_ARGUMENT, with nothing
   written, past the last; YSE_ERR_INVALID_HANDLE on a NULL patcher. */
YSE_C_API YseStatus yse_patcher_get_parameter_range(YsePatcher* p, unsigned int index,
                                                    float* default_value, float* minimum,
                                                    float* maximum);

/** Set a parameter by name. A value outside its range is brought into it.

   The patcher keeps the value, so it can be set before anything plays the
   patch. The patch gets it at the start of its next block; set more often
   before that, only the last one counts. When a synth has voices of the patch,
   this one call reaches all of them. Loading a patch starts every parameter at
   its default, and the value is not saved with it.

   YSE_ERR_INVALID_ARGUMENT, reason in yse_last_error(), when the patch has no
   parameter with this name, or `value` is not a finite number.
   YSE_ERR_INVALID_HANDLE on a NULL patcher. */
YSE_C_API YseStatus yse_patcher_set_parameter(YsePatcher* p, const char* name, float value);

/** The current value of a parameter, set by the host, the bus or the patch
   itself. YSE_ERR_INVALID_ARGUMENT, with `value` untouched, when the patch has
   no parameter with this name; YSE_ERR_INVALID_HANDLE on a NULL patcher. */
YSE_C_API YseStatus yse_patcher_get_parameter(YsePatcher* p, const char* name, float* value);

/* ─── send callback (issue #907) ──────────────────────────────────── */

/** A message the patcher sends to a name no ".r" in it receives: a ".s"
   inside the patch, or a yse_patcher_pass_* call, with nothing listening.

   `address` is the name it was sent to — the ".s" argument or the pass_*
   `to`, not the "patcher.<name>.<slot>" bus address. `kind` says which
   value it carries: YSE_OUT_BANG (none), YSE_OUT_INT (`i`), YSE_OUT_FLOAT
   (`f`) or YSE_OUT_LIST (`s`). The fields a kind does not use are 0 and
   NULL.

   The receiver OWNS the strings: `address` and `s` are one malloc'd block,
   released with yse_patcher_free_message(address), which frees `s` with it —
   never free `s` on its own. They stay valid after the callback returns, so
   an asynchronous host (a Dart NativeCallable.listener) can read them later.

   Threading: called synchronously on whichever thread emitted the message —
   the host's own for a pass_* or a yse_phandle_set_* that drives a ".s", an
   engine worker for a timer-driven one (a millisecond ".metro"). Never the
   audio callback: a ".s" fired while the patch renders (a file outlet, a
   chain driven by pass_*, a signal object) is queued, and the engine's
   background thread calls back with it shortly after the block, in order.
   One that does not fit the queue is dropped and logged. Keep it cheap and
   thread-safe. */
typedef void(YSE_C_CALLBACK* YsePatcherSendCallback)(void* user_data, char* address,
                                                     YseOutType kind, int i, float f, char* s);

/** Install the send callback; NULL for cb clears it. user_data is opaque and
   forwarded to every call. Replaces any previous callback, but a message
   already being dispatched on another thread may still reach the previous
   (cb, user_data) pair — always as a pair, never one install's cb with
   another's user_data. yse_patcher_destroy is the point after which no
   callback runs: it returns only once every call in progress on another
   thread has finished. Called before yse_patcher_init, the callback is kept
   and takes effect at init.

   While a callback is installed, pass_* answers 1 for a name nothing
   receives; once cleared, 0 again.

   May be called from inside the callback. Do not destroy the patcher from
   inside its own callback, and do not install, clear or destroy while
   holding a lock the callback itself takes: both wait for calls in progress
   on other threads. YSE_ERR_INVALID_HANDLE on a NULL patcher,
   YSE_ERR_EXCEPTION (reason in yse_last_error()) if the install could not
   allocate — the previous callback is then kept. */
YSE_C_API YseStatus yse_patcher_set_send_callback(YsePatcher* p, YsePatcherSendCallback cb,
                                                  void* user_data);

/** Release a message delivered to a YsePatcherSendCallback (pass its
   `address`) or a request delivered to a YsePatcherPathResolverCallback
   (pass its `name`). NULL is a no-op. */
YSE_C_API void yse_patcher_free_message(char* address);

/* ─── path resolver (issue #1255) ─────────────────────────────────── */

/** A file name the patch wants to read or write, for the host to place: the
   `read` / `write` messages of .coll, .textfile, .qlist, .mtr, .seq, ~seq,
   .dict.serialize, .dict.deserialize and ~capture, and the sound files
   ~buffer reads and writes, its file argument included, and the sound files
   ~sfinfo reports on. Absolute names are asked about too.

   `request_id` is what to answer with yse_patcher_resolve_reply. `patcher`
   is the patcher the request comes from, for comparison only: it may be
   destroyed before the host answers. `name` is the name exactly as the
   patch gave it, `access` whether the file is read or written, and
   `object_type` / `object_id` the requesting object (its type string and
   yse_phandle_get_id).

   The receiver OWNS the strings: `name` and `object_type` are one malloc'd
   block, released with yse_patcher_free_message(name), which frees
   `object_type` with it — never free `object_type` on its own. They stay
   valid after the callback returns, so an asynchronous host (a Dart
   NativeCallable.listener) can read them later.

   Threading: called on the engine's background file thread, never the audio
   callback. The file job is parked, not blocked: the callback may answer
   before it returns, from inside itself, or return at once and answer later
   from any thread. Keep it short either way — other background jobs wait
   while it runs. */
typedef void(YSE_C_CALLBACK* YsePatcherPathResolverCallback)(void* user_data, YsePatcher* patcher,
                                                             unsigned int request_id, char* name,
                                                             YsePathAccess access,
                                                             char* object_type,
                                                             unsigned int object_id);

/** Install the path resolver for this patcher's file access; NULL for cb
   removes it, and relative names are then resolved against the working
   directory as before. user_data is opaque and forwarded to every call.

   A request not answered within `timeout_ms` milliseconds (0 means 5000)
   fails the way a missing file does. The timeout is checked while the
   patcher renders, which is also when the failure reaches the object.

   Replaces any previous resolver, but a request already being posted on
   the file thread may still reach the previous (cb, user_data) pair —
   always as a pair. Returns once no call into the previous pair is in
   progress, so it may be released afterwards; requests it was already given
   can still be answered. yse_patcher_destroy is the point after which no
   callback runs. Called before yse_patcher_init, the resolver is kept and
   takes effect at init. May be called from inside the callback.

   The voices a synth has of this patcher ask the same resolver. After
   yse_patcher_destroy, what still plays the patch gets no files any more if a
   resolver was installed at that moment. Removing it first lets the voices
   open files by the engine's own rules.

   YSE_ERR_INVALID_HANDLE on a NULL patcher, YSE_ERR_EXCEPTION (reason in
   yse_last_error()) if the install could not allocate — the previous
   resolver is then kept. */
YSE_C_API YseStatus yse_patcher_set_path_resolver(YsePatcher* p, YsePatcherPathResolverCallback cb,
                                                  void* user_data, unsigned int timeout_ms);

/** Answer a YsePatcherPathResolverCallback request: `path` is the file to
   open, used exactly as given (an absolute path), or NULL to refuse, which
   fails the request the way a missing file does. Any thread, including from
   inside the callback, and needs no patcher handle, so a late answer for a
   destroyed patcher is safe.

   YSE_OK when the request was waiting and is now answered.
   YSE_ERR_INVALID_ARGUMENT, reason in yse_last_error(), when no request is
   waiting under `request_id` — it was answered already, timed out, or its
   patcher is gone — and when `path` is empty or 512 bytes or longer, which
   refuses the request. At most 512 bytes of `path` are read, so a string
   that has not ended by then is refused, not read past. */
YSE_C_API YseStatus yse_patcher_resolve_reply(unsigned int request_id, const char* path);

/** How many of this patcher's file requests are not finished yet (issue
   #1371): waiting for the engine's background file thread, running on it,
   waiting for the resolver's answer, or waiting for an earlier request of
   the patcher to finish first (issue #1376). A finished request that only
   waits for a render to reach its object is not counted. 0 on NULL, before
   yse_patcher_init, and for a patch with no object that reads or writes
   files.

   A request made while a resolver is installed must be answered by it.
   Removing the resolver before the engine has asked fails the request
   instead of opening the name in the working directory, and
   yse_patcher_destroy fails every request still waiting. To let a request
   the user just triggered (a `write` before the patch closes) land, keep
   the resolver installed and the host thread answering until this reads 0,
   then destroy the patcher. When the next patch opens before that, call
   yse_patcher_release_shared_names first (issue #1459). A request waiting
   for an answer counts until it is answered, or until its timeout is
   checked, which happens only while the patcher renders: bound the wait.
   Any non-audio thread.

   A finished request keeps its place among the patcher's four until a
   render delivers it (issue #1374), so this is not the room the next
   request has. Messages that find no room and wait in their object
   (`~buffer`, `~polybuffer`, `~waveform`, `~sfplay`, `~sflist`,
   `~playlist`; issue #1377) are not counted here either. */
YSE_C_API unsigned int yse_patcher_file_requests_in_flight(const YsePatcher* p);

/** How many of this patcher's file requests were lost (issue #1374):
   refused because all four places were taken, a path was empty or too
   long, or the data was too large, and messages that found their object's
   own queue of 64 full as well. A lost message is also logged (issue
   #1377). 0 on NULL, before yse_patcher_init, and for a patch with no object
   that reads or writes files. Any thread. */
YSE_C_API unsigned long long yse_patcher_file_requests_dropped(const YsePatcher* p);

/* ─── handle accessors ───────────────────────────────────────────── */

YSE_C_API size_t yse_phandle_get_type(YsePHandle* h, char* buf, size_t cap);
YSE_C_API size_t yse_phandle_get_name(YsePHandle* h, char* buf, size_t cap);
YSE_C_API size_t yse_phandle_get_params(YsePHandle* h, char* buf, size_t cap);

/* ─── GUI value protocol ──────────────────────────────────────────── */

/** What a host polls to draw an object (issue #551). GUI state is a list
   of string cells: a scalar control (".slider", ".t", ".i", ...) has one
   cell, a structured one (".rslider", ".multislider", ".matrixctrl") has
   several. The engine-side contract lives in patcher/pObject.h; these
   three functions are its ABI mirror.

   Host thread only, and a poll may be *destructive*: ".b" reports the
   press it is clearing. Poll a given object through the whole-state read
   or through the per-cell reads once per frame, never both, or a
   consume-on-read object reports its event to one and not the other. The
   per-cell reads are also not atomic across cells — a repaint may see one
   cell from before an edit and the next from after it. Use the
   whole-state read when a coherent snapshot matters.

   The size query is safe on a destructive object (issue #1338). A read
   that does not fit — a NULL buffer, or a cap too small for the value and
   its terminator — polls once and holds what it read on the handle, and
   the next read of the same value (the whole state, or the same cell)
   returns that held string instead of polling again. So the size query
   and the fill that follows it see one poll: a ".b" press reaches the
   fill, and a moving value (a "~scope" trace) is not re-sampled into a
   longer string. A read that fits releases the hold; a read of the other
   form drops it and polls. A hold that is never filled is returned by the
   next read of that value, however much later it comes. */

/** The whole state as one string: the value for a scalar control, or every
   cell space separated in index order for a structured one — except
   ".preset", whose whole state stays its active slot alone (cell 0, -1 for
   none) while cells 1..slots read 1 for a stored slot and 0 for an empty
   one. Empty for an object with no GUI state. snprintf style — returns the full length and
   accepts a NULL buffer as a size query. */
YSE_C_API size_t yse_phandle_get_gui_value(YsePHandle* h, char* buf, size_t cap);

/** How many cells this object's GUI state has; 1 for a scalar control, 0
   on NULL. */
YSE_C_API unsigned int yse_phandle_get_gui_value_count(YsePHandle* h);

/** One cell, and the empty string for an index at or past the count.
   Cell 0 of a scalar control is exactly yse_phandle_get_gui_value. */
YSE_C_API size_t yse_phandle_get_gui_value_at(YsePHandle* h, unsigned int index, char* buf,
                                              size_t cap);

/** Whether this object accepts its own GUI state back on inlet 0 — 1 when
   the round trip holds, 0 otherwise and on NULL.

   1 means yse_phandle_set_list(h, 0, <what get_gui_value returned>)
   restores the state that was read, and yse_phandle_set_list(h, 0,
   "set <index> <value>") writes one cell — except on a one-cell control
   whose cell is free text (".textedit"), which drops the "set" form so it
   can hold the text "set 0 hello"; there the whole-state write is the
   cell write, and the round trip still holds. That is the write half of the
   protocol, and the whole of it: there is no GUI-value setter. State goes
   into an object as an ordinary message on the control thread, so it
   passes through the object's own clamps and outlet sends and never races
   the audio thread.

   The scalar controls (".slider", ".i", ".f", ".dial", ".incdec", ".t")
   hold the round trip since their #846 migration. 0 for the objects that
   still predate the protocol — and for ".b" deliberately: its value is a
   consume-on-read press report, an event a restore could only replay. */
YSE_C_API int yse_phandle_gui_value_is_settable(YsePHandle* h);

/* ─── GUI properties ──────────────────────────────────────────────── */

/** Editor decoration — geometry, colour, anything the host wants persisted
   with the patch. Opaque to the engine and serialised under the "gui" key
   by yse_patcher_dump_json. Not live control state: that is the GUI value
   protocol above. */
YSE_C_API size_t yse_phandle_get_gui_property(YsePHandle* h, const char* key, char* buf,
                                              size_t cap);
YSE_C_API void yse_phandle_set_gui_property(YsePHandle* h, const char* key, const char* value);

/* ─── saved state ─────────────────────────────────────────────────── */

/** "Could not read the state" — the answer from yse_phandle_get_state when
   the object's contents stayed busy through every retry (issue #940), or on
   an error (reason in yse_last_error()). Not a length: the buffer is left
   empty. 0 is not the failure marker, because an object with nothing saved
   has an empty state. Try again later. */
#define YSE_PHANDLE_STATE_UNREADABLE ((size_t)-1)

/** The contents this object saves with the patch, as JSON — the "state"
   value of its yse_patcher_dump_json record: a ".coll"'s entries, a
   ".function"'s points, a ".preset"'s slots (issue #1350). Empty for an
   object that has nothing to save, and on NULL. snprintf style — returns
   the full length and accepts a NULL buffer as a size query; the contents
   can change between the query and the read, so compare the second return
   against the buffer size. YSE_PHANDLE_STATE_UNREADABLE when it could not
   be read.

   A ".preset" names the objects in its slots by storage ID here
   (yse_phandle_get_id), not by the record rank a dump uses: a host copying
   a preset remaps those IDs to its copies before yse_phandle_set_state.

   Takes the patcher's lock; host thread. */
YSE_C_API size_t yse_phandle_get_state(YsePHandle* h, char* buf, size_t cap);

/** Replace the contents this object saves with `json`, in the format
   yse_phandle_get_state returns. 1 on success; 0, with the reason in
   yse_last_error(), on NULL, malformed JSON, or a state the object cannot
   read — the object is then left as it was.

   Applied the way yse_patcher_parse_json applies it, and safe on a playing
   patch: the object is rebuilt with its current parameters, GUI properties,
   cords, ID and container; the state goes into the rebuilt object before
   the audio thread can see it; and the rebuilt object takes the old one's
   place behind the same handle, as a yse_phandle_set_params that changes
   the object's shape does. What the object picked up at run time without
   saving it (a ".number"'s value, a filter's memory, a playing file's
   position) starts over, as after a load.

   The load rules hold. Contents shared by name — a named ".coll", ".dict"
   or ".array", a "~polybuffer" set, an "~sflist" cue table — belong to the
   name, which stays bound while the object is rebuilt, so they are kept,
   not overwritten; change them with messages. A state the object does not
   save is ignored. An empty string or "null" restores nothing and changes
   nothing, and returns 1. */
YSE_C_API int yse_phandle_set_state(YsePHandle* h, const char* json);

YSE_C_API void yse_phandle_set_bang(YsePHandle* h, unsigned int inlet);
YSE_C_API void yse_phandle_set_int(YsePHandle* h, unsigned int inlet, int value);
YSE_C_API void yse_phandle_set_float(YsePHandle* h, unsigned int inlet, float value);
YSE_C_API void yse_phandle_set_list(YsePHandle* h, unsigned int inlet, const char* value);
YSE_C_API void yse_phandle_set_params(YsePHandle* h, const char* args);

YSE_C_API int yse_phandle_get_inputs(YsePHandle* h);
YSE_C_API int yse_phandle_get_outputs(YsePHandle* h);
YSE_C_API int yse_phandle_is_dsp_input(YsePHandle* h, unsigned int inlet);
YSE_C_API YseOutType yse_phandle_output_data_type(YsePHandle* h, unsigned int pin);
/** 1 when outlet `pin` is a link outlet (issue #1410), such as ~tapin's. It
   reports YSE_OUT_BUFFER but carries no samples: its cord shares a delay
   line, connects only to an inlet for which yse_phandle_accepts_link_input
   is 1, and is not a sample dependency, so a signal loop through it is
   legal. 0 otherwise, on NULL, for a pin past the outlet count, and on a
   subpatcher. */
YSE_C_API int yse_phandle_is_link_output(YsePHandle* h, unsigned int pin);
/** 1 when inlet `inlet` takes a link cord (issue #1410): the left inlet of
   ~tapout. A subpatcher's pin is resolved through its boundary, as
   yse_phandle_is_dsp_input does. 0 otherwise and on NULL. */
YSE_C_API int yse_phandle_accepts_link_input(YsePHandle* h, unsigned int inlet);
/** Storage ID of this object within its patcher — the number the object is
   written as by yse_patcher_dump_json, and the key
   yse_patcher_get_handle_from_id takes. YSE_PATCHER_ID_NONE on NULL.
   IDs are dense and are reused: deleting an object frees its number for
   the next object created, so an ID identifies an object only while that
   object is alive. An ID cached across a yse_patcher_delete_object may
   resolve to a different object, not to NULL — keep the YsePHandle* if
   you need a reference that outlives the number. */
YSE_C_API unsigned int yse_phandle_get_id(YsePHandle* h);

/** Number of edges leaving `outlet`. 0 on NULL and 0 for an outlet past the
   object's outlet count — yse_phandle_set_params can shrink that count, so an
   outlet number cached across a re-parse may name nothing; compare against
   yse_phandle_get_outputs to tell an absent outlet from an idle one. */
YSE_C_API unsigned int yse_phandle_get_connections(YsePHandle* h, unsigned int outlet);
/** ID of the object one edge leaving `outlet` arrives at.
   YSE_PATCHER_ID_NONE on NULL, on an outlet past the object's outlet
   count, or on a connection past that outlet's edge count. */
YSE_C_API unsigned int yse_phandle_get_connection_target(YsePHandle* h, unsigned int outlet,
                                                         unsigned int connection);
/** Inlet on the target object that this edge arrives at.
   YSE_PATCHER_INLET_NONE on NULL, on an outlet past the object's outlet
   count, or on a connection past that outlet's edge count. */
YSE_C_API unsigned int yse_phandle_get_connection_target_inlet(YsePHandle* h, unsigned int outlet,
                                                               unsigned int connection);

/* ─── registry metadata ──────────────────────────────────────────────
   Read-only access to the in-code documentation captured by the
   pRegistry (issue #102). Lets a binding generate its own node palette
   or documentation site without forking the registry.

   These functions are main-thread only. They are NOT RT-safe and must
   not be called from the audio callback.

   String returns point at engine-owned storage with a lifetime tied to
   the process; the cache is built lazily on the first metadata call and
   never freed. The pointers stay valid for the rest of the process and
   may be safely cached by the binding.

   The exception is yse_patcher_get_metadata_json(), which allocates a
   fresh buffer per call; the caller must release it with
   yse_free_string(). The JSON layout is identical to the snapshot
   emitted by `yse.py dump-patcher-meta` (modulo object order — both
   iterate the registry's lexicographic order).

   Lookups by an unknown type_name return 0 / "" / YSE_PCAT_UNSET /
   YSE_OUT_INVALID. NULL out-pointers in *_get_inlet_info /
   *_get_outlet_info / *_get_param_info are skipped, so callers can
   ignore fields they don't need. */

YSE_C_API int yse_patcher_get_type_count(void);
YSE_C_API const char* yse_patcher_get_type_name(int index);

YSE_C_API const char* yse_patcher_get_type_description(const char* type_name);
YSE_C_API YsePCategory yse_patcher_get_type_category(const char* type_name);
YSE_C_API int yse_patcher_get_type_is_dsp(const char* type_name);

YSE_C_API int yse_patcher_get_inlet_count(const char* type_name);
YSE_C_API void yse_patcher_get_inlet_info(const char* type_name, int idx, const char** label,
                                          const char** doc, const char** range,
                                          unsigned int* accepts_bitmask);

YSE_C_API int yse_patcher_get_outlet_count(const char* type_name);
YSE_C_API void yse_patcher_get_outlet_info(const char* type_name, int idx, const char** label,
                                           const char** doc, const char** range, YseOutType* type);

YSE_C_API int yse_patcher_get_param_count(const char* type_name);
YSE_C_API void yse_patcher_get_param_info(const char* type_name, int idx, const char** name,
                                          const char** doc, const char** default_value,
                                          const char** range);

/** 1 when parameter `idx` of `type_name` takes every remaining word of the
   argument line rather than one: `.pack 0 0 0` gives all three words to
   `elements`, `.prepend set 1` gives both to `message`. Only an object's
   last parameter can be variadic; a host checking typed arguments allows
   any number of words from there on, and flags words past the last
   parameter otherwise (`~sine 440 999` ignores `999`). 0 for an unknown
   type or index. The bulk JSON carries the same flag as "variadic". */
YSE_C_API int yse_patcher_get_param_variadic(const char* type_name, int idx);

/** 1 when outlet `idx` of `type_name` is a link outlet (issue #1410): ~tapin's.
   yse_patcher_get_outlet_info reports it as YSE_OUT_BUFFER, the cord an
   editor draws as a signal cord, but it carries no samples. It connects
   only to an inlet whose accepts mask has YSE_IN_ACCEPTS_LINK (~tapout's
   left inlet), and it is not a sample dependency: a signal loop through it
   is legal. 0 for an unknown type or index. The bulk JSON carries the same
   flag as the outlet's "link". */
YSE_C_API int yse_patcher_get_outlet_is_link(const char* type_name, int idx);

/** Returns a fresh malloc'd JSON snapshot of every registered object's
   metadata. One-stop shop for bindings that want to cache the metadata
   or regenerate their own reference at build time. The caller must
   release the buffer with yse_free_string() (declared in yse_common.h);
   returns NULL on allocation failure.

   Each object entry carries "name", "category" (the YsePCategory name
   without its YSE_PCAT_ prefix, e.g. "ROUTING"), "is_dsp",
   "requires_midi_device", "dsp_classes", "description", "inlets",
   "outlets" and "params"; each param carries "name", "default", "doc",
   "range" and "variadic" (see yse_patcher_get_param_variadic), and each
   outlet "index", "label", "doc", "range", "type" and "link" (see
   yse_patcher_get_outlet_is_link). An inlet's "accepts" names the bits of
   its accepts mask: "BUFFER", "FLOAT", "INT", "BANG", "LIST", "LINK".
   "requires_midi_device" is true for the objects that hold a MIDI device
   port; those exist only in builds with YSE_ENABLE_MIDI_DEVICE (not macOS
   or Android), so a palette built from one platform's metadata can mark
   them as non-portable. "dsp_classes"
   lists the C++ classes the object runs, fully qualified
   ("YSE::DSP::comb" for ~comb), main one first; it is empty for an object
   that runs none, such as ~dac or ~inlet. */
YSE_C_API char* yse_patcher_get_metadata_json(void);

#ifdef __cplusplus
}
#endif

#endif
