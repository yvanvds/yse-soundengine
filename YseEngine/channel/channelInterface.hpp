/*
  ==============================================================================

  channel.h
  Created: 30 Jan 2014 4:20:50pm
  Author:  yvan

  ==============================================================================
*/

#ifndef CHANNELINTERFACE_H_INCLUDED
#define CHANNELINTERFACE_H_INCLUDED

#include <cstdint>
#include <string>
#include <vector>
#include "../classes.hpp"
#include "../headers/defines.hpp"
#include "../headers/types.hpp"
#include "channel.hpp"

namespace YSE {
  class system;

  /// @cond INTERNAL
  namespace SOUND {
    class managerObject;
    class implementationObject;
  } // namespace SOUND
  /// @endcond

  /**
   *  @brief A node in the channel tree — a group of sounds that mix together.
   *
   *  Channels work like the channel groups on a mixing console: every sound is
   *  attached to a channel, and channels can themselves be attached to a parent
   *  channel, forming a tree rooted at ``MainMix``. A channel is a mixing
   *  group, not a thread: the whole tree is rendered as one task graph shared
   *  by the audio thread and the render workers, and a busy channel's sounds
   *  are split into several tasks automatically, so adding channels does not
   *  add parallelism (see ``system::renderThreads``).
   *
   *  Several pre-built channels are created for you and exposed through free
   *  functions:
   *
   *  - ``ChannelMaster()``  — the root of the tree.
   *  - ``ChannelFX()``      — short sound effects.
   *  - ``ChannelMusic()``   — playlists and music.
   *  - ``ChannelAmbient()`` — environmental loops.
   *  - ``ChannelVoice()``   — dialogue.
   *  - ``ChannelGui()``     — UI feedback.
   *
   *  Use them as-is or as roots for your own subtrees.
   *
   *  @see YSE::sound
   */
  class API channel {
  public:
    /**
     *  @brief Create the channel and attach it to the tree.
     *
     *  Must be called before any other method. The pre-built channels
     *  (``ChannelFX`` etc.) call this internally.
     *
     *  When ``parent`` is not valid, as every channel is outside a session, this
     *  logs an error and the channel stays not valid. ``parent`` may be destroyed
     *  right after this: the new channel then goes on to the parent of that one
     *  (issue #1657).
     *
     *  @param name   Channel name, used for log output.
     *  @param parent Existing channel to attach to. Use ``ChannelMaster()`` for a
     *                top-level channel.
     *  @param sendSlots Number of aux-send slots to allocate for this channel
     *                (issue #165). Sized once off the audio thread and never
     *                resized. Default 4; raise it for a channel that fans out to
     *                many return buses.
     */
    channel& create(const char* name, channel& parent, int sendSlots = 4);

    /**
     *  @brief Create this channel as a send/return bus.
     *
     *  A return bus is an ordinary channel (it keeps ``setDSP`` inserts,
     *  ``attachReverb``, ``setVolume``, and metering) with two differences: it is
     *  excluded from the normal mix tree, so it cannot be moved in there with
     *  ``moveTo``, and other channels route scaled copies of their signal into it
     *  via ``send``. Its output folds into ``MainMix`` after the source tree, so a
     *  single reverb or delay on a return can serve many channels (the classic
     *  aux-send topology). A return may itself ``send`` into another return (an
     *  acyclic delay→reverb chain, for example); cycles are rejected at wiring
     *  time.
     *
     *  Call this instead of ``create`` — not after it. The engine takes no
     *  ownership of any effect attached with ``setDSP``.
     *
     *  Outside a session, such as before ``System().init()``, this logs an error
     *  and the channel stays not valid, and is no return. Call it again once there
     *  is a session (issue #1659).
     *
     *  @param name      Channel name, used for log output.
     *  @param sendSlots Number of aux-send slots on the return itself (for
     *                   return→return routing). Default 4.
     *  @return ``*this`` for fluent chaining (e.g. ``r.makeReturn("verb").setDSP(&plate)``).
     */
    channel& makeReturn(const char* name = "return", int sendSlots = 4);

    /** @brief Whether this channel is a send/return bus (issue #165). False when
     *  ``makeReturn`` refused it. */
    bool isReturn() const;

    /**
     *  @brief Route a scaled copy of this channel into a return bus.
     *
     *  Wires send slot @p slot (in ``[0, sendSlots)``) to @p returnBus at the
     *  given @p level. The send is **post-fader** by default (it follows this
     *  channel's own volume); pass ``preFader = true`` for a cue-style send
     *  independent of the fader. Re-calling ``send`` on the same slot re-points
     *  it. The level ramps in, so wiring a live send never clicks.
     *
     *  Illegal wirings are rejected on the calling (control) thread and logged,
     *  never reaching the audio thread: a target that is not a return, a
     *  self-send, or a return→return edge that would close a cycle.
     *
     *  @p returnBus may be destroyed right after this: the send then does nothing
     *  (issue #1657).
     *
     *  @param slot      Send-slot index in ``[0, sendSlots)``.
     *  @param returnBus A channel created with ``makeReturn``.
     *  @param level     Send gain (typically ``[0, 1]``).
     *  @param preFader  Tap before this channel's fader when true (default false).
     *  @return ``*this`` for fluent chaining.
     */
    channel& send(int slot, channel& returnBus, float level, bool preFader = false);

    /**
     *  @brief Set a send slot's level, ramped and click-free.
     *
     *  Safe to call every control tick — send levels are designed as modulation
     *  targets (a patcher outlet, a live-coded expression, a proximity rule), so
     *  continuous writes fuse into the per-block ramp without zippering.
     *
     *  @param slot  Send-slot index in ``[0, sendSlots)``.
     *  @param level New send gain.
     *  @return ``*this`` for fluent chaining.
     */
    channel& setSendLevel(int slot, float level);

    /** @brief Detach send slot @p slot (fully disconnects it from its return). */
    channel& clearSend(int slot);

    /** @brief Current target level of send slot @p slot, or 0 if unset/invalid. */
    float getSendLevel(int slot) const;

    /** @brief Set the channel volume in the range [0.0, 1.0]. */
    channel& setVolume(float value);

    /**
     *  @brief Assign a bus-addressable name to this channel.
     *
     *  Names the channel on the global named bus (issue #123, epic #119) so
     *  live coders can drive it by string address. Once named ``music``, the
     *  channel subscribes to ``channel.music.volume`` → ``float`` (also accepts
     *  ``int``), calling ``setVolume()``.
     *
     *  This is independent of the log name passed to ``create``. Anonymous
     *  channels (the default) are not addressable; passing ``""`` clears the
     *  name and removes the subscription. Two channels cannot share a name —
     *  the second ``name()`` is rejected and logged, the first wins. The bus is
     *  only live between ``System::init()`` and ``System::close()``, and a name
     *  holds for one session: call ``name()`` again after the next ``init()``.
     *
     *  @param n The name, or ``""`` to make the channel anonymous again.
     *  @return ``*this`` for fluent chaining.
     */
    channel& name(const std::string& n);

    /** @brief Current channel volume. */
    float getVolume();

    /**
     *  @brief Re-parent this channel.
     *
     *  Detaches from the current parent and links to ``parent``. All sounds and
     *  subchannels move along. Does nothing when ``parent`` is not valid.
     *
     *  Logs an error and does nothing for a return bus (``makeReturn``), which is
     *  not in the tree, and when ``parent`` is this channel itself or is anywhere
     *  below it, as every channel is below ``ChannelMaster()`` (issue #1658). What
     *  counts is the tree after all earlier calls, also when they have not taken
     *  effect yet: after ``a.moveTo(b)``, ``b.moveTo(a)`` is refused at once.
     *
     *  What plays on this channel is not interrupted: when ``parent`` was just
     *  created, this channel stays where it is until that one is ready (issue #1661).
     *
     *  ``parent`` may be destroyed right after this: this channel then goes on to
     *  the parent of that one (issue #1652).
     */
    channel& moveTo(channel& parent);

    /**
     *  @brief Move the global reverb effect onto this channel.
     *
     *  libYSE runs a single reverb instance for performance reasons: the
     *  global reverb blended with any positioned ``reverb`` zones near the
     *  listener. By default it is attached to no channel, so it is computed
     *  but not heard until a channel is chosen with this call. Use
     *  ``ChannelMaster().attachReverb()`` to put it on the whole mix.
     *
     *  The reverb then processes this channel's summed bus (its own sounds
     *  and every subchannel), after the insert DSP and before the channel
     *  volume. Only one channel holds it at a time: calling this on another
     *  channel moves it there. Destroying the channel detaches it again, back
     *  to no channel.
     */
    channel& attachReverb();

    /**
     *  @brief Attach a pre-fader insert DSP effect to this channel.
     *
     *  Mirrors ``YSE::sound::setDSP`` but at the channel level: the effect
     *  processes this channel's *summed* output (all its sounds and
     *  subchannels mixed together) in place, **pre-fader** — before reverb and
     *  before the channel volume is applied. This is the DAW "insert" slot;
     *  put a delay on ``ChannelMusic()`` or a compressor on ``ChannelVoice()``.
     *
     *  The effect must honour the N-channel ``dspObject::process`` contract
     *  (process every channel of the buffer). Chain several effects with
     *  ``dspObject::link``. Pass ``nullptr`` to detach. The engine takes no
     *  ownership: detach the chain, or destroy the channel, before you destroy
     *  an effect of it.
     *
     *  Once this returns, the engine no longer runs or touches the chain that
     *  was here before, and it may be destroyed at once. When the audio thread
     *  is inside that chain, this waits until its block is done (issue #1636).
     *  The same goes for ``~channel()``.
     *
     *  To detach or replace a chain takes effect at once. A chain on a channel
     *  that has none starts with the next ``System().update()``, like every
     *  other change. A chain has one owner: one that is still attached
     *  elsewhere moves here.
     *
     *  Sets the effects up for the channels of the output layout before it
     *  returns (``dspObject::prepare``), which can take milliseconds. The audio
     *  thread allocates nothing for them, also when the layout changes later.
     *
     *  @param value The effect chain head, or ``nullptr`` to detach.
     *  @return ``*this`` for fluent chaining.
     */
    channel& setDSP(DSP::dspObject* value);

    /** @brief The currently attached insert effect, or ``nullptr`` if none. */
    DSP::dspObject* getDSP();

    /**
     *  @brief Allow or disallow sounds on this channel to be virtualised.
     *
     *  Virtualised sounds keep their playback state but stop consuming DSP
     *  budget — the engine uses this to stay within ``System().maxSounds(...)``.
     */
    channel& setVirtual(bool value);

    /** @brief Whether virtualisation is permitted on this channel. */
    bool getVirtual();

    /**
     *  @brief Whether this channel has a live implementation.
     *
     *  False outside a session: before ``System().init()`` / ``initOffline()``,
     *  after ``System().close()`` (the pre-built channels such as
     *  ``ChannelMaster()`` included), and for a channel that outlived the
     *  session it was created in. While false, ``setVolume``, ``moveTo``,
     *  ``setVirtual``, ``attachReverb``, ``setDSP`` and the send calls are
     *  no-ops and leave the getters unchanged. ``moveTo`` is also a no-op when
     *  the new parent is not valid, and refuses some that are: see there.
     *
     *  Each session starts the pre-built channels with volume 1, virtualisation
     *  allowed and no insert, and the getters say so (issue #1633). Set what you
     *  need again after ``init()``.
     */
    bool isValid();

    /** @brief Channel name (the value passed to ``create``). */
    const char* getName() {
      return logName.c_str();
    }

    /// @name Output peak metering
    /// Lock-free getters returning the latest per-block peak of this channel's
    /// output buffers: the largest absolute sample value, so a signal below 0
    /// reads its magnitude, not silence. Refresh granularity is one audio
    /// block (so polling faster than the audio block rate yields no new
    /// data). ``Pre`` reads the peak measured at the end of ``dsp()`` (after
    /// inserts and reverb, before the channel volume is applied); ``Post``
    /// reads the peak measured immediately after ``adjustVolume()`` — what
    /// listeners hear.
    /// Per-output overloads take an index in ``[0, getNumOutputs())``;
    /// out-of-range indices return 0. dB getters convert the linear value on
    /// the fly with a -120 dB floor for silence. Returns 0 on an invalid
    /// channel. A channel that renders nothing in a block (no sound or
    /// subchannel connected, or no sound left in the session) reads 0, not
    /// the last block it rendered.
    /// @{

    /** @brief Number of output channels currently allocated (matches the open device's layout). */
    int getNumOutputs();

    /** @brief Combined (max-over-outputs) pre-volume peak as a linear sample value. */
    float getPeakLinearPre();
    /** @brief Combined (max-over-outputs) post-volume peak as a linear sample value. */
    float getPeakLinearPost();
    /** @brief Combined pre-volume peak in dBFS (``-120`` floor for silence). */
    float getPeakDbPre();
    /** @brief Combined post-volume peak in dBFS (``-120`` floor for silence). */
    float getPeakDbPost();

    /** @brief Per-output pre-volume peak as a linear sample value. */
    float getPeakLinearPre(int outputIdx);
    /** @brief Per-output post-volume peak as a linear sample value. */
    float getPeakLinearPost(int outputIdx);
    /** @brief Per-output pre-volume peak in dBFS (``-120`` floor for silence). */
    float getPeakDbPre(int outputIdx);
    /** @brief Per-output post-volume peak in dBFS (``-120`` floor for silence). */
    float getPeakDbPost(int outputIdx);

    /// @}

    /** @brief Construct an empty channel.
     *
     *  Channels are only usable after ``create`` has been called.
     */
    channel();
    ~channel();

  private:
    void createGlobal();

    // Back to the values a new implementation starts with. create(),
    // makeReturn() and createGlobal() call it.
    void resetMirrors();

    // Bus addressing (issue #123). Subscribe/unsubscribe the named-bus
    // address for this channel. No-ops while the engine bus is down.
    void registerOnBus();
    void unregisterFromBus();
    // Whether this channel has its name on the bus of this session.
    bool isOnBus() const;

    Flt volume;
    Bool allowVirtual;
    std::string logName; // label passed to create(); used for log output
    CHANNEL::implementationObject* pimpl;

    // The insert chain that was set last, for getDSP(). Not owned.
    DSP::dspObject* _dsp{nullptr};

    // Bus addressing state. Empty busName = anonymous = not on the bus.
    // busClaim is what the bus gave this channel for the name, 0 when it has none.
    // It can be one of an earlier session: ask isOnBus().
    std::string busName;
    std::uint64_t busVolumeHandle{0};
    std::uint64_t busClaim{0};

    // ─── Send/return state (issue #165) ───
    // Control-thread mirror of this channel's send wiring. Lets the interface
    // validate slots, report getSendLevel(), and maintain the control-thread
    // return→return graph (remove the old edge when a slot is re-pointed). None
    // of this is touched on the audio thread — the impl carries its own copy,
    // updated via messages.
    bool _isReturn{false};
    int _sendSlots{0};
    struct SendMirror {
      channel* target{nullptr}; // interface identity of the target return
      float level{0.f};
      bool preFader{false};
      // The return→return graph edge of this slot, 0 when it has none. An id, as a
      // new return can get the address of one that is gone (issue #1660).
      std::uint64_t graphEdge{0};
    };
    std::vector<SendMirror> _sends;

    friend class CHANNEL::implementationObject;
    friend class SOUND::implementationObject;
    friend class YSE::system;
    friend class sound;
    friend class SOUND::managerObject;
  };

  /** @brief Root of the channel tree. Every channel ultimately routes here. */
  API channel& ChannelMaster();

  /** @brief Pre-built channel for short sound effects. */
  API channel& ChannelFX();

  /** @brief Pre-built channel for playlists and music tracks. */
  API channel& ChannelMusic();

  /** @brief Pre-built channel for environmental and ambient sounds. */
  API channel& ChannelAmbient();

  /** @brief Pre-built channel for dialogue and voice-over. */
  API channel& ChannelVoice();

  /** @brief Pre-built channel for user-interface sounds. */
  API channel& ChannelGui();
} // namespace YSE

#endif // CHANNEL_H_INCLUDED
