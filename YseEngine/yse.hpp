/*
  ==============================================================================

    yse.hpp
    Created: 27 Jan 2014 7:15:01pm
    Author:  yvan

  ==============================================================================
*/

#ifndef YSE_HPP_INCLUDED
#define YSE_HPP_INCLUDED

/**
 *  @namespace YSE
 *  @brief Public API of libYSE — sound playback, mixing, and 3D positional audio.
 *
 *  Entry points: ``YSE::System`` (lifecycle and audio device), ``YSE::Listener``
 *  (3D origin), ``YSE::sound`` (a playable source), ``YSE::channel`` (mixing
 *  tree), ``YSE::reverb`` (positioned reverb zone), ``YSE::patcher`` (modular
 *  DSP graph), ``YSE::player`` (note sequencer). Sub-namespaces group
 *  domain-specific types: ``YSE::DSP`` for signal processing, ``YSE::MIDI``
 *  for MIDI I/O, ``YSE::MUSIC`` for note / chord / motif primitives.
 */

/**
 *  @namespace YSE::DSP
 *  @brief Audio buffers, oscillators, filters, envelopes, and effect modules.
 *
 *  Build chains of ``DSP::dspObject`` to process a sound, ``DSP::dspSourceObject``
 *  to feed one. Single-channel audio data lives in ``DSP::buffer`` and its
 *  drawing / file / wavetable subclasses.
 */

/**
 *  @namespace YSE::MIDI
 *  @brief MIDI file playback and external device I/O.
 *
 *  ``MIDI::file`` plays back standard MIDI files; ``midiOut`` (Windows /
 *  Linux only) sends messages to a MIDI port. The ``MIDI::midiMessage`` /
 *  ``midiNote`` types wrap raw byte sequences.
 */

/**
 *  @namespace YSE::MUSIC
 *  @brief Music-theory primitives: notes, chords, positioned notes for motifs.
 *
 *  These types feed ``YSE::scale``, ``YSE::motif``, and ``YSE::player`` to
 *  drive generative composition.
 */

#define YSE_SOUND

#include <atomic>

// helpers
#include "headers/types.hpp"
#include "headers/defines.hpp"
#include "headers/enums.hpp"
#include "headers/constants.hpp"

// dsp
#include "dsp/buffer.hpp"
#include "dsp/drawableBuffer.hpp"
#include "dsp/fileBuffer.hpp"
#include "dsp/wavetable.hpp"
#include "dsp/sample_functions.hpp"
#include "dsp/delay.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/filters.hpp"
#include "dsp/filters/onePole.hpp"
#include "dsp/filters/lores.hpp"
#include "dsp/filters/reson.hpp"
#include "dsp/filters/stateVariableFilter.hpp"
#include "dsp/filters/allpass.hpp"
#include "dsp/filters/biquadCascade.hpp"
#include "dsp/filters/filterCoefficients.hpp"
#include "dsp/filters/crossover.hpp"
#include "dsp/filters/filterBank.hpp"
#include "dsp/filters/phaseShift.hpp"
#include "dsp/filters/slide.hpp"
#include "dsp/filters/rampSmooth.hpp"
#include "dsp/filters/slewLimiter.hpp"
#include "dsp/filters/filterDesign.hpp"
#include "dsp/filters/filterResponse.hpp"
#include "dsp/filters/filterBands.hpp"
#include "dsp/filters/zPlane.hpp"
#include "dsp/filters/analogFilter.hpp"
#include "dsp/math.hpp"
#include "dsp/oscillators.hpp"
#include "dsp/generators/phasor.hpp"
#include "dsp/generators/cycle.hpp"
#include "dsp/generators/pinkNoise.hpp"
#include "dsp/generators/bandLimitedOscillators.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "dsp/generators/wavetableOscillator.hpp"
#include "dsp/generators/click.hpp"
#include "dsp/generators/kink.hpp"
#include "dsp/generators/oscillatorBank.hpp"
#include "dsp/generators/phaseShapes.hpp"
#include "dsp/generators/sampleCounter.hpp"
#include "dsp/generators/techno.hpp"
#include "dsp/generators/pulseTrain.hpp"
#include "dsp/generators/adsr.hpp"
#include "dsp/generators/curveSegments.hpp"
#include "dsp/generators/lineSegments.hpp"
#include "dsp/generators/zigzag.hpp"
#include "dsp/generators/eventSequencer.hpp"
#include "dsp/generators/beatSpan.hpp"
#include "dsp/generators/clockFollower.hpp"
#include "dsp/generators/updown.hpp"
#include "dsp/generators/shapeEnvelope.hpp"
#include "dsp/generators/triggeredRamp.hpp"
#include "dsp/generators/phasorRate.hpp"
#include "dsp/generators/phasorSubdiv.hpp"
#include "dsp/generators/phasorStepDiv.hpp"
#include "dsp/generators/phasorSwing.hpp"
#include "dsp/generators/phasorTwist.hpp"
#include "dsp/generators/phasorWhat.hpp"
#include "dsp/generators/phasorWhere.hpp"
#include "dsp/generators/stepCounter.hpp"
#include "dsp/generators/stepFunction.hpp"
#include "dsp/generators/sampleHoldMemory.hpp"
#include "dsp/generators/signalStash.hpp"
#include "dsp/generators/snowfall.hpp"
#include "dsp/generators/bandLimitedRandom.hpp"
#include "dsp/operators/arithmetic.hpp"
#include "dsp/operators/accumulator.hpp"
#include "dsp/operators/delta.hpp"
#include "dsp/operators/degrade.hpp"
#include "dsp/operators/downsample.hpp"
#include "dsp/operators/overdrive.hpp"
#include "dsp/operators/saturator.hpp"
#include "dsp/operators/fold.hpp"
#include "dsp/operators/scale.hpp"
#include "dsp/analysis/direction.hpp"
#include "dsp/analysis/edgeDetector.hpp"
#include "dsp/analysis/schmittTrigger.hpp"
#include "dsp/analysis/spikeDetector.hpp"
#include "dsp/analysis/zeroCrossing.hpp"
#include "dsp/analysis/peakTracker.hpp"
#include "dsp/analysis/movingAverage.hpp"
#include "dsp/analysis/minMax.hpp"
#include "dsp/analysis/loudnessMeter.hpp"
#include "dsp/analysis/pitchTracker.hpp"
#include "dsp/analysis/sampleCapture.hpp"
#include "dsp/analysis/levelMeter.hpp"
#include "dsp/analysis/scopeCapture.hpp"
#include "dsp/analysis/spectrumAnalyzer.hpp"
#include "dsp/analysis/plotData.hpp"
#include "dsp/operators/compare.hpp"
#include "dsp/operators/trig.hpp"
#include "dsp/operators/rounding.hpp"
#include "dsp/operators/bitwise.hpp"
#include "dsp/operators/units.hpp"
#include "dsp/operators/polar.hpp"
#include "dsp/delay/delayLine.hpp"
#include "dsp/delay/delayTap.hpp"
#include "dsp/delay/comb.hpp"
#include "dsp/delay/sampleDelay.hpp"
#include "dsp/delay/pitchShifter.hpp"
#include "dsp/delay/retune.hpp"

#include "dsp/physical/stringModel.hpp"
#include "dsp/physical/modalResonator.hpp"
#include "dsp/physical/reedModel.hpp"
#include "dsp/drums/drum.hpp"
#include "dsp/drums/kickDrum.hpp"
#include "dsp/drums/snareDrum.hpp"
#include "dsp/drums/tomDrum.hpp"
#include "dsp/drums/hiHat.hpp"
#include "dsp/drums/handClap.hpp"
#include "dsp/oversampling/oversampler.hpp"
#include "dsp/fm/fmMatrix.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "dsp/sampling/sampleBufferSet.hpp"
#include "dsp/sampling/fileStreamPlayer.hpp"
#include "dsp/sampling/filePlaylist.hpp"
#include "dsp/sampling/sfzSampler.hpp"
#include "dsp/sampling/fileRecorder.hpp"
#include "dsp/sampling/sampleAccess.hpp"
#include "dsp/sampling/tableLookup.hpp"
#include "dsp/sampling/transferLookup.hpp"
#include "dsp/sampling/waveReader.hpp"
#include "dsp/sampling/firFilter.hpp"
#include "dsp/sampling/stutter.hpp"
#include "dsp/sampling/sampleRegion.hpp"
#include "dsp/sampling/bufferRecorder.hpp"
#include "dsp/sampling/loopCrossfade.hpp"
#include "dsp/sampling/playerOutputs.hpp"
#include "dsp/sampling/bufferPlayer.hpp"
#include "dsp/sampling/groovePlayer.hpp"
#include "dsp/sampling/grainPlayer.hpp"
#include "dsp/sampling/timeStretch.hpp"
#include "dsp/sampling/waveformView.hpp"
#include "dsp/routing/signalSelector.hpp"
#include "dsp/routing/mixMatrix.hpp"
#include "dsp/routing/signalBus.hpp"
#include "dsp/routing/voiceAllocator.hpp"
#include "dsp/spectral/frameClock.hpp"
#include "dsp/spectral/streamingFft.hpp"
#include "dsp/spectral/stft.hpp"
#include "dsp/spectral/vectral.hpp"
#include "dsp/spectral/frameDelta.hpp"
#include "dsp/spectral/frameAverage.hpp"
#include "dsp/spectral/frameList.hpp"
#include "dsp/spectral/spectralPitchShift.hpp"
#include "dsp/spectral/spectralFreqShift.hpp"
#include "dsp/ramp.hpp"
#include "dsp/envelope.hpp"
#include "dsp/ADSRenvelope.hpp"
#include "dsp/lfo.hpp"

#include "dsp/modules/hilbert.hpp"
#include "dsp/modules/frequencyShifter.hpp"
#include "dsp/modules/normalize.hpp"
#include "dsp/dynamics/lookaheadLimiter.hpp"
#include "dsp/modules/compressor.hpp"
#include "dsp/modules/saturation.hpp"
#include "dsp/dynamics/multibandCompressor.hpp"
#include "dsp/dynamics/gainFader.hpp"
#include "dsp/modules/ringModulator.hpp"
#include "dsp/modules/sineWave.hpp"
#include "dsp/modules/granulator.hpp"
#include "dsp/modules/phaser.hpp"
#include "dsp/modules/delay/basicDelay.hpp"
#include "dsp/modules/delay/highpassDelay.hpp"
#include "dsp/modules/delay/lowpassDelay.hpp"

#include "dsp/modules/filters/highpass.hpp"
#include "dsp/modules/filters/lowpass.hpp"
#include "dsp/modules/filters/bandpass.hpp"
#include "dsp/modules/fm/difference.hpp"
#include "dsp/modules/filters/sweep.hpp"

// patcher
#include "patcher/pObjectList.hpp"
#include "patcher/patcher.hpp"
#include "patcher/pHandle.hpp"

// patcher-as-insert adapter (issue #167)
#include "dsp/patcherInsert.hpp"

// utilities
#include "utils/misc.hpp"
#include "utils/vector.hpp"

// primary objects
#include "system.hpp"
#include "log.hpp"

#include "channel/channel.hpp"
#include "channel/channelInterface.hpp"

// #include "sound/sound.hpp"
#include "sound/soundInterface.hpp"

#include "synth/dspVoice.hpp"
#include "synth/voiceParameters.hpp"
#include "synth/voiceFactory.hpp"
#include "synth/componentDrift.hpp"
#include "synth/sineVoice.hpp"
#include "synth/stringVoice.hpp"
#include "synth/modalVoice.hpp"
#include "synth/reedVoice.hpp"
#include "synth/wavetableVoice.hpp"
#include "synth/drumVoice.hpp"
#include "synth/granularVoice.hpp"
#include "synth/matrixFmVoice.hpp"
#include "synth/patcherVoice.hpp"
#include "synth/positionHandler.hpp"
#include "synth/positionHandlers.hpp"
#include "synth/synthInterface.hpp"

#include "clip/clip.hpp"

#include "midi/midifile.hpp"
#include "midi/midiMessage.hpp"
#include "midi/midiNote.hpp"
#include "midi/device.hpp"

#include "player/player.hpp"
#include "player/playerInterface.hpp"

#include "music/note.hpp"
#include "music/pNote.hpp"

#include "music/scale/scale.hpp"
#include "music/scale/scaleInterface.hpp"

#include "music/motif/motif.hpp"
#include "music/motif/motifInterface.hpp"

#include "reverb/reverb.hpp"
#include "reverb/reverbInterface.hpp"

#include "device/device.hpp"
#include "device/deviceInterface.hpp"
#include "device/deviceSetup.hpp"

#include "listener.hpp"
#include "io.hpp"
#include "BufferIO.hpp"

#endif // YSE_HPP_INCLUDED
