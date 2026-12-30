#pragma once
#include "pHandle.hpp"

namespace YSE {
  class sound;

  /// @cond INTERNAL
  namespace PATCHER {
    class patcherImplementation;
  }
  namespace DSP {
    class patcherInsert;
  }
  namespace SYNTH {
    class patcherVoice;
  }
  /// @endcond

  /**
   *  @brief Base class for receiving OSC-style messages from a patcher.
   *
   *  Subclass and override the ``Send`` overloads to forward patcher output
   *  to an external system (OSC client, game logic, telemetry, ...). Register
   *  the instance with ``patcher::SetOscHandler``.
   */
  class API oscHandler {
  public:
    /** @brief Called when the patcher emits a bare bang (address only). */
    virtual void Send(const std::string&) {}
    /** @brief Called when the patcher emits an integer value. */
    virtual void Send(const std::string&, int) {}
    /** @brief Called when the patcher emits a float value. */
    virtual void Send(const std::string&, float) {}
    /** @brief Called when the patcher emits a string value. */
    virtual void Send(const std::string&, const std::string&) {}
    virtual ~oscHandler() {}
  };

  /**
   *  @brief One file name a patch wants to use, as a ``pathResolver`` is
   *         asked to resolve it (issue #1255).
   *
   *  Every pointer is valid only for the duration of the ``Resolve`` call. A
   *  resolver that answers later copies what it needs first.
   */
  struct pathRequest {
    /** @brief Pass to ``patcher::ResolveReply``. Never 0. */
    unsigned int id;
    /** @brief The name exactly as the patch gave it, relative or absolute. */
    const char* name;
    /** @brief Whether the file will be read or written. */
    PATH_ACCESS access;
    /** @brief The requesting object's type, such as ``".coll"``. */
    const char* objectType;
    /** @brief The requesting object's ID in its patcher, as
     *         ``pHandle::GetID`` reports it. */
    unsigned int objectId;
  };

  /**
   *  @brief Decides where the files a patch reads and writes live (issue
   *         #1255).
   *
   *  Install one with ``patcher::SetPathResolver``. While it is installed,
   *  every file access the patch's content triggers asks it first: the
   *  ``read`` and ``write`` messages of ``.coll``, ``.textfile``, ``.qlist``,
   *  ``.mtr``, ``.seq``, ``~seq``, ``.dict.serialize``,
   *  ``.dict.deserialize`` and ``~capture``, the sound files ``~buffer``
   *  reads and writes, its file argument included, and the sound files
   *  ``~sfinfo`` reports on. Absolute names are asked about too.
   *
   *  The exchange is asynchronous. ``Resolve`` is called on the engine's
   *  background thread with the file job parked. The answer is
   *  ``patcher::ResolveReply``, from any thread, at any time: from inside
   *  ``Resolve`` (a synchronous resolver) or later (a host whose language
   *  cannot run a callback on a foreign thread). The job then resumes with
   *  the path given, or fails as a missing file does when it is refused, not
   *  answered within the timeout, or its patcher is destroyed first.
   */
  class API pathResolver {
  public:
    /** @brief Called on the engine's background thread, never the audio
     *         thread. Keep it short: other file jobs wait behind it. */
    virtual void Resolve(const pathRequest& request) = 0;
    virtual ~pathResolver() {}
  };

  /**
   *  @brief One parameter of a patch, as its ``.param`` or ``~param`` declares
   *         it (issue #1495). See ``patcher::GetParameterInfo``.
   */
  struct patcherParameter {
    /** @brief The name to set and read it by. */
    std::string name;
    /** @brief The value it starts at. */
    float defaultValue = 0.f;
    /** @brief The lowest value it takes. */
    float minimum = 0.f;
    /** @brief The highest value it takes. */
    float maximum = 1.f;
    /** @brief What the number means, such as ``"Hz"``; empty when the patch
     *         does not say. */
    std::string unit;
  };

  /**
   *  @brief Modular DSP / event graph (Max/MSP-style patcher).
   *
   *  Programmatically build a node graph, connect inlets to outlets, and
   *  optionally save/load it as JSON. A ``patcher`` can be used directly via
   *  the ``PassBang`` / ``PassData`` entry points, or wrapped into a
   *  ``YSE::sound`` via ``YSE::sound::create(patcher&, ...)`` to use it as an
   *  audio source.
   *
   *  Object type strings (``"~sine"``, ``".+"``, ``"~lp"`` etc.) are defined
   *  in ``YSE::OBJ`` — see ``patcher/pObjectList.hpp``.
   *
   *  @see YSE::pHandle
   *  @see YSE::OBJ
   */
  class API patcher {
  public:
    patcher();
    ~patcher();

    /** @brief Initialise the patcher with ``mainOutputs`` audio outputs. */
    void create(int mainOutputs);

    /**
     *  @brief Whether a sound still owns this patcher (issue #1351).
     *
     *  True from a successful ``sound::create(patcher&, ...)`` until the
     *  sound's implementation lets go of the patcher. That is later than the
     *  moment the ``sound`` is destroyed: the sound manager releases the
     *  implementation afterwards, on its own pool, and letting go of the
     *  patcher is the last thing it does with it. While this reads true,
     *  destroying the patcher only detaches it, and the manager frees the
     *  graph later. Once it reads false, no sound holds the graph any more,
     *  and destroying the patcher frees it on the calling thread.
     *
     *  False before ``create()`` and for a patcher no sound ever played. Any
     *  non-audio thread.
     */
    bool IsMounted() const;

    /**
     *  @brief Set the patcher's name (used as the prefix on the global bus).
     *
     *  Every ``gSend`` inside this patcher publishes its value to the global
     *  ``NamedBus`` under ``"patcher.<patcherName>.<dataName>"`` (issue #122). Two
     *  patchers that share the same name route their sends/receives
     *  together; patchers with distinct names stay isolated even when their
     *  inner ``dataName`` values collide.
     *
     *  Calling this after creating ``gReceive`` objects transparently
     *  re-subscribes them under the new name. If ``create()`` has not yet
     *  been called the value is stashed and applied at ``create()`` time.
     *
     *  The bus lives from ``System::init()`` to ``System::close()``. A patcher
     *  that lives longer, or is made before ``init()``, is on the bus of each
     *  session under its name, without a new call (issue #1645).
     *
     *  Default: an auto-generated identifier of the form
     *  ``"patcher_<N>"`` where ``N`` increments per process. Passing an
     *  empty name restores that auto-generated name (issue #896); before
     *  ``create()`` it drops any stashed name, so ``create()`` keeps the
     *  auto-name and ``name()`` reads back ``""`` until then.
     *
     *  A name longer than 55 characters is refused — logged, and the current
     *  name kept — so the full ``"patcher.<patcherName>.<slot>"`` address,
     *  with a slot of up to 63 characters, always fits the bus's fixed-size
     *  name on the audio-thread path (issue #921).
     */
    patcher& name(const std::string& n);

    /** @brief Current patcher name. See ``name(const std::string&)``. */
    const std::string& name() const;

    /**
     *  @brief Give up the process-wide names of this patcher's objects, for a
     *         patcher that is being closed but cannot be destroyed yet (issue
     *         #1459).
     *
     *  Sample buffers (``~buffer`` and every object that names one), buffer
     *  sets (``~polybuffer``) and cue lists (``~sflist``, ``~sfplay``) are
     *  shared by name across all patchers and the host. While a closing
     *  patcher waits for its file requests, or for a sound to let go of it,
     *  a new patch with a ``~buffer drums`` would adopt its samples. After
     *  this call it gets a new, empty ``drums``.
     *
     *  This patcher keeps what it has: it goes on sounding, and a file
     *  request still waiting or running uses the old buffers. A name that
     *  something else also holds stays taken, with its samples: another
     *  patcher that has not called this, or the host through
     *  ``DSP::sampleBufferRegistry``. The names are given up when the call
     *  returns; nothing has to render.
     *
     *  There is no way back. A buffer this patcher names afterwards is the
     *  one it knew by that name at the call, or one of its own.
     *
     *  The names ``.coll``, ``.dict``, ``.array`` and ``.value`` share follow
     *  the patcher's name instead: ``name("")`` frees those. The destructor
     *  makes this call itself when a sound still holds the graph, or a synth
     *  still plays it (``SYNTH::patcherVoice``). The voices of that synth hold
     *  the names together with this patcher, so one call frees them for all.
     *  Nothing
     *  before ``create()``. Control thread.
     */
    void ReleaseSharedNames();

    /**
     *  @brief Add an object to the patcher.
     *
     *  @param type Type identifier (see ``YSE::OBJ``).
     *  @param args Optional creation arguments, formatted as the object expects.
     *  @return Handle to the new object — owned by the patcher.
     */
    YSE::pHandle* CreateObject(const std::string& type, const std::string& args = std::string());

    /** @brief Remove an object from the patcher. */
    void DeleteObject(YSE::pHandle* obj);

    /** @brief Remove every object from the patcher. */
    void Clear();

    /** @brief Connect ``from``'s outlet to ``to``'s inlet.
     *
     *  Both handles must be objects of this patcher. A ``nullptr`` handle or
     *  one from another patcher is refused: an error is logged and the graph
     *  is left unchanged. The same holds for ``Disconnect``.
     *
     *  @return ``CR_OK`` when the cord is drawn; otherwise the reason it was
     *          refused (issue #1410), which is also logged.
     */
    YSE::CONNECT_RESULT Connect(YSE::pHandle* from, int outlet, YSE::pHandle* to, int inlet);

    /** @brief Remove the connection from ``from``'s outlet to ``to``'s inlet. */
    void Disconnect(YSE::pHandle* from, int outlet, YSE::pHandle* to, int inlet);

    /**
     *  @brief Put ``obj`` inside the subpatcher ``container`` (issue #545).
     *
     *  ``container`` must be a ``"patcher"`` object in this patcher, or
     *  ``nullptr`` to move ``obj`` back out to the top level. A subpatcher
     *  cannot be placed inside itself or inside one of its own descendants.
     *  Anything else is refused with a log and no change.
     *
     *  Containment is addressing, not storage: a nested object is still an
     *  ordinary object in this patcher's one flat graph, and this call
     *  changes no edge and no pin. It does publish a new graph, because the
     *  render reads which subpatchers an object is in to mute it (``~mute``,
     *  issue #1137). Otherwise, what it changes
     *  is what ``Connect``/``Disconnect`` mean when handed the subpatcher —
     *  inlet *N* of a subpatcher is the boundary object inside it whose index
     *  is *N*, a ``".inlet"`` for a message pin or a ``"~inlet"`` for a signal
     *  pin (issue #764) — and what ``DeleteObject`` takes with it.
     */
    void SetContainer(YSE::pHandle* obj, YSE::pHandle* container);

    /** @brief The subpatcher ``obj`` is inside, or ``nullptr`` at the top level. */
    YSE::pHandle* GetContainer(YSE::pHandle* obj);

    /**
     *  @brief How many inlets a subpatcher presents to its parent.
     *
     *  One past the highest index claimed by a boundary object among the
     *  subpatcher's contents, so a sparsely numbered boundary reports the range
     *  a parent can address rather than the number of boundary objects. 0 for a
     *  handle that is not a subpatcher.
     *
     *  Both rates count towards the one total: a subpatcher has one set of
     *  inlet pins, and a ``".inlet 0"`` beside a ``"~inlet 1"`` presents two
     *  inlets — a message pin and a signal pin — not one of each (issue #764).
     *
     *  A ``"patcher"`` object owns no pins of its own, so ``pHandle::GetInputs``
     *  answers 0 for one; this is the question to ask instead.
     */
    int SubpatcherInlets(YSE::pHandle* container);

    /** @brief How many outlets a subpatcher presents. See ``SubpatcherInlets``. */
    int SubpatcherOutlets(YSE::pHandle* container);

    /** @brief Whether ``type`` is a known object type identifier. */
    static bool IsValidObject(const char* type);

    /** @brief Serialise the current graph to JSON.
     *
     *  A name set with ``name()`` is written as an optional top-level
     *  ``"name"`` key; the auto-generated ``"patcher_<N>"`` name is not
     *  written (issue #897).
     */
    std::string DumpJSON();

    /** @brief Add the contents of a JSON dump to the current graph.
     *
     *  Loading is additive: nothing already in the patcher is removed. The
     *  loaded objects are created next to the existing ones and get the
     *  smallest storage IDs those do not hold, so the IDs in the file are not
     *  kept. To replace the patch, call ``Clear()`` first (issue #939).
     *
     *  A top-level ``"name"`` key is applied only if this patcher still has its
     *  auto-generated name, so a name the host set before loading wins. It is
     *  applied before any object is created and before ``.loadbang`` fires, and
     *  is refused (logged, auto-name kept) like any over-long ``name()``
     *  (issue #897).
     *
     *  Throws on a malformed file. A load is all-or-nothing: on a throw the
     *  patcher is left exactly as it was, with the objects the load had created
     *  removed and a name it applied taken back (issue #938).
     *
     *  @return How many saved cords did not come back (issue #1410): cords
     *          ``Connect`` refuses, such as one that closes a signal loop, and
     *          cords to an object the load could not create. Each is logged.
     *          0 before ``create``.
     */
    unsigned int ParseJSON(const std::string& content);

    /** @brief Number of objects in the patcher.
     *  @note Most useful after ``ParseJSON`` to walk the loaded graph.
     *
     *  This and the two lookups below take the patcher's lock like every edit,
     *  so they are safe against an edit on another thread (issue #937). Each
     *  call is answered on its own: an edit between two calls can change the
     *  count and the positions. Never call them from the audio callback.
     */
    unsigned int Objects();

    /** @brief Object at position ``obj`` in the list (0-indexed). */
    YSE::pHandle* GetHandleFromList(unsigned int obj);

    /** @brief Object whose ID is ``obj``. */
    YSE::pHandle* GetHandleFromID(unsigned int obj);

    /** @brief Send a bang to the named ``receive`` object. Returns false if no such receiver
     * exists.
     *
     *  While the patcher plays, this and the ``PassData`` calls queue the
     *  message for the next block. While nothing renders it (no sound or insert
     *  has it, or its sound is stopped, paused or virtual), they deliver it
     *  before they return, on the calling thread (issue #1573). */
    bool PassBang(const std::string& to);

    /** @brief Send an integer to the named ``receive`` object. */
    bool PassData(int value, const std::string& to);

    /** @brief Send a float to the named ``receive`` object. */
    bool PassData(float value, const std::string& to);

    /** @brief Send a string to the named ``receive`` object. */
    bool PassData(const std::string& value, const std::string& to);

    /**
     *  @brief How many parameters the patch declares (issue #1495).
     *
     *  A patch declares a parameter with a ``.param`` or ``~param`` object:
     *  ``.param cutoff 800 20 20000 Hz``. A host can list them and draw a
     *  control for each, for a patch it did not write. They come in the order
     *  the objects are saved, one per name, those inside subpatchers and
     *  ``~poly`` objects included.
     *
     *  This and the three calls after it answer from ``create()`` on, whether or
     *  not a sound or an insert plays the patch, and take the patcher's lock:
     *  any thread but the audio callback.
     */
    unsigned int Parameters();

    /** @brief Parameter @p index of ``Parameters()``. False, with @p info
     *         untouched, past the last. */
    bool GetParameterInfo(unsigned int index, patcherParameter& info);

    /**
     *  @brief Set a parameter by name. A value outside its range is clamped.
     *
     *  The patcher keeps the value and the patch gets it at the start of the
     *  next block it renders. Set more than once before that, only the last
     *  value goes out. ``PassData`` to the same name does the same. A patcher
     *  that has synth voices but that nothing renders itself sends the value
     *  before the call returns, on the calling thread.
     *
     *  Loading a patch starts every parameter at its default. The value is not
     *  saved with the patch, and an edit that keeps the parameter keeps it.
     *
     *  @return False when the patch declares no parameter called @p name, or
     *          @p value is not a finite number.
     */
    bool SetParameter(const std::string& name, float value);

    /** @brief The current value of a parameter, set by the host or by the patch
     *         itself. False, with @p value untouched, when the patch declares no
     *         parameter called @p name. */
    bool GetParameter(const std::string& name, float& value);

    /**
     *  @brief Install an OSC handler for outgoing messages; ``nullptr`` clears it.
     *
     *  The handler receives every message a ``PassBang`` / ``PassData`` — the
     *  host's own calls, or a ``.s`` inside the patch — addresses to a name no
     *  ``.r`` in this patcher answers, and it makes those calls return true.
     *  It is called synchronously on the thread that emitted the message: the
     *  host's own, or an engine worker such as the timer thread behind a
     *  millisecond ``.metro``. Never the audio callback: a send made while
     *  rendering is queued, and the engine's background thread calls the
     *  handler with it shortly after the block, in order (issue #1353). A
     *  render-path message that does not fit the queue is dropped and logged.
     *
     *  Returns once no other thread is still inside the handler it replaced,
     *  so that handler may be destroyed afterwards (issue #907). The patcher
     *  does not own the handler. Called before ``create()``, the handler is
     *  kept and installed at ``create()`` time.
     */
    void SetOscHandler(oscHandler* handle);

    /**
     *  @brief Install a path resolver for this patcher's file access;
     *         ``nullptr`` removes it (issue #1255).
     *
     *  See ``pathResolver``. A request not answered within @p timeoutMs
     *  milliseconds fails, 0 meaning ``DEFAULT_RESOLVE_TIMEOUT_MS``. The
     *  timeout is checked while the patcher renders, which is also when a
     *  failure is delivered. Without a resolver a relative name is resolved
     *  the way it always was.
     *
     *  Returns once no thread is still inside the resolver it replaced, so
     *  that resolver may be destroyed afterwards. A request it was already
     *  asked about can still be answered with ``ResolveReply``. The patcher
     *  does not own the resolver. Called before ``create()``, the resolver is
     *  kept and installed at ``create()`` time. Never call from inside
     *  ``Resolve``'s own patcher's audio callback: it may wait.
     */
    void SetPathResolver(pathResolver* resolver, unsigned int timeoutMs = 0);

    /**
     *  @brief Answer the request @p requestId with the path to use, or
     *         refuse it with ``nullptr`` (issue #1255).
     *
     *  Any thread, including from inside ``pathResolver::Resolve``. The path
     *  is used exactly as given: an absolute path is what a resolver is
     *  expected to answer. An empty path, or one of 512 bytes or more, also
     *  refuses the request. Returns false when no patcher is waiting on
     *  @p requestId: it was answered already, it timed out, or its patcher
     *  is gone.
     */
    static bool ResolveReply(unsigned int requestId, const char* path);

    /**
     *  @brief How many of this patcher's file requests are not finished yet
     *         (issue #1371).
     *
     *  Counts the requests waiting for the engine's background thread,
     *  running on it, or waiting for the path resolver's answer, and those
     *  waiting for an earlier request of the patcher to finish first (issue
     *  #1376). A finished request that only waits for a render to reach
     *  its object is not counted. 0 before ``create()`` and for a patch with
     *  no object that reads or writes files.
     *
     *  A request made while a resolver is installed must be answered by it:
     *  removing the resolver before the engine has asked fails the request,
     *  and destroying the patcher fails every request still waiting. A host
     *  that wants a request the user just triggered (a ``write`` before the
     *  patch closes) to land keeps its resolver installed and answering
     *  until this reads 0, then destroys the patcher. A request waiting for
     *  an answer counts until it is answered, or until its timeout is
     *  checked, which only happens while the patcher renders, so bound that
     *  wait. Any non-audio thread.
     *
     *  A finished request keeps its place among the patcher's four until a
     *  render delivers it (issue #1374), so this is not the room the next
     *  request has. Messages that find no room and wait in their object
     *  (``~buffer``, ``~polybuffer``, ``~waveform``, ``~sfplay``,
     *  ``~sflist``, ``~playlist``; issue #1377) are not counted here
     *  either.
     */
    unsigned int FileRequestsInFlight() const;

    /**
     *  @brief How many of this patcher's file requests were lost (issue
     *         #1374): refused because all four places were taken, a path was
     *         empty or too long, or the data was too large, and messages
     *         that found their object's own queue of 64 full as well. A lost
     *         message is also logged (issue #1377).
     *         Counts from the patcher's first file-capable object; 0 before
     *         ``create()`` and for a patch with no such object. Any thread.
     */
    unsigned long long FileRequestsDropped() const;

    /** @brief The timeout ``SetPathResolver`` applies when given 0. */
    static constexpr unsigned int DEFAULT_RESOLVE_TIMEOUT_MS = 5000;

  private:
    PATCHER::patcherImplementation* pimpl;
    // Name stashed when name() is called before create(). Empty otherwise —
    // the impl's auto-generated default is the source of truth once create()
    // has run.
    std::string pendingName;
    // Handler stashed when SetOscHandler() is called before create().
    oscHandler* pendingHandler = nullptr;
    // Resolver and timeout stashed when SetPathResolver() is called before
    // create().
    pathResolver* pendingResolver = nullptr;
    unsigned int pendingResolveTimeoutMs = 0;
    // DSP::patcherInsert objects built on this patcher before create(), which
    // hands the count to the graph it builds (issue #1409).
    unsigned int pendingInserts = 0;
    friend class YSE::sound;
    // The insert adapter reaches through to pimpl to render the graph in place
    // (issue #167).
    friend class YSE::DSP::patcherInsert;
    // Takes what the patcher shares with the voices made from it (issue #1479).
    friend class YSE::SYNTH::patcherVoice;
  };

} // namespace YSE