/**
  @file
  yse_dsp_routing.h — the signal routing classes of the MSP port. C ABI mirror
  of the YseEngine/dsp/routing/ classes added by #1034 (issue #1305):
  signalSelector, mixMatrix and voiceAllocator. The engine headers document
  each class's behaviour, clamping and defaults; this header documents only
  what the C mirror adds.

  Every handle is a YseDspProcessor (yse_dsp_processor.h), released with
  yse_dsp_processor_destroy(). The processor conventions apply throughout: a
  NULL handle or one made by another class's constructor makes a setter a
  no-op and a getter or process function return 0; process functions take
  `length` samples from host float arrays and return `length`, or 0 (nothing
  done) for a refused handle or a NULL required array. Every call here but a
  constructor allocates nothing, takes no lock and never sets
  yse_last_error(), so each is safe on a real-time thread.

  Planar channels. A selector's inputs, its routed outputs and a matrix's
  inputs and outputs are host arrays of channel pointers plus a count. An
  input entry that is NULL, or a channel past the count, is a silent input; an
  output entry that is NULL is not written, and an output past the class's
  channels is written as silence. The class's channel counts are fixed by its
  constructor, and the staging for them is allocated there.

  Channel numbers. As in the engine, a selector's channels count from 1 (0 is
  closed) and a matrix's inputs and outputs from 0. Voices count from 0.

  Calls that return a voice return YSE_DSP_VOICE_NONE (-1), not 0, for a
  refused handle, since 0 is a voice.

  Not mirrored: mixMatrix::Exclusions, a template visitor that spells out the
  rule set() applies in exclusive mode for a caller that keeps the gains
  elsewhere. The C host reads the result through
  yse_dsp_mix_matrix_get_target() instead.

  The named signal buses (signalBus, signalBusSender, signalBusReceiver) are
  not mirrored. They are the transport of the patcher's ~send / ~receive: one
  block per tick of a process-wide block clock that the engine's own render
  advances, a same-thread ordering promise only a patcher's render gives
  meaning to, and names a patcher scopes by its patcher name. A host processor
  runs any length on its own clock, which that model cannot take.
*/

#ifndef YSE_C_DSP_ROUTING_H_INCLUDED
#define YSE_C_DSP_ROUTING_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ─── signalSelector: one of several inputs, or to one of several outputs ── */

/** The most channels a selector has. */
#define YSE_DSP_SIGNAL_SELECTOR_MAX_CHANNELS 128

/** A selector of `channels` channels (clamped to 1 to
   YSE_DSP_SIGNAL_SELECTOR_MAX_CHANNELS) with channel `open` open (0 closed,
   above the count the last). Allocates the staging for every channel. */
YSE_C_API YseDspProcessor* yse_dsp_signal_selector_create(unsigned int channels, int open);
YSE_C_API unsigned int yse_dsp_signal_selector_get_channels(YseDspProcessor* p);
/** Opens `channel`: 0 or below closes, above the count opens the last. */
YSE_C_API void yse_dsp_signal_selector_set_open(YseDspProcessor* p, int channel);
/** The channel the outputs are heading for; 0 when closed. */
YSE_C_API int yse_dsp_signal_selector_get_open(YseDspProcessor* p);
/** Opens the next channel, wrapping, and channel 1 when closed. */
YSE_C_API void yse_dsp_signal_selector_next(YseDspProcessor* p);
/** The crossfade time of a switch in ms; 0 switches hard. */
YSE_C_API void yse_dsp_signal_selector_set_ramp_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_signal_selector_get_ramp_time(YseDspProcessor* p);
/** 1: each change of the control signal's whole part opens the next channel. */
YSE_C_API void yse_dsp_signal_selector_set_step_mode(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_signal_selector_get_step_mode(YseDspProcessor* p);
/** The gain channel `channel` (from 1) passes with now; 0 for one it lacks. */
YSE_C_API float yse_dsp_signal_selector_get_gain(YseDspProcessor* p, int channel);
/** The channel a control value opens among `channels`. Handle-free. */
YSE_C_API int yse_dsp_signal_selector_channel(float value, unsigned int channels);
/** The channel after `open` among `channels`. Handle-free. */
YSE_C_API int yse_dsp_signal_selector_next_channel(int open, unsigned int channels);
/** Selecting: `out` is the open input. `inputs` holds `count` channel
   pointers, channel 1 first (see the planar notes). */
YSE_C_API unsigned int yse_dsp_signal_selector_select(YseDspProcessor* p,
                                                      const float* const* inputs,
                                                      unsigned int count, float* out,
                                                      unsigned int length);
/** Selecting with the channel read per sample from `control`. */
YSE_C_API unsigned int yse_dsp_signal_selector_select_signal(YseDspProcessor* p,
                                                             const float* const* inputs,
                                                             unsigned int count,
                                                             const float* control, float* out,
                                                             unsigned int length);
/** Routing: `in` to the open channel's output, silence to the others.
   `outputs` holds `count` channel pointers, channel 1 first. */
YSE_C_API unsigned int yse_dsp_signal_selector_route(YseDspProcessor* p, const float* in,
                                                     float* const* outputs, unsigned int count,
                                                     unsigned int length);
/** Routing with the channel read per sample from `control`. */
YSE_C_API unsigned int yse_dsp_signal_selector_route_signal(YseDspProcessor* p, const float* in,
                                                            const float* control,
                                                            float* const* outputs,
                                                            unsigned int count,
                                                            unsigned int length);

/* ─── mixMatrix: every input to every output at its own gain ─────────────── */

/** The most inputs, and the most outputs, a matrix has. */
#define YSE_DSP_MIX_MATRIX_MAX_CHANNELS 128
/** The ramp time in ms of a new matrix. */
#define YSE_DSP_MIX_MATRIX_DEFAULT_RAMP 10.f

/** A matrix of `inputs` inputs and `outputs` outputs (each clamped to 1 to
   YSE_DSP_MIX_MATRIX_MAX_CHANNELS), nothing connected, with `default_gain`
   the gain connect() uses. Allocates the staging for every input. */
YSE_C_API YseDspProcessor* yse_dsp_mix_matrix_create(unsigned int inputs, unsigned int outputs,
                                                     float default_gain);
YSE_C_API unsigned int yse_dsp_mix_matrix_get_inputs(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_mix_matrix_get_outputs(YseDspProcessor* p);
/** The gain from input `in` to output `out`, ramped over the ramp time; 0
   disconnects. A port the matrix lacks, or a gain not finite, is ignored. */
YSE_C_API void yse_dsp_mix_matrix_set(YseDspProcessor* p, unsigned int in, unsigned int out,
                                      float gain);
/** The same, this one change ramped over `ramp_ms`. */
YSE_C_API void yse_dsp_mix_matrix_set_ramped(YseDspProcessor* p, unsigned int in, unsigned int out,
                                             float gain, float ramp_ms);
/** Connects at the default gain. */
YSE_C_API void yse_dsp_mix_matrix_connect(YseDspProcessor* p, unsigned int in, unsigned int out);
YSE_C_API void yse_dsp_mix_matrix_disconnect(YseDspProcessor* p, unsigned int in, unsigned int out);
/** Disconnects every crosspoint, each over the ramp time. */
YSE_C_API void yse_dsp_mix_matrix_clear(YseDspProcessor* p);
YSE_C_API void yse_dsp_mix_matrix_set_ramp_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_mix_matrix_get_ramp_time(YseDspProcessor* p);
YSE_C_API void yse_dsp_mix_matrix_set_default_gain(YseDspProcessor* p, float gain);
YSE_C_API float yse_dsp_mix_matrix_get_default_gain(YseDspProcessor* p);
YSE_C_API void yse_dsp_mix_matrix_set_exclusive(YseDspProcessor* p, YseDspMixExclusive mode);
YSE_C_API YseDspMixExclusive yse_dsp_mix_matrix_get_exclusive(YseDspProcessor* p);
/** The gain from `in` to `out` now, part way through a ramp while it moves. */
YSE_C_API float yse_dsp_mix_matrix_get_gain(YseDspProcessor* p, unsigned int in, unsigned int out);
/** The gain `in` to `out` is heading for. */
YSE_C_API float yse_dsp_mix_matrix_get_target(YseDspProcessor* p, unsigned int in,
                                              unsigned int out);
/** 1 while any crosspoint ramps. */
YSE_C_API int yse_dsp_mix_matrix_is_ramping(YseDspProcessor* p);
/** One call: every output the sum of the inputs connected to it. `inputs`
   holds `input_count` channel pointers and `outputs` `output_count` (see the
   planar notes); both arrays are required, their entries may be NULL. */
YSE_C_API unsigned int yse_dsp_mix_matrix_process(YseDspProcessor* p, const float* const* inputs,
                                                  unsigned int input_count, float* const* outputs,
                                                  unsigned int output_count, unsigned int length);

/* ─── voiceAllocator: notes to a fixed pool of voices ────────────────────── */

/** What a call returns when there is no voice, or for a refused handle. */
#define YSE_DSP_VOICE_NONE (-1)

/** What a note-on did. */
typedef struct YseDspVoiceAllocation {
  int voice; /**< The voice the note went to, or YSE_DSP_VOICE_NONE. */
  int stolen; /**< 1 when that voice held a note it no longer does. */
  int stolen_pitch; /**< The pitch it held, when stolen. */
} YseDspVoiceAllocation;

/** A pool of `capacity` voices (at least 1), all in use. Allocates. */
YSE_C_API YseDspProcessor* yse_dsp_voice_allocator_create(int capacity);
YSE_C_API int yse_dsp_voice_allocator_get_capacity(YseDspProcessor* p);
/** How many voices notes may go to, clamped to 1 .. capacity. */
YSE_C_API void yse_dsp_voice_allocator_set_voices(YseDspProcessor* p, int count);
YSE_C_API int yse_dsp_voice_allocator_get_voices(YseDspProcessor* p);
/** 1: a note with no free voice takes the oldest one. 0 on a new pool. */
YSE_C_API void yse_dsp_voice_allocator_set_steal(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_voice_allocator_get_steal(YseDspProcessor* p);
/** The voice the policy picks, without starting it. The caller's busy and
   skip tests are flag arrays indexed by voice, `flags` long, nonzero for a
   busy (skipped) voice; either may be NULL (none), and a voice at or past
   `flags` is neither. YSE_DSP_VOICE_NONE when no voice fits. */
YSE_C_API int yse_dsp_voice_allocator_choose(YseDspProcessor* p, const int* busy, const int* skip,
                                             unsigned int flags);
/** Marks `voice` as started now, the newest for stealing. */
YSE_C_API void yse_dsp_voice_allocator_touch(YseDspProcessor* p, int voice);
/** Starts a note of `pitch` on the voice choose() picks, which then holds it
   until a note-off. Returns that voice; `result` (may be NULL) gets the whole
   allocation, a refused handle's as YSE_DSP_VOICE_NONE and not stolen. */
YSE_C_API int yse_dsp_voice_allocator_note_on(YseDspProcessor* p, int pitch, const int* busy,
                                              const int* skip, unsigned int flags,
                                              YseDspVoiceAllocation* result);
/** Releases the voice holding `pitch` (the oldest of them) and returns it. */
YSE_C_API int yse_dsp_voice_allocator_note_off(YseDspProcessor* p, int pitch);
/** Frees `voice`, whatever it holds. */
YSE_C_API void yse_dsp_voice_allocator_release(YseDspProcessor* p, int voice);
/** Frees every held voice, in ascending order, and returns how many. The
   first `capacity` of them go to `voices` and their pitches to `pitches`
   (either may be NULL); a capacity of the pool's capacity always holds all. */
YSE_C_API int yse_dsp_voice_allocator_release_all(YseDspProcessor* p, int* voices, int* pitches,
                                                  unsigned int capacity);
YSE_C_API int yse_dsp_voice_allocator_holds(YseDspProcessor* p, int voice);
/** The pitch `voice` holds, or -1 when it holds none (or the handle is
   refused). */
YSE_C_API int yse_dsp_voice_allocator_get_pitch(YseDspProcessor* p, int voice);
YSE_C_API int yse_dsp_voice_allocator_get_held(YseDspProcessor* p);
/** Every voice free and unstarted; the size and the stealing switch stay. */
YSE_C_API void yse_dsp_voice_allocator_reset(YseDspProcessor* p);

#ifdef __cplusplus
}
#endif

#endif
