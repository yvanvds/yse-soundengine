/*
  ==============================================================================

    system.hpp
    Created: 27 Jan 2014 7:14:31pm
    Author:  yvan

  ==============================================================================
*/

#ifndef SYSTEM_H_INCLUDED
#define SYSTEM_H_INCLUDED

#include "headers/types.hpp"
#include "headers/enums.hpp"
#include "utils/vector.hpp"
#include "classes.hpp"
#include <atomic>
#include <string>

namespace YSE {
  const std::string VERSION = "3.4.0";

  /** @brief Signature of a user-supplied sound-occlusion callback.
   *
   *  Given the source and listener positions, return the occlusion amount in
   *  the range [0.0, 1.0]: 0 means no obstruction (full volume), 1 means fully
   *  occluded (silent). The engine applies it as a gain duck
   *  (``finalGain *= 1 - occlusion``). Typical implementations raycast through
   *  game-world geometry. See ``system::occlusionCallback`` for the threading
   *  contract — this runs on the control thread, not the audio callback.
   */
  typedef float (*occlusionFunc)(const Pos& source, const Pos& listener);

  /**
   *  @brief Engine lifecycle, audio device control, and global effect settings.
   *
   *  ``system`` is the top-level entry point for libYSE. Construct nothing
   *  directly — access the singleton through the ``System()`` free function.
   *  The typical lifecycle is:
   *
   *  1. ``System().init()`` once at startup.
   *  2. ``System().update()`` every frame.
   *  3. ``System().close()`` once at shutdown.
   *
   *  Between init and close, the engine manages an audio device, runs the
   *  DSP graph, and dispatches messages to playing sounds.
   *
   *  @see YSE::System
   *  @see YSE::listener
   */
  class API system {
  public:
    system();

    /** @brief Initialise the engine and open the default audio device.
     *
     *  @note **Threading.** This call runs on and *defines* the engine's
     *        control thread. Call ``update()`` and ``close()`` from the same
     *        thread. The control-thread identity is captured here and never
     *        re-derived, so driving ``init()`` and ``update()`` from different
     *        threads silently loses the named-bus inline fast path — see the
     *        ``update()`` threading note (issue #290).
     *  @return ``true`` when a stream on the default output device is running,
     *          ``false`` if no device could be opened: the audio backend
     *          failed to start, there is no default output device, or the
     *          device refused to open or start the stream. The reason is
     *          logged. A failed call tears down everything it set up, so the
     *          engine is left closed; call ``init()`` again, or
     *          ``initOffline()`` to run without a device (issue #973).
     */
    bool init();

    /** @brief Initialise the engine without opening an audio device.
     *
     *  For benchmarks, automated tests, and headless tooling that need a
     *  fully-configured engine but no PortAudio stream — same channel
     *  tree, same DSP graph, no audio thread. Once initialised this way,
     *  drive the engine via ``System().renderOffline(blocks)`` rather
     *  than the audio callback.
     *
     *  The session runs at the rate set with ``requestSampleRate()``, or at
     *  48000 Hz when no rate is requested — whatever rate an earlier session
     *  in the process ran at (issue #1033).
     *
     *  @return ``true`` on success.
     */
    bool initOffline();

    /** @brief Render N audio blocks synchronously on the calling thread.
     *
     *  Runs the same callback body the audio thread executes in
     *  production — manager update, channel-tree DSP, channel mixing,
     *  reverb — for ``blocks`` × ``STANDARD_BUFFERSIZE`` samples worth of
     *  output, which is discarded.
     *
     *  A sound, channel or synth that is created before ``update()`` starts in
     *  the next block, however long it takes to load: this waits for it, which
     *  a device session does not (issue #1680). What a synth or a streamed
     *  sound reads from the disk is waited for as well, also after a jump
     *  (issue #1683), and so is what a patcher asks of the background thread:
     *  the files, buffers and texts that it reads, and the new copies for a
     *  synth after an edit (issue #1684). So none of it depends on how fast
     *  the machine is.
     *
     *  A path resolver and the handler of what a patcher sends can run on that
     *  background thread. They must not wait for the thread that calls this.
     *  An answer that a path resolver gives later is not waited for.
     *
     *  Sounds that share a ``DSP::sampleBuffer`` take turns, so that what one
     *  writes there is heard by the others in the same block in every render
     *  (issue #1686). They do not render in parallel with each other. The same
     *  goes for sounds whose patchers have the same name and share a
     *  ``.value``, ``.coll``, ``.dict`` or ``.array`` (issue #1689). What
     *  several patchers send with ``.s`` in a block arrives in the same order
     *  in every render; they need no turns for it (issue #1690). Nor do they
     *  when they set the tempo of one clock: the same one wins in every render
     *  (issue #1694). A ``~sfplay`` plays what another patcher changes in its
     *  ``~sflist`` from the next block on (issue #1695).
     *
     *  Time goes by the samples that are rendered: a sound or listener that
     *  moves between two ``update()`` calls took as long as the blocks between
     *  them last. So the doppler shift is that of a device session (issue
     *  #1681). The same goes for the milliseconds of ``.metro``, ``.clocker``,
     *  ``.timer`` and ``.borax`` in a patcher (issue #1685). Such a ``.metro``
     *  ticks in this call, after the block in which its time came, and nowhere
     *  else in an offline session.
     *
     *  Denormal numbers are flushed to zero while a block renders, as on the
     *  audio thread. The calling thread has its own floating-point mode back
     *  when this returns (issue #1744).
     *
     *  Use only after ``initOffline()``;
     *  driving this concurrently with a live audio thread would race the
     *  manager-update path.
     *
     *  ``resume()`` cannot put such a thread there behind your back (issue
     *  #719), but ``openDevice()`` deliberately can — after a successful
     *  ``openDevice()`` on an offline session, stop driving this.
     */
    void renderOffline(int blocks);

    /** @brief Pump engine state.
     *
     *  Call once per frame from the main thread. Drives message delivery,
     *  sound state transitions, virtualisation decisions, and listener
     *  velocity calculations.
     *
     *  @note **Threading.** ``update()`` must be called from the same thread
     *        that called ``init()`` — the engine's single control thread. That
     *        identity is frozen when the engine initialises (not re-derived per
     *        tick) and decides who may dispatch control-rate (``T_GUI``)
     *        named-bus publishes inline; a publish from any other thread is
     *        instead deferred to the next ``update()`` tick to keep the
     *        per-object message queues single-producer (issue #193). Driving
     *        ``init()`` and ``update()`` from *different* threads is
     *        unsupported: it stays functionally correct — every publish simply
     *        takes the deferred path and is dispatched on whichever thread runs
     *        ``update()`` — but permanently forfeits the inline fast path,
     *        because the control thread is captured at ``init()`` rather than
     *        followed from ``update()`` (issue #290).
     */
    void update();

    /** @brief Shut down the engine and release the audio device. */
    void close();

    /** @brief Pause audio output. The engine keeps running but the device is silent.
     *
     *  ``pause()`` closes the audio stream, so the audio tick stops draining the
     *  lock-free control-to-audio inboxes (per-object message queues and the
     *  managers' ``toLoadInbox``es). Interface setters and object creation called
     *  while paused keep enqueuing onto those queues; the messages are held and
     *  delivered in order on ``resume()``, not dropped. This is intentional — the
     *  queues carry ordered discrete commands (play/stop, position, load-handoff
     *  pointers), so silently dropping them would corrupt state, unlike the
     *  latest-value-wins parameter queues (NamedBus, patcher) which do cap.
     *
     *  The consequence is unbounded memory growth if an app pushes a very large
     *  number of setter/creation calls while paused: ``lfQueue`` allocates
     *  doubling-size blocks on demand and never frees them, so the peak retained
     *  capacity persists for the queue's lifetime even after the backlog drains.
     *  All allocation happens producer-side on the control thread, so this never
     *  violates audio-thread real-time discipline. Applications that drive a heavy
     *  control-rate workload should keep the engine running (leave the device open)
     *  rather than pausing, or simply avoid issuing large batches of setters while
     *  paused. See issue #289.
     */
    void pause();

    /** @brief Resume audio output after ``pause()``.
     *
     *  Restarts the device *this session already had*; it is not a request for
     *  one. On a session started with ``initOffline()`` — and on a closed
     *  engine — there is no device to resume, so the call is a no-op with a
     *  debug log line rather than an open of whatever the platform default
     *  happens to be (issue #719). Use ``openDevice()`` to give an offline
     *  session a device deliberately.
     *
     *  After ``openDevice()``, the device restarted is that device, looked up
     *  again by name and host API, with the channel count and buffer size it
     *  was opened with. When it cannot be reopened nothing is opened and a
     *  warning is logged; ``resume()`` never moves the session to another
     *  device (issue #1027). A session that never called ``openDevice()`` runs
     *  on the default device and reopens the current default.
     */
    void resume();

    /** @brief Consecutive ``update()`` ticks during which the audio device
     *         delivered no callback.
     *
     *  Reset to 0 by the first ``update()`` that sees a callback, so 0 means
     *  "audio is flowing right now" and any non-zero value means it is not.
     *
     *  Non-zero does not by itself mean something is wrong: a stream that has
     *  just been started (``init()``, ``resume()``, ``openDevice()``) is not
     *  delivering callbacks yet either — the backend's start call returns
     *  before the device runs, typically for tens of milliseconds. Reading this
     *  in a loop until it returns 0 is the way to wait for a device to come up;
     *  a value that keeps climbing is a starved audio thread or a disconnected
     *  device. ``autoReconnect`` distinguishes the two itself and does not act
     *  on this counter.
     */
    int missedCallbacks();

    /** @brief How often a sampled note fell silent since ``init()``, because its
     *         sound was not there in time.
     *
     *  A sampler reads the samples of an instrument that is larger than its
     *  memory budget from the disk while they play. When the disk is too slow a
     *  layer of a note fades out, and comes back when there is data; the count
     *  goes up by one for each fade, over all instruments. It also does when more
     *  than 512 layers play from the disk at once, or a file cannot be read any
     *  more: such a layer stays silent to its end. The log names the file, at
     *  most once per second. A host can warn when the count rises. A larger
     *  budget helps (``SYNTH::samplerInstrument::load``).
     *
     *  Nothing drops out during ``renderOffline()``, unless a file cannot be read.
     *  Any thread.
     */
    unsigned int sampleDropouts();

    /** @brief Access the global reverb.
     *
     *  Disabled by default. When enabled, it acts as the fallback reverb at
     *  any position not covered by a positioned ``reverb`` zone. Partially
     *  rolled-off reverb zones are mixed against the global reverb.
     */
    reverb& getGlobalReverb();

    /** @brief All audio output devices visible to the engine.
     *
     *  @note Only available when libYSE is linked as a static library. When
     *        linked dynamically, use ``getNumDevices`` / ``getDevice`` instead
     *        to avoid leaking the standard-library ``std::vector`` across the
     *        ABI boundary.
     */
    const std::vector<device>& getDevices();

    /** @brief Number of audio output devices available. */
    unsigned int getNumDevices();

    /** @brief Audio device at index ``nr``.
     *  @throws std::out_of_range if ``nr >= getNumDevices()``. Note that an
     *          empty device list (offline or headless session) makes index 0
     *          out of range.
     */
    const device& getDevice(unsigned int nr);

    /** @brief Enumerate the audio devices without opening a stream.
     *
     *  ``init()`` enumerates the devices as a side effect of opening the
     *  default one, and ``initOffline()`` enumerates none, so this is how a
     *  host lists them, or resolves a stored device, before opening anything
     *  (issue #1026). Valid with no session at all, on an ``initOffline()``
     *  session, and on a running device session.
     *
     *  On desktop it starts the audio backend (PortAudio) if it is not running
     *  yet, without opening a stream. After that, ``openDevice()`` also works
     *  on an ``initOffline()`` session in a process that never called
     *  ``init()``. With no stream open, the backend is restarted so the list
     *  includes devices plugged in or removed since it started. A stream that
     *  is open is never touched; in that case the list is re-read from the
     *  backend's enumeration as it stands, which on PortAudio does not see
     *  hot-plugged devices until the device is closed.
     *
     *  The refresh replaces the list: device references and ``deviceSetup``
     *  objects built from the old list are invalid afterwards, and a device's
     *  index may now name a different device. Resolve by name and host
     *  (``device::getName()`` / ``getTypeName()``), then build the setup.
     *
     *  Control thread only, not concurrently with other ``system`` calls.
     *  On bare headless Linux runners, starting PortAudio can hang (the reason
     *  ``initOffline()`` does not start it), so headless tools should not call
     *  this.
     *
     *  @return ``true`` when the backend was reached and the list is current
     *          (it may still be empty). ``false`` when the backend could not
     *          start: the list is then empty and the reason is logged.
     */
    bool refreshDevices();

    /** @brief Open an audio device.
     *
     *  Allowed on a session started with ``initOffline()``, and a successful
     *  call promotes it to a session with a device: ``pause()`` / ``resume()``
     *  work on it from then on, and ``renderOffline()`` no longer does — a live
     *  audio callback thread is now driving the same manager updates (issue
     *  #719). Unlike ``resume()``, this call names the device it wants, so it
     *  is taken at its word.
     *
     *  On desktop the promotion needs the audio backend to be running:
     *  ``initOffline()`` does not start PortAudio, and ``openDevice()`` does
     *  not start it on demand. Call ``refreshDevices()`` first, which starts
     *  it and enumerates the devices to pick from (issue #1026). Without it,
     *  a process that has only ever run offline sessions has an empty device
     *  list and this returns ``false`` with a log line (issue #972).
     *
     *  The stream opens at the session's sample rate, which is locked for the
     *  whole session and need not be the device's default rate (an offline
     *  session runs at the requested rate, or 48 kHz). A device that refuses
     *  that rate is reported with a log line and nothing opens; choose the rate
     *  with ``requestSampleRate()`` before ``init()`` / ``initOffline()``.
     *
     *  The stream opens with the outputs the layout uses, never more than the
     *  device has (issue #1214): ``CT_MONO`` to ``CT_71`` take their own
     *  speaker count, ``CT_AUTO`` takes every output when the count has a
     *  layout of its own (1, 2, 4, 6, 7 or 8) and two otherwise, and
     *  ``CT_CUSTOM`` takes every output the device has. A device's output
     *  count can be a plugin ceiling rather than a set of speakers — ALSA's
     *  ``default`` and ``pipewire`` PCMs report 128 on a PipeWire desktop — so
     *  pass ``CT_CUSTOM`` only to address all of them.
     *
     *  @param object Device + host + sample-rate configuration.
     *  @param conf   Speaker layout. ``CT_AUTO`` picks stereo when possible.
     *  @return ``true`` when the backend opened a stream for ``object``.
     *          ``false`` when it refused the setup — no output device, an
     *          output ID no host API resolves, a stream open error (a refused
     *          session rate included), or a backend that was never started —
     *          in which case the reason is logged, the
     *          running stream and the mixer layout are left alone, and the
     *          session is not promoted (issue #900).
     */
    bool openDevice(const deviceSetup& object, CHANNEL_TYPE conf = CT_AUTO);

    /** @brief Set the speaker layout without opening an audio device.
     *
     *  ``openDevice()`` derives the layout from the device it actually opened,
     *  which leaves a session with no device — ``initOffline()``, headless CI,
     *  ``renderOffline()`` benchmarks — stuck on the stereo layout
     *  ``initOffline()`` / ``init()`` install. This is the entry point for
     *  those: it configures the mixer directly and claims nothing about a
     *  device (issue #668).
     *
     *  Call it after ``init()`` / ``initOffline()`` — initialisation installs
     *  the default stereo layout itself, so an earlier call is overwritten.
     *  This call makes the buffers that the new layout needs, and the next audio
     *  callback (or ``renderOffline()`` block) switches to them.
     *
     *  On a session that *does* have a device open, this configures the mixer
     *  for a channel count the running stream may not have — that is the
     *  caller's business here, and the reason ``openDevice()`` keeps its own
     *  device-driven path rather than routing through this.
     *
     *  @param conf    Speaker layout. ``CT_AUTO`` derives one from @p outputs;
     *                 ``CT_CUSTOM`` allocates @p outputs speakers and leaves
     *                 their positions to be set afterwards.
     *  @param outputs Number of output channels. Must be at least 1 — a
     *                 zero-output layout silences the engine on the next
     *                 callback, so it is refused with a log line.
     */
    system& setChannelConfiguration(CHANNEL_TYPE conf, int outputs);

    /** @brief Close the currently open audio device. */
    void closeCurrentDevice();

    /** @brief Name of the platform default audio device. */
    const std::string& getDefaultDevice();

    /** @brief Name of the platform default audio host (e.g. WASAPI, ALSA). */
    const std::string& getDefaultHost();

    /** @brief Name of the device whose output stream is open right now, empty
     *         when none is.
     *
     *  Together with ``getActiveHost()`` this tells a host which device it is
     *  actually playing on — after ``autoReconnect`` fell back to the default
     *  device, say (issue #1027). Compare against ``device::getName()`` /
     *  ``getTypeName()``. Control thread only.
     */
    const std::string& getActiveDevice();

    /** @brief Host API (e.g. WASAPI, ALSA) of the device whose output stream is
     *         open right now, empty when none is. Control thread only. */
    const std::string& getActiveHost();

#if YSE_ENABLE_MIDI_DEVICE
    /** @brief Number of MIDI input devices available.
     *
     *  Present only when libyse was built with ``YSE_ENABLE_MIDI_DEVICE=ON``
     *  (default on Windows/Linux). When the option is OFF the function is
     *  not declared at all — gate consumer code on ``#if YSE_ENABLE_MIDI_DEVICE``.
     */
    unsigned int getNumMidiInDevices();

    /** @brief Number of MIDI output devices available. */
    unsigned int getNumMidiOutDevices();

    /** @brief Name of the MIDI input device with the given ID.
     *
     *  Empty when there is no such device — an ID at or past
     *  ``getNumMidiInDevices()``, or any ID at all on a host where the MIDI
     *  backend failed to come up (issue #585).
     */
    const std::string getMidiInDeviceName(unsigned int ID);

    /** @brief Name of the MIDI output device with the given ID.
     *
     *  Empty when there is no such device, on the same terms as
     *  ``getMidiInDeviceName``.
     */
    const std::string getMidiOutDeviceName(unsigned int ID);
#endif

    /** @brief Install a sound-occlusion callback.
     *
     *  The engine calls the function for every occlusion-enabled sound to
     *  compute how much it should be attenuated by world geometry. The returned
     *  factor is applied as a gain duck (``finalGain *= 1 - occlusion``).
     *  Typical implementations issue a raycast through the game physics engine.
     *  Pass ``nullptr`` to disable.
     *
     *  @note **Threading.** The callback runs on the thread that calls
     *        ``System().update()`` (the application/control thread), once per
     *        occlusion-enabled sound per update tick — never on the audio
     *        callback thread. The result is delivered to the audio thread over
     *        the lock-free sound message queue. This means a raycast that takes
     *        locks or allocates cannot stall the audio callback (issue #209),
     *        but it also means the callback must not block ``update()`` for
     *        long.
     *
     *  @see occlusionFunc
     */
    system& occlusionCallback(float (*func)(const YSE::Pos&, const YSE::Pos&));

    /** @brief Current occlusion callback, or ``nullptr`` if none installed. */
    occlusionFunc occlusionCallback();

    /** @brief Route a channel through the built-in under-water effect.
     *
     *  Since issue #327 the underwater treatment is an ordinary insert module
     *  (``DSP::MODULES::underWater``); this call places the engine's default
     *  instance at the head of @p target's insert chain through the normal
     *  ``channel::setDSP`` path. It therefore occupies the channel's
     *  insert slot: a later ``setDSP`` on the same channel replaces it, and
     *  vice versa. Only one channel carries the stock effect at a time —
     *  calling this again with a different channel moves it. To combine the
     *  effect with other inserts, or to drive it from your own control logic,
     *  instantiate your own ``DSP::MODULES::underWater`` instead.
     */
    system& underWaterFX(const channel& target);

    /** @brief Set the listener's depth below the water surface.
     *
     *  The default spatial driver of the underwater module: evaluate it at
     *  control rate on your update thread and the value is delivered to the
     *  audio thread as an ordinary wait-free parameter write.
     *
     *  @param value Depth below the surface in world distance units. Zero or
     *               less disables the effect entirely; the low-passed,
     *               position-neutral treatment fades in above 1 and is fully
     *               position-neutral from 5 down. Any positive depth also
     *               enables the built-in underwater reverb zone at the
     *               listener's position.
     */
    system& setUnderWaterDepth(float value);

    /** @brief Set the maximum number of concurrently audible sounds.
     *
     *  When this limit is exceeded, the engine virtualises the least
     *  significant sounds (typically furthest from the listener) instead of
     *  rendering them, freeing CPU for the audible ones.
     */
    system& maxSounds(int value);

    /** @brief Current ``maxSounds`` limit. */
    int maxSounds();

    /** @brief Enable or disable the built-in audio test signal.
     *
     *  Outputs a steady tone through the audio device for verifying the
     *  output chain.
     */
    system& AudioTest(bool on);

    /** @brief Configure automatic device reconnection.
     *
     *  The watchdog runs on ``update()``: when the device has delivered no
     *  audio callback for ``delay`` milliseconds it closes and re-opens the
     *  output stream on the device the session had, the same way ``resume()``
     *  does. Same as the four-argument overload with ``fallbackToDefault``
     *  false and no attempt limit.
     *
     *  @param on    When ``true``, the engine attempts to re-open the audio
     *               device after a disconnection (e.g. headphones unplugged).
     *  @param delay Milliseconds of silence before a reconnection attempt, and
     *               the interval between further attempts while the device
     *               stays unavailable. Negative values are clamped to 0.
     */
    system& autoReconnect(bool on, int delay);

    /** @brief Configure automatic device reconnection, with a fallback policy
     *         and an attempt limit.
     *
     *  The watchdog runs on ``update()``: when the device has delivered no
     *  audio callback for ``delay`` milliseconds it closes the output stream
     *  and opens it again on the device this session had (issue #1027). That
     *  is the device of the last successful ``openDevice()``, looked up again
     *  by name and host API (indices shift when devices are re-enumerated),
     *  with the output channels and buffer size it was opened with; a session
     *  that never called ``openDevice()`` runs on the default output device,
     *  and reopens whatever the default device is at that moment.
     *
     *  When the session's device cannot be reopened, nothing is opened and the
     *  watchdog tries again ``delay`` milliseconds later — unless
     *  ``fallbackToDefault`` is set, in which case the default output device
     *  is opened instead, and the speaker layout is narrowed if the default
     *  device has fewer outputs than the layout. The session does not move
     *  back by itself when its own device returns.
     *
     *  On PortAudio the lookup uses the backend's device enumeration as it
     *  stands. A device that was unplugged and plugged back in may only be
     *  found after ``refreshDevices()``, which a host can call while the
     *  watchdog has no stream open (``reconnectState()`` reads
     *  ``RS_RECONNECTING``).
     *
     *  ``reconnectState()``, ``reconnectCount()``, ``getActiveDevice()`` and
     *  ``getActiveHost()`` tell the host what happened.
     *
     *  A stream that has just been started is not stalled — the backend's
     *  start call returns before the device delivers its first callback — so a
     *  stream that has yet to deliver is given a start-up grace period of half
     *  a second regardless of ``delay``. Without it, a small ``delay`` would
     *  tear down a perfectly healthy device that was still coming up, and the
     *  replacement stream would be torn down for the same reason (issue #681).
     *
     *  On a session with no device — ``initOffline()``, headless CI — the
     *  watchdog reaches the device through ``resume()`` like any other caller,
     *  and ``resume()`` refuses there, so enabling it costs a pair of no-ops
     *  per interval and can never graft a device onto such a session (issue
     *  #719).
     *
     *  Calling this resets ``reconnectState()`` to ``RS_NONE`` and re-arms a
     *  watchdog that gave up.
     *
     *  @param on    When ``true``, the engine attempts to re-open the audio
     *               device after a disconnection (e.g. headphones unplugged).
     *  @param delay Milliseconds of silence before a reconnection attempt, and
     *               the interval between further attempts while the device
     *               stays unavailable. Negative values are clamped to 0.
     *  @param fallbackToDefault Open the default output device when the
     *               session's own device cannot be reopened. Off by default:
     *               an audio application usually wants to know rather than be
     *               moved to the built-in output.
     *  @param maxAttempts Consecutive failed attempts after which the watchdog
     *               stops trying and ``reconnectState()`` reads ``RS_FAILED``,
     *               so a machine with no audio hardware does not retry
     *               forever. 0 or less means no limit.
     *
     *  @note Up to and including v2.4.0 the delay was compared against a
     *        count of ``update()`` calls rather than milliseconds, so the same
     *        number meant a different wait on every host depending on how often
     *        it called ``update()``. It is now the documented millisecond
     *        value: existing callers passing a tick count get a shorter wall
     *        clock wait than before on a host polling slower than 1 kHz.
     */
    system& autoReconnect(bool on, int delay, bool fallbackToDefault, int maxAttempts = 0);

    /** @brief What the reconnection watchdog last did (issue #1027).
     *
     *  ``RS_NONE`` until the watchdog acts; it goes back to ``RS_NONE`` on
     *  ``init()``, a successful ``openDevice()`` and every ``autoReconnect()``
     *  call. Safe to read from any thread.
     */
    RECONNECT_STATE reconnectState();

    /** @brief Number of reconnection attempts the watchdog has made this
     *         session, successful or not. Lets a host notice a reconnect it
     *         did not see happen. Reset by ``init()``. Safe to read from any
     *         thread. */
    unsigned int reconnectCount();

    /** @brief Audio callback wall-clock load as a fraction of the buffer period.
     *
     *  Measured by YSE: timestamps taken at the entry/exit of each backend
     *  callback (PortAudio's ``paCallback`` or Oboe's ``onAudioReady``) and
     *  divided by the buffer's audio time. EMA-smoothed with a ~1 s time
     *  constant. Returns 0 when no device is open.
     *
     *  This is a **dropout-risk** indicator: 1.0 means the callback is taking
     *  as long as the buffer it produces, i.e. the next buffer will arrive
     *  late.
     *
     *  Distinct from the cost of ``update()`` on the main thread. Timed
     *  ourselves (rather than reading ``Pa_GetStreamCpuLoad``) so the Oboe /
     *  Android backend can report a comparable number — that API doesn't
     *  exist there.
     */
    float cpuLoad();

    /** @brief Request the audio sample rate for the next engine session.
     *
     *  The sample rate is an application setting, fixed per session: call
     *  this before ``init()`` (or ``initOffline()``) and the engine asks the
     *  audio backend to open the device at ``rate`` Hz — threaded through to
     *  ``Pa_OpenStream`` on desktop and the Oboe stream builder on Android.
     *  The device may refuse or negotiate a different rate; the *negotiated*
     *  result stays authoritative and is reported by ``getSampleRate()``. A
     *  refused request is a log line plus the negotiated fallback, never an
     *  error. Offline / headless sessions have no device to negotiate with
     *  and run exactly at the requested rate.
     *
     *  Pass 0 to clear the request; the backend then opens at the device
     *  default, and an offline session runs at 48000 Hz, whatever rate an
     *  earlier session in the process ran at (issue #1033).
     *
     *  Changing the rate of a running session means ``close()`` followed by
     *  ``init()`` — calling this mid-session only stores the request for the
     *  next session. The request survives ``close()``, so a host can set it
     *  once for repeated init/close cycles. (issue #646)
     */
    system& requestSampleRate(unsigned int rate);

    /** @brief Currently requested sample rate in Hz, or 0 when none is set. */
    unsigned int requestSampleRate();

    /** @brief Set how many worker threads help the audio thread render.
     *
     *  The mix is rendered as a task graph that the audio callback thread
     *  works through together with ``count`` render workers (issue #861).
     *
     *  - ``-1`` (default, and any negative value): auto — the number of
     *    physical cores minus one (the audio thread renders too, and the host
     *    keeps a core), capped at 8. Only cores the process may run on
     *    count, and on a hybrid CPU the workers are placed on performance
     *    cores first (issue #862).
     *  - ``0``: serial — the audio thread renders everything, no workers
     *    are started. Use on constrained hardware.
     *  - ``n > 0``: exactly ``n`` workers (at most 64).
     *
     *  Whatever the count, nobody is woken for a block estimated to cost less
     *  than waking a worker: in real-time rendering the audio thread renders
     *  such a block alone, so small scenes do not pay for idle workers. The
     *  setting decides only which thread renders each part of the mix, never
     *  how it is summed.
     *
     *  Call before ``init()`` / ``initOffline()``. On an offline session (or
     *  with no session) the change applies at once; during a device session
     *  it is stored and applied by the next ``init()``, since the live
     *  callback may be rendering. The setting survives ``close()``.
     */
    system& renderThreads(int count);

    /** @brief The render thread setting last requested: -1 for auto. */
    int renderThreads();

    /** @brief The number of render workers currently running (auto resolved;
     *  a request deferred to the next session is not reflected yet). */
    int activeRenderThreads();

    /** @brief Engine session sample rate in Hz.
     *
     *  The rate the engine locked to when ``init()`` / ``initOffline()`` ran.
     *  Stays constant across the entire session, including pause / resume
     *  cycles where ``getActiveSampleRate()`` transiently drops to 0. Returns
     *  0 before the lock is established (pre-init).
     *
     *  Use this when scheduling sample-count-driven work that must outlive a
     *  pause; use ``getActiveSampleRate()`` for live device-state UI.
     */
    double getSampleRate();

    /// @name Active device readouts
    /// Live state of the currently open audio device. Each returns 0 when no
    /// device is open (pre-init, after ``close()``, or under ``initOffline()``).
    /// Host applications use these to render device-info UI without having to
    /// re-enumerate ``YSE::device`` descriptors, and to survive device
    /// reconnects cleanly.
    /// @{

    /** @brief Currently negotiated sample rate in Hz. */
    double getActiveSampleRate();

    /** @brief Currently negotiated audio buffer size in frames.
     *
     *  This is the device's frames-per-callback (PortAudio's
     *  ``framesPerBuffer`` / Oboe's ``framesPerBurst``) — NOT the engine's
     *  internal ``STANDARD_BUFFERSIZE``, which may differ.
     */
    int getActiveBufferSize();

    /** @brief Currently negotiated output latency in samples.
     *
     *  Convert to milliseconds with ``(latency / sampleRate) * 1000``.
     */
    int getActiveOutputLatency();

    /// @}

    /** @brief Sleep the calling thread for ``ms`` milliseconds.
     *
     *  Convenience for console applications that don't otherwise yield
     *  between calls to ``update()``.
     */
    void sleep(unsigned int ms);

    /// @name Domain clocks (issue #249)
    /// A set of named musical (beat) clocks, each a beat accumulator derived
    /// from the audio callback. Every audio block a clock advances by
    /// ``blockSeconds × tempo / 60`` at its current tempo, so beat position is
    /// the running integral of tempo — no absolute-time schedule. Because all
    /// clocks derive from the single sample clock, polytemporal relationships
    /// stay exact and deterministic. Tempo is a playable, rampable control.
    ///
    /// **Threading.** ``createClock`` / ``destroyClock`` / ``setTempo`` /
    /// ``setClockHostOwned`` are control-thread operations; ``beatPosition`` / ``currentTempo`` may
    /// be read from the UI thread at frame rate (e.g. for a playhead). None of them run on or block
    /// the audio callback.
    /// @{

    /** @brief Create a domain clock.
     *
     *  @param name         Unique domain name. Empty names are rejected.
     *  @param initialTempo Starting tempo in BPM (default 120).
     *  @return ``true`` on success; ``false`` if the name is empty or a live
     *          clock already owns it (first registration wins).
     */
    bool createClock(const std::string& name, float initialTempo = 120.f);

    /** @brief Destroy a domain clock. No-op for an unknown name.
     *
     *  The clock stops being visible to queries immediately; its beat/tempo
     *  advancement stops on the next audio callback.
     */
    void destroyClock(const std::string& name);

    /** @brief Whether a live domain clock with ``name`` exists. */
    bool clockExists(const std::string& name);

    /** @brief Ramp a domain clock's tempo toward ``bpm`` over ``rampSeconds``.
     *
     *  Instant when ``rampSeconds`` is 0; otherwise linear. Tempo is a played
     *  control signal — call it as often as you like. It is not clamped: 0
     *  pauses the clock and a negative tempo runs it backwards. No-op for an
     *  unknown name.
     */
    system& setTempo(const std::string& name, float bpm, float rampSeconds = 0.f);

    /** @brief Make a clock's tempo the host's alone, or share it again
     *         (issue #1254).
     *
     *  By default a clock is a shared lever: the host and any patch naming it
     *  (``.transport``, ``.setclock``, ``.tempo``) may all set its tempo. A
     *  **host-owned** clock refuses tempo writes from patch objects — each
     *  object logs one warning naming the clock — while patches can still bind
     *  to it and read and count on it (``.when``, ``.timepoint``,
     *  ``.translate``, ``.metro`` / ``.delay`` / ``.clocker`` after
     *  ``clock <name>``). ``setTempo`` from the host keeps working.
     *
     *  Works on any live clock, including one a patch created first. The flag
     *  belongs to the clock: destroy it and create it again and the new clock
     *  starts shared.
     *
     *  @return ``false`` for an unknown name; nothing changes.
     */
    bool setClockHostOwned(const std::string& name, bool hostOwned = true);

    /** @brief Whether a clock is host-owned (see ``setClockHostOwned``).
     *         ``false`` for an unknown name. */
    bool isClockHostOwned(const std::string& name);

    /** @brief Current beat position (running integral of tempo) of a clock, or
     *         0 for an unknown name. */
    double beatPosition(const std::string& name);

    /** @brief Current tempo in BPM of a clock, or 0 for an unknown name. */
    float currentTempo(const std::string& name);

    /// @}

    /** @brief libYSE version string. */
    std::string Version() const {
      return VERSION;
    }

  private:
    /// @cond INTERNAL
    // Shared body of init() / initOffline(); when openDevice is false,
    // skips the addCallback() that opens the PortAudio stream.
    bool initShared(bool openDevice);
    /// @endcond

    // Written by occlusionCallback(func) on the application thread, read by
    // SOUND::updateOcclusion() (also the control thread, but a different caller
    // may install the callback than the one driving update()). Atomic with
    // release/acquire ordering per the C API callback-bridge convention
    // (c_api/yse_c_internal.hpp §callback bridge rules) — a plain pointer here
    // is a data race and licenses the compiler to cache the load (issue #199).
    std::atomic<occlusionFunc> occlusionPtr;
    int currentlyMissedCallbacks = 0;
    bool doAutoReconnect = false;
    // Milliseconds. See autoReconnect().
    int reconnectDelay = 0;
    // See autoReconnect(on, delay, fallbackToDefault, maxAttempts). Control
    // thread only. `reconnectFailures` counts consecutive failed attempts.
    bool reconnectFallback = false;
    int reconnectMaxAttempts = 0;
    int reconnectFailures = 0;
    // Written by update() on the control thread, readable from any thread
    // (issue #1027).
    std::atomic<int> reconnectStateValue{0};
    std::atomic<unsigned int> reconnectAttempts{0};

    // autoReconnect watchdog state (issue #681), touched only by update() and
    // autoReconnect() on the control thread. `watchdogStreamStarts` is the
    // device manager's stream-start count as of the last tick — a change means
    // a stream was just opened and is still coming up;
    // `watchdogAwaitingFirstCallback` stays set until that stream delivers;
    // `watchdogSinceMs` is the steady-clock milliseconds stamp the current
    // silence is measured from.
    unsigned int watchdogStreamStarts = 0;
    unsigned long long watchdogSinceMs = 0;
    bool watchdogAwaitingFirstCallback = false;
  };

  /** @brief Access the singleton ``system`` object. */
  API system& System();
} // namespace YSE

#endif // SYSTEM_H_INCLUDED
