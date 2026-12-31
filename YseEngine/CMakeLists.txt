# ── Engine source files ───────────────────────────────────────────────────────
set(YSE_SRCS
  BufferIO.cpp
  io.cpp
  listener.cpp
  log.cpp
  system.cpp
  channel/channelImplementation.cpp
  channel/channelInterface.cpp
  channel/channelManager.cpp
  clock/domainClock.cpp
  clock/clockManager.cpp
  clip/clipInterface.cpp
  clip/clipManager.cpp
  clip/clipTransport.cpp
  device/androidDeviceManager.cpp
  device/deviceInterface.cpp
  device/deviceManager.cpp
  device/deviceSetup.cpp
  device/oboeImplementation.cpp
  device/portaudioDeviceManager.cpp
  dsp/ADSRenvelope.cpp
  dsp/buffer.cpp
  dsp/delay.cpp
  dsp/drawableBuffer.cpp
  dsp/dspObject.cpp
  dsp/envelope.cpp
  dsp/fileBuffer.cpp
  dsp/filters.cpp
  dsp/filters/onePole.cpp
  dsp/filters/lores.cpp
  dsp/filters/reson.cpp
  dsp/filters/stateVariableFilter.cpp
  dsp/filters/allpass.cpp
  dsp/filters/biquadCascade.cpp
  dsp/filters/filterCoefficients.cpp
  dsp/filters/crossover.cpp
  dsp/filters/filterBank.cpp
  dsp/filters/phaseShift.cpp
  dsp/filters/slide.cpp
  dsp/filters/rampSmooth.cpp
  dsp/filters/slewLimiter.cpp
  dsp/filters/filterDesign.cpp
  dsp/filters/filterResponse.cpp
  dsp/filters/filterBands.cpp
  dsp/filters/zPlane.cpp
  dsp/filters/analogFilter.cpp
  dsp/fourier/fft.cpp
  dsp/fourier/mayer.cpp
  dsp/interpolate4.cpp
  dsp/ladderFilter.cpp
  dsp/lfo.cpp
  dsp/math.cpp
  dsp/math_functions.cpp
  dsp/panner.cpp
  dsp/patcherInsert.cpp
  dsp/modules/delay/basicDelay.cpp
  dsp/modules/delay/feedbackDelay.cpp
  dsp/modules/delay/highpassDelay.cpp
  dsp/modules/delay/lowpassDelay.cpp
  dsp/modules/filters/bandpass.cpp
  dsp/modules/filters/highpass.cpp
  dsp/modules/filters/lowpass.cpp
  dsp/modules/filters/sweep.cpp
  dsp/modules/fm/difference.cpp
  dsp/modules/granulator.cpp
  dsp/modules/hilbert.cpp
  dsp/modules/frequencyShifter.cpp
  dsp/modules/chorus.cpp
  dsp/modules/compressor.cpp
  dsp/modules/saturation.cpp
  dsp/modules/normalize.cpp
  dsp/dynamics/lookaheadLimiter.cpp
  dsp/dynamics/multibandCompressor.cpp
  dsp/dynamics/gainFader.cpp
  dsp/modules/morphingReverb.cpp
  dsp/modules/parametricEQ.cpp
  dsp/modules/phaser.cpp
  dsp/modules/plateReverb.cpp
  dsp/modules/ringModulator.cpp
  dsp/modules/sineWave.cpp
  dsp/modules/underWater.cpp
  dsp/fm/fmPatch.cpp
  dsp/fm/fmMatrix.cpp
  dsp/fm/fmVoice.cpp
  dsp/fm/dx7Sysex.cpp
  dsp/fm/msfa/sin.cc
  dsp/fm/msfa/exp2.cc
  dsp/fm/msfa/freqlut.cc
  dsp/fm/msfa/lfo.cc
  dsp/fm/msfa/env.cc
  dsp/fm/msfa/pitchenv.cc
  dsp/fm/msfa/fm_op_kernel.cc
  dsp/fm/msfa/fm_core.cc
  dsp/fm/msfa/dx7note.cc
  dsp/oscillators.cpp
  dsp/generators/phasor.cpp
  dsp/generators/cycle.cpp
  dsp/generators/pinkNoise.cpp
  dsp/generators/bandLimitedRandom.cpp
  dsp/generators/whiteSource.cpp
  dsp/generators/bandLimitedOscillators.cpp
  dsp/generators/wavetableSet.cpp
  dsp/generators/wavetableOscillator.cpp
  dsp/generators/click.cpp
  dsp/generators/kink.cpp
  dsp/generators/oscillatorBank.cpp
  dsp/generators/phaseShapes.cpp
  dsp/generators/sampleCounter.cpp
  dsp/generators/techno.cpp
  dsp/generators/updown.cpp
  dsp/generators/shapeEnvelope.cpp
  dsp/generators/triggeredRamp.cpp
  dsp/generators/phasorRate.cpp
  dsp/generators/phasorSubdiv.cpp
  dsp/generators/phasorStepDiv.cpp
  dsp/generators/phasorSwing.cpp
  dsp/generators/phasorTwist.cpp
  dsp/generators/phasorWhat.cpp
  dsp/generators/phasorWhere.cpp
  dsp/generators/stepCounter.cpp
  dsp/generators/stepFunction.cpp
  dsp/generators/sampleHoldMemory.cpp
  dsp/generators/signalStash.cpp
  dsp/generators/snowfall.cpp
  dsp/generators/pulseTrain.cpp
  dsp/generators/adsr.cpp
  dsp/generators/curveSegments.cpp
  dsp/generators/lineSegments.cpp
  dsp/generators/zigzag.cpp
  dsp/generators/eventSequencer.cpp
  dsp/generators/clockFollower.cpp
  dsp/generators/beatSpan.cpp
  dsp/operators/arithmetic.cpp
  dsp/operators/accumulator.cpp
  dsp/operators/delta.cpp
  dsp/operators/degrade.cpp
  dsp/operators/downsample.cpp
  dsp/operators/overdrive.cpp
  dsp/operators/saturator.cpp
  dsp/operators/fold.cpp
  dsp/operators/scale.cpp
  dsp/analysis/direction.cpp
  dsp/analysis/edgeDetector.cpp
  dsp/analysis/schmittTrigger.cpp
  dsp/analysis/spikeDetector.cpp
  dsp/analysis/zeroCrossing.cpp
  dsp/analysis/peakTracker.cpp
  dsp/analysis/movingAverage.cpp
  dsp/analysis/minMax.cpp
  dsp/analysis/loudnessMeter.cpp
  dsp/analysis/pitchTracker.cpp
  dsp/analysis/sampleCapture.cpp
  dsp/analysis/levelMeter.cpp
  dsp/analysis/scopeCapture.cpp
  dsp/analysis/spectrumAnalyzer.cpp
  dsp/analysis/plotData.cpp
  dsp/operators/compare.cpp
  dsp/operators/trig.cpp
  dsp/operators/rounding.cpp
  dsp/operators/bitwise.cpp
  dsp/operators/units.cpp
  dsp/operators/polar.cpp
  dsp/delay/delayLine.cpp
  dsp/delay/delayTap.cpp
  dsp/delay/comb.cpp
  dsp/delay/sampleDelay.cpp
  dsp/delay/pitchShifter.cpp
  dsp/delay/retune.cpp
  dsp/physical/stringModel.cpp
  dsp/physical/modalResonator.cpp
  dsp/physical/reedModel.cpp
  dsp/drums/drum.cpp
  dsp/drums/kickDrum.cpp
  dsp/drums/snareDrum.cpp
  dsp/drums/tomDrum.cpp
  dsp/drums/hiHat.cpp
  dsp/drums/handClap.cpp
  dsp/oversampling/oversampler.cpp
  dsp/ramp.cpp
  dsp/rawFilters.cpp
  dsp/sample_functions.cpp
  dsp/sampling/nameHolder.cpp
  dsp/sampling/sampleBuffer.cpp
  dsp/sampling/sampleBufferSet.cpp
  dsp/sampling/fileStreamPlayer.cpp
  dsp/sampling/filePlaylist.cpp
  dsp/sampling/sfzSampler.cpp
  dsp/sampling/fileRecorder.cpp
  dsp/sampling/sampleAccess.cpp
  dsp/sampling/tableLookup.cpp
  dsp/sampling/transferLookup.cpp
  dsp/sampling/waveReader.cpp
  dsp/sampling/firFilter.cpp
  dsp/sampling/stutter.cpp
  dsp/sampling/bufferRecorder.cpp
  dsp/sampling/playerOutputs.cpp
  dsp/sampling/bufferPlayer.cpp
  dsp/sampling/groovePlayer.cpp
  dsp/sampling/grainPlayer.cpp
  dsp/sampling/timeStretch.cpp
  dsp/sampling/waveformView.cpp
  dsp/routing/signalSelector.cpp
  dsp/routing/mixMatrix.cpp
  dsp/routing/signalBus.cpp
  dsp/routing/voiceAllocator.cpp
  dsp/spectral/streamingFft.cpp
  dsp/spectral/stft.cpp
  dsp/spectral/vectral.cpp
  dsp/spectral/frameDelta.cpp
  dsp/spectral/frameAverage.cpp
  dsp/spectral/frameList.cpp
  dsp/spectral/spectralPitchShift.cpp
  dsp/spectral/spectralFreqShift.cpp
  dsp/sfzModel.cpp
  dsp/wavetable.cpp
  implementations/listenerImplementation.cpp
  implementations/logImplementation.cpp
  internal/abstractSoundFile.cpp
  # Processor topology: render worker sizing and placement (issue #862).
  internal/cpuTopology.cpp
  internal/customFileReader.cpp
  internal/global.cpp
  internal/insertSlot.cpp
  internal/lsfSoundfile.cpp
  internal/namedBus.cpp
  # The real-time on-ramp to the engine log (issue #546): what `.print` pushes
  # onto from a render thread and system::update() drains on the control one.
  internal/rtLogQueue.cpp
  # The task-graph render scheduler (issue #859).
  internal/renderScheduler.cpp
  internal/reverbDSP.cpp
  internal/settings.cpp
  internal/thread.cpp
  # OS-visible thread names (issue #1259).
  internal/threadName.cpp
  internal/threadPool.cpp
  internal/time.cpp
  internal/underWaterEffect.cpp
  internal/virtualFinder.cpp
  midi/midifile.cpp
  midi/midifileImplementation.cpp
  midi/midifileManager.cpp
  music/chord.cpp
  music/note.cpp
  music/pNote.cpp
  music/motif/motifImplementation.cpp
  music/motif/motifInterface.cpp
  music/motif/motifManager.cpp
  music/scale/scaleImplementation.cpp
  music/scale/scaleInterface.cpp
  music/scale/scaleManager.cpp
  patcher/analysis/dChange.cpp
  patcher/analysis/dEdge.cpp
  patcher/analysis/dSnapshot.cpp
  patcher/analysis/dStepCounter.cpp
  patcher/analysis/dThresh.cpp
  patcher/analysis/dSpike.cpp
  patcher/analysis/dZerox.cpp
  patcher/analysis/dPeakamp.cpp
  patcher/analysis/dAverage.cpp
  patcher/analysis/dAvg.cpp
  patcher/analysis/dMinmax.cpp
  patcher/analysis/dLoudness.cpp
  patcher/analysis/dFzero.cpp
  patcher/analysis/dCapture.cpp
  patcher/analysis/dScope.cpp
  patcher/analysis/dSpectroscope.cpp
  patcher/analysis/dPlot.cpp
  patcher/analysis/dMeter.cpp
  patcher/analysis/dLevelmeter.cpp
  patcher/analysis/dGridmeter.cpp
  patcher/analysis/dNumber.cpp
  patcher/analysis/dWhat.cpp
  patcher/analysis/dWhere.cpp
  patcher/delay/dTapin.cpp
  patcher/delay/dTapout.cpp
  patcher/delay/dComb.cpp
  patcher/delay/dDelay.cpp
  patcher/delay/dTeeth.cpp
  patcher/delay/dPitchshift.cpp
  patcher/delay/dRetune.cpp
  patcher/dynamics/dNormalize.cpp
  patcher/dynamics/dLimi.cpp
  patcher/dynamics/dPeaklim.cpp
  patcher/dynamics/dComp.cpp
  patcher/dynamics/dMultiband.cpp
  patcher/dynamics/dGain.cpp
  patcher/sampling/bufferBinding.cpp
  patcher/sampling/bufferMessage.cpp
  patcher/sampling/dBuffer.cpp
  patcher/sampling/dPolybuffer.cpp
  patcher/sampling/dSfplay.cpp
  patcher/sampling/dSflist.cpp
  patcher/sampling/dPlaylist.cpp
  patcher/sampling/dSfizz.cpp
  patcher/sampling/dSfrecord.cpp
  patcher/sampling/dInfo.cpp
  patcher/sampling/dPeek.cpp
  patcher/sampling/dPoke.cpp
  patcher/sampling/dIndex.cpp
  patcher/sampling/dTable.cpp
  patcher/sampling/dLookup.cpp
  patcher/sampling/dWave.cpp
  patcher/sampling/dBuffir.cpp
  patcher/sampling/dStutter.cpp
  patcher/sampling/dRecord.cpp
  patcher/sampling/dPlay.cpp
  patcher/sampling/dGroove.cpp
  patcher/sampling/dGrains.cpp
  patcher/sampling/dPhaseGroove.cpp
  patcher/sampling/dSfinfo.cpp
  patcher/sampling/dStretch.cpp
  patcher/sampling/dWaveform.cpp
  patcher/routing/selectorControl.cpp
  patcher/routing/dGate.cpp
  patcher/routing/dSelector.cpp
  patcher/routing/matrixControl.cpp
  patcher/routing/dMatrix.cpp
  patcher/routing/dTypeRoute.cpp
  patcher/routing/signalBusPort.cpp
  patcher/spectral/dFft.cpp
  patcher/spectral/dPfft.cpp
  patcher/spectral/dVectral.cpp
  patcher/spectral/dFrameDelta.cpp
  patcher/spectral/dFrameAverage.cpp
  patcher/spectral/dFrame.cpp
  patcher/spectral/dGizmo.cpp
  patcher/spectral/dFbinshift.cpp
  patcher/routing/dSend.cpp
  patcher/routing/dReceive.cpp
  patcher/filters/dVcf.cpp
  patcher/filters/dSah.cpp
  patcher/filters/dSash.cpp
  patcher/filters/dStash.cpp
  patcher/filters/dOnePole.cpp
  patcher/filters/dLores.cpp
  patcher/filters/dReson.cpp
  patcher/filters/dSvf.cpp
  patcher/filters/dVafilter.cpp
  patcher/filters/dBiquad.cpp
  patcher/filters/dAllpass.cpp
  patcher/filters/dCascade.cpp
  patcher/filters/dFiltercoeff.cpp
  patcher/filters/dCross.cpp
  patcher/filters/dFffb.cpp
  patcher/filters/dHilbert.cpp
  patcher/filters/dFreqshift.cpp
  patcher/filters/dPhaseshift.cpp
  patcher/filters/dSlide.cpp
  patcher/filters/dRampsmooth.cpp
  patcher/filters/dDeltaclip.cpp
  patcher/filters/gFilterdesign.cpp
  patcher/filters/gFilterdetail.cpp
  patcher/filters/dFiltergraph.cpp
  patcher/filters/dZplane.cpp
  patcher/filters/pBandpass.cpp
  patcher/filters/pHighpass.cpp
  patcher/filters/pLowpass.cpp
  patcher/generatorObjects/dNoise.cpp
  patcher/generatorObjects/dPink.cpp
  patcher/generatorObjects/dRand.cpp
  patcher/generatorObjects/dSaw.cpp
  patcher/generatorObjects/dRect.cpp
  patcher/generatorObjects/dTri.cpp
  patcher/generatorObjects/dClick.cpp
  patcher/generatorObjects/dKink.cpp
  patcher/generatorObjects/dOscbank.cpp
  patcher/generatorObjects/oscillatorBankControl.cpp
  patcher/generatorObjects/dPhaseShapes.cpp
  patcher/generatorObjects/dCount.cpp
  patcher/generatorObjects/dTechno.cpp
  patcher/generatorObjects/dUpdown.cpp
  patcher/generatorObjects/dShape.cpp
  patcher/generatorObjects/dRamp.cpp
  patcher/generatorObjects/dRate.cpp
  patcher/generatorObjects/dSubdiv.cpp
  patcher/generatorObjects/dStepDiv.cpp
  patcher/generatorObjects/dStepFun.cpp
  patcher/generatorObjects/dSwing.cpp
  patcher/generatorObjects/dTwist.cpp
  patcher/generatorObjects/dSnowfall.cpp
  patcher/generatorObjects/dTrain.cpp
  patcher/generatorObjects/dAdsr.cpp
  patcher/generatorObjects/dCurve.cpp
  patcher/generatorObjects/dZigzag.cpp
  patcher/generatorObjects/dSeq.cpp
  patcher/generatorObjects/dSync.cpp
  patcher/generatorObjects/dString.cpp
  patcher/generatorObjects/dWavetable.cpp
  patcher/generatorObjects/dModal.cpp
  patcher/generatorObjects/dReed.cpp
  patcher/generatorObjects/dDrums.cpp
  patcher/generatorObjects/dPhasor.cpp
  patcher/generatorObjects/dCycle.cpp
  patcher/generatorObjects/pSine.cpp
  patcher/generatorObjects/dSig.cpp
  patcher/genericObjects/gAffix.cpp
  patcher/genericObjects/gBag.cpp
  patcher/genericObjects/gBangBang.cpp
  patcher/genericObjects/gBondo.cpp
  patcher/genericObjects/gBucket.cpp
  patcher/genericObjects/gBuddy.cpp
  patcher/genericObjects/gCapture.cpp
  patcher/genericObjects/gCase.cpp
  patcher/genericObjects/gCharCode.cpp
  patcher/genericObjects/gColl.cpp
  patcher/genericObjects/gArray.cpp
  patcher/genericObjects/gArrayAt.cpp
  patcher/genericObjects/gArrayLength.cpp
  patcher/genericObjects/gArrayEnds.cpp
  patcher/genericObjects/gArrayPosition.cpp
  patcher/genericObjects/gArrayFind.cpp
  patcher/genericObjects/gArrayIndexMap.cpp
  patcher/genericObjects/gArrayPermute.cpp
  patcher/genericObjects/gArraySort.cpp
  patcher/genericObjects/gArrayStats.cpp
  patcher/genericObjects/gArraySlice.cpp
  patcher/genericObjects/gArraySetOps.cpp
  patcher/genericObjects/gArrayConcat.cpp
  patcher/genericObjects/gArrayFill.cpp
  patcher/genericObjects/gArrayFlatten.cpp
  patcher/genericObjects/gArrayConvert.cpp
  patcher/genericObjects/arrayParser.cpp
  patcher/genericObjects/gArrayDeserialize.cpp
  patcher/genericObjects/gArrayIter.cpp
  patcher/genericObjects/gArrayGroup.cpp
  patcher/genericObjects/gArrayReplace.cpp
  patcher/genericObjects/gArrayRegexp.cpp
  patcher/genericObjects/gArrayRoutepass.cpp
  patcher/genericObjects/gArrayRandom.cpp
  patcher/genericObjects/gArrayStream.cpp
  patcher/genericObjects/gArrayThin.cpp
  patcher/genericObjects/gArrayTuplewise.cpp
  patcher/genericObjects/gArrayWrap.cpp
  patcher/genericObjects/gArrayExpr.cpp
  patcher/genericObjects/gArrayCompare.cpp
  patcher/genericObjects/gCombine.cpp
  patcher/genericObjects/gCycle.cpp
  patcher/genericObjects/gDecode.cpp
  patcher/genericObjects/dictParser.cpp
  patcher/genericObjects/gDict.cpp
  patcher/genericObjects/gDictCompare.cpp
  patcher/genericObjects/gDictDeserialize.cpp
  patcher/genericObjects/gDictGroup.cpp
  patcher/genericObjects/gDictIter.cpp
  patcher/genericObjects/gDictJoin.cpp
  patcher/genericObjects/gDictPack.cpp
  patcher/genericObjects/gDictPrint.cpp
  patcher/genericObjects/gDictRoute.cpp
  patcher/genericObjects/gDictSerialize.cpp
  patcher/genericObjects/gDictSlice.cpp
  patcher/genericObjects/gDictStrip.cpp
  patcher/genericObjects/gDictUnpack.cpp
  patcher/genericObjects/gForward.cpp
  patcher/genericObjects/gFunbuff.cpp
  patcher/genericObjects/gFunnel.cpp
  patcher/genericObjects/gGate.cpp
  patcher/genericObjects/gIf.cpp
  # Subpatchers (issue #545): the `patcher` façade and its `.inlet` / `.outlet`
  # boundary. The façade has no pins and no Calculate; the boundary objects are
  # pass-throughs. Everything that makes nesting work — resolving a façade pin
  # to a boundary object, the containment subtree, the serialised container id —
  # lives in patcherImplementation, and none of it is on the audio thread.
  # `~inlet` / `~outlet` (issue #764) are the audio-rate half of that boundary:
  # the same pass-through forwarding a buffer *pointer*, so a signal crossing a
  # subpatcher costs one Calculate and one send and copies nothing.
  patcher/genericObjects/dInlet.cpp
  patcher/genericObjects/dOutlet.cpp
  patcher/genericObjects/gInlet.cpp
  # `.loadbang` / `.loadmess` (issue #547): one inlet and one outlet each, no
  # device and no state beyond the stored message. The lifecycle hook they hang
  # off lives in patcherImplementation.
  patcher/genericObjects/gLoadbang.cpp
  patcher/genericObjects/gLoadmess.cpp
  patcher/genericObjects/gMatch.cpp
  patcher/genericObjects/gMatrix.cpp
  patcher/genericObjects/gMtr.cpp
  patcher/genericObjects/gNext.cpp
  patcher/genericObjects/gOneBang.cpp
  patcher/genericObjects/gParam.cpp
  patcher/genericObjects/dParam.cpp
  patcher/genericObjects/gOutlet.cpp
  patcher/genericObjects/gPrint.cpp
  patcher/genericObjects/gQlist.cpp
  patcher/genericObjects/gReceive.cpp
  patcher/genericObjects/gRegexEngine.cpp
  patcher/genericObjects/gRegexp.cpp
  patcher/genericObjects/gRoute.cpp
  patcher/genericObjects/gRoutePass.cpp
  patcher/genericObjects/gRouter.cpp
  patcher/genericObjects/gSel.cpp
  patcher/genericObjects/gSend.cpp
  patcher/genericObjects/gSeq.cpp
  patcher/genericObjects/gSpell.cpp
  patcher/genericObjects/gSpray.cpp
  patcher/genericObjects/gSprintf.cpp
  patcher/genericObjects/gSubpatcher.cpp
  patcher/genericObjects/gSubstitute.cpp
  patcher/genericObjects/gSwitch.cpp
  patcher/genericObjects/gSymbol.cpp
  patcher/genericObjects/gTable.cpp
  patcher/genericObjects/gTextfile.cpp
  patcher/genericObjects/gTrigger.cpp
  patcher/genericObjects/gUzi.cpp
  patcher/genericObjects/gValue.cpp
  patcher/genericObjects/gPack.cpp
  patcher/genericObjects/gUnpack.cpp
  patcher/genericObjects/gZl.cpp
  patcher/genericObjects/gJoin.cpp
  patcher/genericObjects/gUnjoin.cpp
  patcher/genericObjects/gIter.cpp
  patcher/genericObjects/gListFunnel.cpp
  patcher/genericObjects/pAdc.cpp
  patcher/genericObjects/pAudioIO.cpp
  patcher/genericObjects/pBegin.cpp
  patcher/genericObjects/pDac.cpp
  patcher/genericObjects/pDspStatus.cpp
  patcher/genericObjects/pLine.cpp
  patcher/genericObjects/pMute.cpp
  patcher/genericObjects/dPoly.cpp
  patcher/genericObjects/pPass.cpp
  patcher/guiObjects/gButton.cpp
  patcher/guiObjects/gDial.cpp
  patcher/guiObjects/gFloat.cpp
  patcher/guiObjects/gFunction.cpp
  patcher/guiObjects/gIncDec.cpp
  patcher/guiObjects/gInt.cpp
  patcher/guiObjects/gItemList.cpp
  patcher/guiObjects/gKSlider.cpp
  patcher/guiObjects/gLabelSwitch.cpp
  patcher/guiObjects/gList.cpp
  patcher/guiObjects/gMatrixCtrl.cpp
  patcher/guiObjects/gMessage.cpp
  patcher/guiObjects/gMultiSlider.cpp
  patcher/guiObjects/gNSlider.cpp
  patcher/guiObjects/gNodes.cpp
  patcher/guiObjects/gPreset.cpp
  patcher/guiObjects/gRSlider.cpp
  patcher/guiObjects/gSlider.cpp
  patcher/guiObjects/gText.cpp
  patcher/guiObjects/gTextEdit.cpp
  patcher/guiObjects/gToggle.cpp
  patcher/guiObjects/gXYSlider.cpp
  patcher/inlet.cpp
  patcher/math/dAdd.cpp
  patcher/math/dClip.cpp
  patcher/math/dDivide.cpp
  patcher/math/dReverseSubstract.cpp
  patcher/math/dReverseDivide.cpp
  patcher/math/dModulo.cpp
  patcher/math/dPlusEquals.cpp
  patcher/math/dDelta.cpp
  patcher/math/dDegrade.cpp
  patcher/math/dDownsample.cpp
  patcher/math/dOverdrive.cpp
  patcher/math/dSaturate.cpp
  patcher/math/dPong.cpp
  patcher/math/dScale.cpp
  patcher/math/dCompare.cpp
  patcher/math/dTrig.cpp
  patcher/math/dSignalMath.cpp
  patcher/math/dBitwise.cpp
  patcher/math/dConvert.cpp
  patcher/math/dPolar.cpp
  patcher/math/dMultiply.cpp
  patcher/math/dSubstract.cpp
  patcher/math/gAccum.cpp
  patcher/math/gAdd.cpp
  patcher/math/gAnal.cpp
  patcher/math/gAtan2.cpp
  patcher/math/gBitwise.cpp
  patcher/math/gChange.cpp
  patcher/math/gTogEdge.cpp
  patcher/math/gClip.cpp
  patcher/math/gCompare.cpp
  patcher/math/gCounter.cpp
  patcher/math/gDbConvert.cpp
  patcher/math/gDecide.cpp
  patcher/math/gDivide.cpp
  patcher/math/gDrunk.cpp
  patcher/math/gExpr.cpp
  patcher/math/gExprEval.cpp
  patcher/math/gExtremum.cpp
  patcher/math/gHisto.cpp
  patcher/math/gIntDiv.cpp
  patcher/math/gLinedrive.cpp
  patcher/math/gMean.cpp
  patcher/math/gMultiply.cpp
  patcher/math/gPast.cpp
  patcher/math/gPolar.cpp
  patcher/math/gPong.cpp
  patcher/math/gProb.cpp
  patcher/math/gPow.cpp
  patcher/math/gRandom.cpp
  patcher/math/gReverse.cpp
  patcher/math/gRound.cpp
  patcher/math/gRunningExtremum.cpp
  patcher/math/gScale.cpp
  patcher/math/gSlide.cpp
  patcher/math/gSplit.cpp
  patcher/math/gSubstract.cpp
  patcher/math/gSwap.cpp
  patcher/math/gTrig.cpp
  patcher/math/gUnaryMath.cpp
  patcher/math/gUrn.cpp
  patcher/math/gVexpr.cpp
  patcher/math/gZmap.cpp
  patcher/math/pFrequencyToMidi.cpp
  patcher/math/pMidiToFrequency.cpp
  patcher/outlet.cpp
  patcher/parameters.cpp
  patcher/patcher.cpp
  patcher/patcherImplementation.cpp
  patcher/voiceSource.cpp
  patcher/coldInt.cpp
  patcher/coldOnce.cpp
  patcher/coldText.cpp
  patcher/openEvent.cpp
  patcher/sendTexts.cpp
  patcher/pHandle.cpp
  patcher/pObject.cpp
  patcher/pRegistry.cpp
  patcher/textSender.cpp
  patcher/storeLock.cpp
  patcher/textTurns.cpp
  patcher/waitingQueue.cpp
  patcher/io/fileBacklog.cpp
  patcher/io/fileScheduler.cpp
  patcher/time/clockBridge.cpp
  patcher/time/signalClock.cpp
  patcher/time/gClocker.cpp
  patcher/time/gDelay.cpp
  patcher/time/gLine.cpp
  patcher/time/gMetro.cpp
  patcher/time/gPipe.cpp
  patcher/time/gRateLimit.cpp
  patcher/time/gTempo.cpp
  patcher/time/gThresh.cpp
  patcher/time/gTimepoint.cpp
  patcher/time/gTimer.cpp
  patcher/time/gSetClock.cpp
  patcher/time/gTranslate.cpp
  patcher/time/gTransport.cpp
  patcher/time/gWhen.cpp
  patcher/time/messageScheduler.cpp
  patcher/time/TimerThread.cpp
  patcher/time/timerBridge.cpp
  player/playerImplementation.cpp
  player/playerInterface.cpp
  player/playerManager.cpp
  reverb/reverbImplementation.cpp
  reverb/reverbInterface.cpp
  reverb/reverbManager.cpp
  reverb/reverbPresets.cpp
  sound/soundImplementation.cpp
  sound/soundInterface.cpp
  sound/soundManager.cpp
  synth/componentDrift.cpp
  synth/sineVoice.cpp
  synth/stringVoice.cpp
  synth/modalVoice.cpp
  synth/reedVoice.cpp
  synth/wavetableVoice.cpp
  synth/drumVoice.cpp
  synth/granularVoice.cpp
  synth/matrixFmVoice.cpp
  synth/vaADSR.cpp
  synth/vaVoice.cpp
  synth/residentSample.cpp
  synth/sampleFile.cpp
  synth/samplePlan.cpp
  synth/sampleStream.cpp
  synth/samplerVoice.cpp
  synth/patcherVoice.cpp
  synth/positionHandlers.cpp
  synth/synthImplementation.cpp
  synth/synthInterface.cpp
  synth/synthManager.cpp
  synth/synthReleaseQueue.cpp
  synth/voiceFactory.cpp
  synth/voiceParameters.cpp
  utils/fileFunctions.cpp
  utils/interpolators.cpp
  utils/vector.cpp
  # AudioTest.cpp was commented out in the original CMakeLists.txt but
  # system.cpp calls YSE::INTERNAL::Test() unconditionally on every platform
  # (issue #570), so the DLL fails to link without it.
  internal/AudioTest.cpp
  # The patcher MIDI senders. Registered unconditionally in pRegistry.cpp and,
  # since issue #746, compiled unconditionally too: they format bytes onto a
  # list outlet and open no device, so none of them carries a platform guard.
  patcher/midi/mMidiBendOut.cpp
  patcher/midi/mMidiChannelPressure.cpp
  # The MIDI codec pair (issue #530) opens no device, so unlike mMidiIn.cpp it
  # belongs in the unconditional list.
  patcher/midi/mMidiCodec.cpp
  # `.midiflush` (issue #537) is unconditional for the same reason: it reads
  # bytes off an inlet and writes bytes to an outlet, and opens no device.
  patcher/midi/mMidiFlush.cpp
  # `.makenote` (issue #538) is unconditional too: it emits ints on two outlets
  # and opens no device.
  patcher/midi/mMakeNote.cpp
  # `.stripnote` (issue #539) is unconditional for the same reason: two int
  # inlets, two int outlets, no device.
  patcher/midi/mStripNote.cpp
  # `.flush` (issue #540) is unconditional for the same reason once more: it
  # reads a pitch and a velocity off two inlets and writes them to two outlets,
  # and opens no device.
  patcher/midi/mFlush.cpp
  # `.sustain` (issue #541) is unconditional once more: three int inlets, two int
  # outlets, no device.
  patcher/midi/mSustain.cpp
  # `.poly` (issue #542) is unconditional once more: two int inlets, three int
  # outlets and a list outlet, no device.
  patcher/midi/mPoly.cpp
  # `.borax` (issue #543) is unconditional once more: three inlets, seven int
  # outlets and two float ones, no device.
  patcher/midi/mBorax.cpp
  # `.offer` (issue #544) is unconditional once more: two int inlets, one int
  # outlet, no device.
  patcher/midi/mOffer.cpp
  patcher/midi/mMidiControl.cpp
  # The system-exclusive pair (issue #531). Unconditional like the codec above:
  # `.sxformat` opens no device, and the `.sysexin` half of the file carries its
  # own `#if YSE_ENABLE_MIDI_DEVICE`.
  patcher/midi/mSysEx.cpp
  patcher/midi/sendingScope.cpp
  patcher/midi/mMidiNoteOff.cpp
  patcher/midi/mMidiNoteOn.cpp
  # mMidiOut is the one sender that holds a device port. It stays in the
  # unconditional list because the TU carries its own `#if YSE_ENABLE_MIDI_DEVICE`
  # and compiles to an empty object file where the backend is off.
  patcher/midi/mMidiOut.cpp
  patcher/midi/mMidiPolyPressure.cpp
  patcher/midi/mMidiProgramChange.cpp
  # The extended-precision senders (issue #533), unguarded like the rest.
  patcher/midi/mMidiXOut.cpp
  # The parameter-number senders (issue #534), likewise: they format control
  # changes onto a list outlet and open no device.
  patcher/midi/mMidiRpnOut.cpp
  # The MPE family (issue #535). Unconditional for the same reason the codec
  # pair is: two of the three format bytes onto a list outlet and the third
  # decodes bytes off an inlet, so none of them touches a backend.
  patcher/midi/mMpe.cpp
  # The note of a patch that plays as a synth voice (issue #1479).
  patcher/midi/mVoice.cpp
  # midiNote is a plain data class with no platform dependencies.
  midi/midiNote.cpp
)

# MIDI device backend (RtMidi-backed). Gated behind YSE_ENABLE_MIDI_DEVICE
# (default ON on Windows/Linux, OFF on Android/Mac). The sources still carry
# a `#if YSE_ENABLE_MIDI_DEVICE` guard so accidental inclusion produces empty
# TUs, but the canonical path adds them only when the option is ON.
if(YSE_ENABLE_MIDI_DEVICE)
  list(APPEND YSE_SRCS
    midi/midiDeviceManager.cpp
    # Which ALSA clients are connected to a port (issue #1429). Empty off Linux.
    midi/alsaConnections.cpp
    # The same for JACK ports (issue #1433).
    midi/jackConnections.cpp
    midi/device.cpp
    # Clip-transport external MIDI-out sender thread (issue #350).
    midi/midiOutSender.cpp
    # Patcher MIDI-input fan-out: RtMidi thread -> per-object lock-free queue
    # (issue #529). Both this and the patcher objects that drain it need the
    # device backend, so unlike the mMidi* senders they are added here rather
    # than unconditionally.
    midi/midiInHub.cpp
    patcher/midi/mMidiIn.cpp
    # The extended-precision input objects (issue #533) are built on that
    # family and need the same backend.
    patcher/midi/mMidiXIn.cpp
    # The parameter-number input objects (issue #534) are built on it too.
    patcher/midi/mMidiRpnIn.cpp
    # `.midiinfo` (issue #536) opens no port but enumerates them, which is the
    # same backend and so the same gate. Its background rescan (issue #757)
    # lives beside it and is the only other caller of the enumeration.
    patcher/midi/mMidiInfo.cpp
    patcher/midi/midiPortScanner.cpp
    # `.midiout`'s deferred port open (issue #759) lives beside them: it is the
    # only other caller of the device backend from a patcher message handler,
    # and like the scanner it exists to keep that call off the calling thread.
    patcher/midi/midiPortOpener.cpp
  )
endif()

# Embedded-CPython script runtime (issue #124). Only compiled when the option
# is ON; the TU also carries an internal `#if YSE_ENABLE_PYTHON` guard so an
# accidental inclusion produces an empty object file.
if(YSE_ENABLE_PYTHON)
  list(APPEND YSE_SRCS
    python/scriptRuntime.cpp
    python/yse_module.cpp
  )
endif()

# ── Source-file-scoped warning suppressions ───────────────────────────────────
# The dsp/fm/msfa/ files are ported verbatim from music-synthesizer-for-android
# (Apache-2.0, see NOTICE). They are treated like vendored third-party code:
# suppress compiler warnings rather than patching upstream style, and they are
# kept out of the clang-tidy pass (yse.py analyze globs *.cpp only, and these
# are *.cc). Issue #176.
set_source_files_properties(
  dsp/fm/msfa/sin.cc
  dsp/fm/msfa/exp2.cc
  dsp/fm/msfa/freqlut.cc
  dsp/fm/msfa/lfo.cc
  dsp/fm/msfa/env.cc
  dsp/fm/msfa/pitchenv.cc
  dsp/fm/msfa/fm_op_kernel.cc
  dsp/fm/msfa/fm_core.cc
  dsp/fm/msfa/dx7note.cc
  PROPERTIES COMPILE_FLAGS "-w"
)

# Patcher objects implement a common inlet/thread/message/value interface where
# many overrides intentionally leave some parameters unused.  Suppress
# -Wunused-parameter and the two vendored json.hpp pedantic warnings for all
# patcher TUs rather than touching every .cpp file.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(PATCHER_SUPPRESS "-Wno-unused-parameter -Wno-deprecated-literal-operator -Wno-tautological-overlap-compare")
else()
  set(PATCHER_SUPPRESS "-Wno-unused-parameter")
endif()
set_source_files_properties(
  patcher/patcher.cpp
  patcher/patcherImplementation.cpp
  patcher/voiceSource.cpp
  patcher/coldInt.cpp
  patcher/coldOnce.cpp
  patcher/coldText.cpp
  patcher/openEvent.cpp
  patcher/sendTexts.cpp
  patcher/pObject.cpp
  patcher/pHandle.cpp
  patcher/pRegistry.cpp
  patcher/inlet.cpp
  patcher/outlet.cpp
  patcher/textSender.cpp
  patcher/storeLock.cpp
  patcher/textTurns.cpp
  patcher/waitingQueue.cpp
  patcher/parameters.cpp
  patcher/analysis/dChange.cpp
  patcher/analysis/dEdge.cpp
  patcher/analysis/dSnapshot.cpp
  patcher/analysis/dStepCounter.cpp
  patcher/analysis/dThresh.cpp
  patcher/analysis/dSpike.cpp
  patcher/analysis/dZerox.cpp
  patcher/analysis/dPeakamp.cpp
  patcher/analysis/dAverage.cpp
  patcher/analysis/dAvg.cpp
  patcher/analysis/dMinmax.cpp
  patcher/analysis/dLoudness.cpp
  patcher/analysis/dFzero.cpp
  patcher/analysis/dCapture.cpp
  patcher/analysis/dScope.cpp
  patcher/analysis/dSpectroscope.cpp
  patcher/analysis/dPlot.cpp
  patcher/analysis/dMeter.cpp
  patcher/analysis/dLevelmeter.cpp
  patcher/analysis/dGridmeter.cpp
  patcher/analysis/dNumber.cpp
  patcher/analysis/dWhat.cpp
  patcher/analysis/dWhere.cpp
  patcher/delay/dTapin.cpp
  patcher/delay/dTapout.cpp
  patcher/delay/dComb.cpp
  patcher/delay/dDelay.cpp
  patcher/delay/dTeeth.cpp
  patcher/delay/dPitchshift.cpp
  patcher/delay/dRetune.cpp
  patcher/dynamics/dNormalize.cpp
  patcher/dynamics/dLimi.cpp
  patcher/dynamics/dPeaklim.cpp
  patcher/dynamics/dComp.cpp
  patcher/dynamics/dMultiband.cpp
  patcher/dynamics/dGain.cpp
  patcher/sampling/bufferBinding.cpp
  patcher/sampling/bufferMessage.cpp
  patcher/sampling/dBuffer.cpp
  patcher/sampling/dPolybuffer.cpp
  patcher/sampling/dSfplay.cpp
  patcher/sampling/dSflist.cpp
  patcher/sampling/dPlaylist.cpp
  patcher/sampling/dSfizz.cpp
  patcher/sampling/dSfrecord.cpp
  patcher/sampling/dInfo.cpp
  patcher/sampling/dPeek.cpp
  patcher/sampling/dPoke.cpp
  patcher/sampling/dIndex.cpp
  patcher/sampling/dTable.cpp
  patcher/sampling/dLookup.cpp
  patcher/sampling/dWave.cpp
  patcher/sampling/dBuffir.cpp
  patcher/sampling/dStutter.cpp
  patcher/sampling/dRecord.cpp
  patcher/sampling/dPlay.cpp
  patcher/sampling/dGroove.cpp
  patcher/sampling/dGrains.cpp
  patcher/sampling/dPhaseGroove.cpp
  patcher/sampling/dSfinfo.cpp
  patcher/sampling/dStretch.cpp
  patcher/sampling/dWaveform.cpp
  patcher/routing/selectorControl.cpp
  patcher/routing/dGate.cpp
  patcher/routing/dSelector.cpp
  patcher/routing/matrixControl.cpp
  patcher/routing/dMatrix.cpp
  patcher/routing/dTypeRoute.cpp
  patcher/routing/signalBusPort.cpp
  patcher/spectral/dFft.cpp
  patcher/spectral/dPfft.cpp
  patcher/spectral/dVectral.cpp
  patcher/spectral/dFrameDelta.cpp
  patcher/spectral/dFrameAverage.cpp
  patcher/spectral/dFrame.cpp
  patcher/spectral/dGizmo.cpp
  patcher/spectral/dFbinshift.cpp
  patcher/routing/dSend.cpp
  patcher/routing/dReceive.cpp
  patcher/filters/dVcf.cpp
  patcher/filters/dSah.cpp
  patcher/filters/dSash.cpp
  patcher/filters/dStash.cpp
  patcher/filters/dOnePole.cpp
  patcher/filters/dLores.cpp
  patcher/filters/dReson.cpp
  patcher/filters/dSvf.cpp
  patcher/filters/dVafilter.cpp
  patcher/filters/dBiquad.cpp
  patcher/filters/dAllpass.cpp
  patcher/filters/dCascade.cpp
  patcher/filters/dFiltercoeff.cpp
  patcher/filters/dCross.cpp
  patcher/filters/dFffb.cpp
  patcher/filters/dHilbert.cpp
  patcher/filters/dFreqshift.cpp
  patcher/filters/dPhaseshift.cpp
  patcher/filters/dSlide.cpp
  patcher/filters/dRampsmooth.cpp
  patcher/filters/dDeltaclip.cpp
  patcher/filters/gFilterdesign.cpp
  patcher/filters/gFilterdetail.cpp
  patcher/filters/dFiltergraph.cpp
  patcher/filters/dZplane.cpp
  patcher/filters/pBandpass.cpp
  patcher/filters/pHighpass.cpp
  patcher/filters/pLowpass.cpp
  patcher/generatorObjects/dNoise.cpp
  patcher/generatorObjects/dPink.cpp
  patcher/generatorObjects/dRand.cpp
  patcher/generatorObjects/dSaw.cpp
  patcher/generatorObjects/dRect.cpp
  patcher/generatorObjects/dTri.cpp
  patcher/generatorObjects/dClick.cpp
  patcher/generatorObjects/dKink.cpp
  patcher/generatorObjects/dOscbank.cpp
  patcher/generatorObjects/oscillatorBankControl.cpp
  patcher/generatorObjects/dPhaseShapes.cpp
  patcher/generatorObjects/dCount.cpp
  patcher/generatorObjects/dTechno.cpp
  patcher/generatorObjects/dUpdown.cpp
  patcher/generatorObjects/dShape.cpp
  patcher/generatorObjects/dRamp.cpp
  patcher/generatorObjects/dRate.cpp
  patcher/generatorObjects/dSubdiv.cpp
  patcher/generatorObjects/dStepDiv.cpp
  patcher/generatorObjects/dStepFun.cpp
  patcher/generatorObjects/dSwing.cpp
  patcher/generatorObjects/dTwist.cpp
  patcher/generatorObjects/dSnowfall.cpp
  patcher/generatorObjects/dTrain.cpp
  patcher/generatorObjects/dAdsr.cpp
  patcher/generatorObjects/dCurve.cpp
  patcher/generatorObjects/dZigzag.cpp
  patcher/generatorObjects/dSeq.cpp
  patcher/generatorObjects/dSync.cpp
  patcher/generatorObjects/dString.cpp
  patcher/generatorObjects/dWavetable.cpp
  patcher/generatorObjects/dModal.cpp
  patcher/generatorObjects/dReed.cpp
  patcher/generatorObjects/dDrums.cpp
  patcher/generatorObjects/dPhasor.cpp
  patcher/generatorObjects/dCycle.cpp
  patcher/generatorObjects/pSine.cpp
  patcher/generatorObjects/dSig.cpp
  patcher/genericObjects/gAffix.cpp
  patcher/genericObjects/gBag.cpp
  patcher/genericObjects/gBangBang.cpp
  patcher/genericObjects/gBondo.cpp
  patcher/genericObjects/gBucket.cpp
  patcher/genericObjects/gBuddy.cpp
  patcher/genericObjects/gCapture.cpp
  patcher/genericObjects/gCase.cpp
  patcher/genericObjects/gCharCode.cpp
  patcher/genericObjects/gColl.cpp
  patcher/genericObjects/gArray.cpp
  patcher/genericObjects/gArrayAt.cpp
  patcher/genericObjects/gArrayLength.cpp
  patcher/genericObjects/gArrayEnds.cpp
  patcher/genericObjects/gArrayPosition.cpp
  patcher/genericObjects/gArrayFind.cpp
  patcher/genericObjects/gArrayIndexMap.cpp
  patcher/genericObjects/gArrayPermute.cpp
  patcher/genericObjects/gArraySort.cpp
  patcher/genericObjects/gArrayStats.cpp
  patcher/genericObjects/gArraySlice.cpp
  patcher/genericObjects/gArraySetOps.cpp
  patcher/genericObjects/gArrayConcat.cpp
  patcher/genericObjects/gArrayFill.cpp
  patcher/genericObjects/gArrayFlatten.cpp
  patcher/genericObjects/gArrayConvert.cpp
  patcher/genericObjects/arrayParser.cpp
  patcher/genericObjects/gArrayDeserialize.cpp
  patcher/genericObjects/gArrayIter.cpp
  patcher/genericObjects/gArrayGroup.cpp
  patcher/genericObjects/gArrayReplace.cpp
  patcher/genericObjects/gArrayRegexp.cpp
  patcher/genericObjects/gArrayRoutepass.cpp
  patcher/genericObjects/gArrayRandom.cpp
  patcher/genericObjects/gArrayStream.cpp
  patcher/genericObjects/gArrayThin.cpp
  patcher/genericObjects/gArrayTuplewise.cpp
  patcher/genericObjects/gArrayWrap.cpp
  patcher/genericObjects/gArrayExpr.cpp
  patcher/genericObjects/gArrayCompare.cpp
  patcher/genericObjects/gCombine.cpp
  patcher/genericObjects/gCycle.cpp
  patcher/genericObjects/gDecode.cpp
  patcher/genericObjects/dictParser.cpp
  patcher/genericObjects/gDict.cpp
  patcher/genericObjects/gDictCompare.cpp
  patcher/genericObjects/gDictDeserialize.cpp
  patcher/genericObjects/gDictGroup.cpp
  patcher/genericObjects/gDictIter.cpp
  patcher/genericObjects/gDictJoin.cpp
  patcher/genericObjects/gDictPack.cpp
  patcher/genericObjects/gDictPrint.cpp
  patcher/genericObjects/gDictRoute.cpp
  patcher/genericObjects/gDictSerialize.cpp
  patcher/genericObjects/gDictSlice.cpp
  patcher/genericObjects/gDictStrip.cpp
  patcher/genericObjects/gDictUnpack.cpp
  patcher/genericObjects/gForward.cpp
  patcher/genericObjects/gFunbuff.cpp
  patcher/genericObjects/gFunnel.cpp
  patcher/genericObjects/gGate.cpp
  patcher/genericObjects/gIf.cpp
  patcher/genericObjects/dInlet.cpp
  patcher/genericObjects/dOutlet.cpp
  patcher/genericObjects/gInlet.cpp
  patcher/genericObjects/gLoadbang.cpp
  patcher/genericObjects/gLoadmess.cpp
  patcher/genericObjects/gMatch.cpp
  patcher/genericObjects/gMatrix.cpp
  patcher/genericObjects/gMtr.cpp
  patcher/genericObjects/gNext.cpp
  patcher/genericObjects/gOneBang.cpp
  patcher/genericObjects/gParam.cpp
  patcher/genericObjects/dParam.cpp
  patcher/genericObjects/gOutlet.cpp
  patcher/genericObjects/gPrint.cpp
  patcher/genericObjects/gQlist.cpp
  patcher/genericObjects/gReceive.cpp
  patcher/genericObjects/gRegexp.cpp
  patcher/genericObjects/gRoute.cpp
  patcher/genericObjects/gRoutePass.cpp
  patcher/genericObjects/gRouter.cpp
  patcher/genericObjects/gSel.cpp
  patcher/genericObjects/gSend.cpp
  patcher/genericObjects/gSeq.cpp
  patcher/genericObjects/gSpell.cpp
  patcher/genericObjects/gSpray.cpp
  patcher/genericObjects/gSprintf.cpp
  patcher/genericObjects/gSubpatcher.cpp
  patcher/genericObjects/gSubstitute.cpp
  patcher/genericObjects/gSwitch.cpp
  patcher/genericObjects/gSymbol.cpp
  patcher/genericObjects/gTable.cpp
  patcher/genericObjects/gTextfile.cpp
  patcher/genericObjects/gTrigger.cpp
  patcher/genericObjects/gUzi.cpp
  patcher/genericObjects/gValue.cpp
  patcher/genericObjects/gPack.cpp
  patcher/genericObjects/gUnpack.cpp
  patcher/genericObjects/gZl.cpp
  patcher/genericObjects/gJoin.cpp
  patcher/genericObjects/gUnjoin.cpp
  patcher/genericObjects/gIter.cpp
  patcher/genericObjects/gListFunnel.cpp
  patcher/genericObjects/pAdc.cpp
  patcher/genericObjects/pAudioIO.cpp
  patcher/genericObjects/pBegin.cpp
  patcher/genericObjects/pDac.cpp
  patcher/genericObjects/pDspStatus.cpp
  patcher/genericObjects/pLine.cpp
  patcher/genericObjects/pMute.cpp
  patcher/genericObjects/dPoly.cpp
  patcher/genericObjects/pPass.cpp
  patcher/guiObjects/gButton.cpp
  patcher/guiObjects/gDial.cpp
  patcher/guiObjects/gFloat.cpp
  patcher/guiObjects/gFunction.cpp
  patcher/guiObjects/gIncDec.cpp
  patcher/guiObjects/gInt.cpp
  patcher/guiObjects/gItemList.cpp
  patcher/guiObjects/gKSlider.cpp
  patcher/guiObjects/gLabelSwitch.cpp
  patcher/guiObjects/gList.cpp
  patcher/guiObjects/gMatrixCtrl.cpp
  patcher/guiObjects/gMessage.cpp
  patcher/guiObjects/gMultiSlider.cpp
  patcher/guiObjects/gNSlider.cpp
  patcher/guiObjects/gNodes.cpp
  patcher/guiObjects/gPreset.cpp
  patcher/guiObjects/gRSlider.cpp
  patcher/guiObjects/gSlider.cpp
  patcher/guiObjects/gText.cpp
  patcher/guiObjects/gTextEdit.cpp
  patcher/guiObjects/gToggle.cpp
  patcher/guiObjects/gXYSlider.cpp
  patcher/math/dAdd.cpp
  patcher/math/dClip.cpp
  patcher/math/dDivide.cpp
  patcher/math/dReverseSubstract.cpp
  patcher/math/dReverseDivide.cpp
  patcher/math/dModulo.cpp
  patcher/math/dPlusEquals.cpp
  patcher/math/dDelta.cpp
  patcher/math/dDegrade.cpp
  patcher/math/dDownsample.cpp
  patcher/math/dOverdrive.cpp
  patcher/math/dSaturate.cpp
  patcher/math/dPong.cpp
  patcher/math/dScale.cpp
  patcher/math/dCompare.cpp
  patcher/math/dTrig.cpp
  patcher/math/dSignalMath.cpp
  patcher/math/dBitwise.cpp
  patcher/math/dConvert.cpp
  patcher/math/dPolar.cpp
  patcher/math/dMultiply.cpp
  patcher/math/dSubstract.cpp
  patcher/math/gAccum.cpp
  patcher/math/gAdd.cpp
  patcher/math/gAnal.cpp
  patcher/math/gAtan2.cpp
  patcher/math/gBitwise.cpp
  patcher/math/gChange.cpp
  patcher/math/gTogEdge.cpp
  patcher/math/gClip.cpp
  patcher/math/gCompare.cpp
  patcher/math/gCounter.cpp
  patcher/math/gDbConvert.cpp
  patcher/math/gDecide.cpp
  patcher/math/gDivide.cpp
  patcher/math/gDrunk.cpp
  patcher/math/gExpr.cpp
  patcher/math/gExtremum.cpp
  patcher/math/gHisto.cpp
  patcher/math/gIntDiv.cpp
  patcher/math/gLinedrive.cpp
  patcher/math/gMean.cpp
  patcher/math/gMultiply.cpp
  patcher/math/gPast.cpp
  patcher/math/gPolar.cpp
  patcher/math/gPong.cpp
  patcher/math/gProb.cpp
  patcher/math/gPow.cpp
  patcher/math/gRandom.cpp
  patcher/math/gReverse.cpp
  patcher/math/gRound.cpp
  patcher/math/gRunningExtremum.cpp
  patcher/math/gScale.cpp
  patcher/math/gSlide.cpp
  patcher/math/gSplit.cpp
  patcher/math/gSubstract.cpp
  patcher/math/gSwap.cpp
  patcher/math/gTrig.cpp
  patcher/math/gUnaryMath.cpp
  patcher/math/gUrn.cpp
  patcher/math/gVexpr.cpp
  patcher/math/gZmap.cpp
  patcher/math/pFrequencyToMidi.cpp
  patcher/math/pMidiToFrequency.cpp
  patcher/midi/mBorax.cpp
  patcher/midi/mFlush.cpp
  patcher/midi/mMakeNote.cpp
  patcher/midi/mMidiBendOut.cpp
  patcher/midi/mMidiChannelPressure.cpp
  patcher/midi/mMidiCodec.cpp
  patcher/midi/mMidiControl.cpp
  patcher/midi/mMidiFlush.cpp
  patcher/midi/mMidiIn.cpp
  patcher/midi/mMidiInfo.cpp
  patcher/midi/mMidiNoteOff.cpp
  patcher/midi/mMidiNoteOn.cpp
  patcher/midi/mMidiOut.cpp
  patcher/midi/mMidiPolyPressure.cpp
  patcher/midi/mMidiProgramChange.cpp
  patcher/midi/mMidiRpnIn.cpp
  patcher/midi/mMidiRpnOut.cpp
  patcher/midi/mMidiXIn.cpp
  patcher/midi/mMidiXOut.cpp
  patcher/midi/mMpe.cpp
  patcher/midi/mOffer.cpp
  patcher/midi/mPoly.cpp
  patcher/midi/mStripNote.cpp
  patcher/midi/mSustain.cpp
  patcher/midi/mSysEx.cpp
  patcher/midi/sendingScope.cpp
  patcher/midi/mVoice.cpp
  patcher/midi/midiPortOpener.cpp
  patcher/midi/midiPortScanner.cpp
  patcher/io/fileBacklog.cpp
  patcher/io/fileScheduler.cpp
  patcher/time/clockBridge.cpp
  patcher/time/signalClock.cpp
  patcher/time/gClocker.cpp
  patcher/time/gDelay.cpp
  patcher/time/gLine.cpp
  patcher/time/gMetro.cpp
  patcher/time/gPipe.cpp
  patcher/time/gRateLimit.cpp
  patcher/time/gTempo.cpp
  patcher/time/gThresh.cpp
  patcher/time/gTimepoint.cpp
  patcher/time/gTimer.cpp
  patcher/time/gSetClock.cpp
  patcher/time/gTranslate.cpp
  patcher/time/gTransport.cpp
  patcher/time/gWhen.cpp
  patcher/time/messageScheduler.cpp
  patcher/time/timerBridge.cpp
  PROPERTIES COMPILE_FLAGS "${PATCHER_SUPPRESS}"
)

# soundImplementation.cpp, soundInterface.cpp and dsp/patcherInsert.cpp pull in
# json.hpp through patcher headers.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set_source_files_properties(
    sound/soundImplementation.cpp
    sound/soundInterface.cpp
    dsp/patcherInsert.cpp
    PROPERTIES COMPILE_FLAGS "-Wno-deprecated-literal-operator -Wno-tautological-overlap-compare"
  )
endif()

# ── Engine object library ─────────────────────────────────────────────────────
# All engine sources are compiled once into yse_objects.  Both the shipped
# shared library (yse) and the test executable consume this target — the
# shared library through the DLL export boundary, the tests through direct
# static linkage so they can reach internal symbols without needing API
# annotations on them.
add_library(yse_objects OBJECT ${YSE_SRCS})

# CMake does not automatically propagate -fPIC from a consuming SHARED library
# to an OBJECT library.  Without this, the linker rejects PC32 relocations
# against file-scope globals (e.g. `buffers` in BufferIO.cpp) when building
# the shared library on Linux.
set_target_properties(yse_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Hide every symbol by default on ELF/Mach-O platforms (Linux, macOS, iOS,
# BSD, Android) so libyse.so / .dylib exports only the API-tagged surface
# reachable from yse.hpp. Windows is unaffected — its DLL export model uses
# __declspec(dllexport) annotations directly from the API macro and has no
# fpvisibility equivalent. Issue #34.
if(NOT WIN32)
  set_target_properties(yse_objects PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )
endif()

target_compile_features(yse_objects PUBLIC cxx_std_17)

# Expose YseEngine/ as the public include root so consumers can use
#   #include "yse.hpp"
target_include_directories(yse_objects
  PUBLIC
    ${CMAKE_SOURCE_DIR}/YseEngine
  PRIVATE
    # pa_asio.h and other Windows-specific PortAudio extension headers are not
    # shipped by the MSYS2 portaudio package; the vendored copies fill the gap.
    # We still link against the system library — only the headers are borrowed.
    ${CMAKE_SOURCE_DIR}/dependencies/portaudio/include
)

target_compile_definitions(yse_objects
  PRIVATE
    # YSE_DLL_BUILD: activate __declspec(dllexport) via the API macro in headers/defines.hpp
    # (PRIVATE: applies only when compiling these sources, not test sources)
    YSE_DLL_BUILD
)

# LIBSOUNDFILE_BACKEND is defined on every platform: lsfSoundfile.cpp + the
# customFileReader/abstractSoundFile chain need it to compile.
# PORTAUDIO_BACKEND gates portaudioDeviceManager.cpp and its #include in
# internalHeaders.h — only desktop builds want it; Android uses
# androidDeviceManager + Oboe instead.
target_compile_definitions(yse_objects PRIVATE
  LIBSOUNDFILE_BACKEND
)
if(NOT ANDROID)
  target_compile_definitions(yse_objects PRIVATE PORTAUDIO_BACKEND)
else()
  # androidDeviceManager.cpp gates its entire contents on `#if YSE_ANDROID`
  # before any header has been included. defines.hpp sets YSE_ANDROID from
  # __ANDROID__ but only once it is itself included, so we set the macro at
  # the compiler level here.
  target_compile_definitions(yse_objects PRIVATE YSE_ANDROID=1)
endif()

# YSE_ENABLE_MIDI_DEVICE: propagated PUBLIC so it reaches both the engine TUs
# and any consumer that includes the public headers (system.hpp, midi/device.hpp,
# yse_c/yse_midi.h). When 0/undefined, the MIDI device APIs are compiled out
# of every layer (engine, C API, public headers, tests).
if(YSE_ENABLE_MIDI_DEVICE)
  target_compile_definitions(yse_objects PUBLIC YSE_ENABLE_MIDI_DEVICE=1)
endif()

# Embedded CPython (issue #124). Python3::Python is linked PUBLIC so the
# consuming targets (the `yse` shared library and the `yse_tests` executable,
# which both pull in yse_objects) inherit libpython at link time. The
# YSE_ENABLE_PYTHON macro is PUBLIC so yse_tests — which links yse_objects
# directly — sees it too. YSE_PYTHON_HOME is engine-private: only
# scriptRuntime.cpp consumes it.
if(YSE_ENABLE_PYTHON)
  target_link_libraries(yse_objects PUBLIC Python3::Python)
  # pybind11 headers are engine-private: only yse_module.cpp includes them, so
  # the binding layer never leaks into the public headers or the test TU.
  target_link_libraries(yse_objects PRIVATE pybind11::headers)
  target_compile_definitions(yse_objects PUBLIC YSE_ENABLE_PYTHON=1)
  target_compile_definitions(yse_objects PRIVATE "YSE_PYTHON_HOME=\"${YSE_PYTHON_HOME}\"")
endif()

# External deps are PUBLIC so both yse (SHARED) and yse_tests inherit them.
target_link_libraries(yse_objects
  PUBLIC
    Threads::Threads
    yse::sndfile
)

# yse::rtmidi (root CMakeLists.txt) carries RtMidi's include directory as well
# as the library, so the TUs that include "RtMidi.h" all see one header.
if(YSE_ENABLE_MIDI_DEVICE)
  target_link_libraries(yse_objects PUBLIC yse::rtmidi)
  # midi/alsaConnections.cpp calls libasound itself (issue #1429).
  if(TARGET PkgConfig::YseAlsa)
    target_link_libraries(yse_objects PUBLIC PkgConfig::YseAlsa)
  endif()
  # midi/jackConnections.cpp calls libjack itself (issue #1433), which the
  # static RtMidi needs already.
  if(TARGET PkgConfig::YseJack)
    target_link_libraries(yse_objects PUBLIC PkgConfig::YseJack)
    target_compile_definitions(yse_objects PRIVATE YSE_MIDI_JACK=1)
  endif()
endif()

if(NOT ANDROID)
  target_link_libraries(yse_objects PUBLIC PkgConfig::PortAudio)
else()
  # Oboe is the audio I/O backend (transparently uses AAudio on API 26+ and
  # falls back to OpenSL ES on rare devices). `log` provides __android_log_print
  # used by the engine's logImplementation on Android.
  target_link_libraries(yse_objects
    PUBLIC
      oboe
      log
  )
endif()

if(WIN32)
  # synchronization: WaitOnAddress / WakeByAddress* for render-worker
  # park/wake (issue #858).
  target_link_libraries(yse_objects PUBLIC winmm synchronization)
endif()

# ── C ABI bridge ──────────────────────────────────────────────────────────────
# Folds extern "C" wrappers (yse_*) into the same DLL so language bindings
# can consume libyse.dll without C++ ABI compatibility.
if(YSE_BUILD_C_API)
  include(${CMAKE_CURRENT_LIST_DIR}/c_api/CMakeLists.txt)
endif()

# ── Shared library target ─────────────────────────────────────────────────────
# Consumers (demos, external code) link against this target only.
add_library(yse SHARED)

set_target_properties(yse PROPERTIES OUTPUT_NAME yse)

# Mirror the visibility settings applied to yse_objects so the linked
# shared library exports the same API surface. See the comment on
# yse_objects above. Issue #34.
if(NOT WIN32)
  set_target_properties(yse PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )
endif()

# Pull in the compiled objects and their transitive link dependencies.
target_link_libraries(yse PRIVATE yse_objects)

# Keep a statically linked RtMidi internal to libyse.so (#1412, #1420). RtMidi.h
# marks its classes visibility("default"), which -fvisibility=hidden does not
# override, so libyse.so would export RtMidi's symbols. A process that also
# loads a distro librtmidi could then bind libyse's RtMidi calls to that
# library, another RtMidi version. --exclude-libs keeps the yse_rtmidi
# archive's symbols local. RtMidi.h's inline members, RtMidiError's typeinfo
# and std templates instantiated on RtMidi's classes are emitted into YSE's own
# objects instead, so the version script makes those local too (#1420).
# tools/ci-linux/check_rtmidi_local.sh checks the result.
# libyse.dll needs nothing here: on Windows RtMidi.h marks nothing for export,
# and the DLL exports only what is marked __declspec(dllexport) (#1418).
if(YSE_ENABLE_MIDI_DEVICE AND YSE_STATIC_RTMIDI AND NOT WIN32)
  set(_yse_rtmidi_map "${CMAKE_SOURCE_DIR}/cmake/YseRtMidiLocal.map")
  target_link_options(yse PRIVATE
    "LINKER:--exclude-libs,$<TARGET_FILE_NAME:yse_rtmidi>"
    "LINKER:--version-script=${_yse_rtmidi_map}")
  set_property(TARGET yse APPEND PROPERTY LINK_DEPENDS "${_yse_rtmidi_map}")
  unset(_yse_rtmidi_map)
endif()

# Re-expose the public interface that consumers of yse need directly.
target_compile_features(yse PUBLIC cxx_std_17)
target_include_directories(yse PUBLIC ${CMAKE_SOURCE_DIR}/YseEngine)
target_compile_definitions(yse
  INTERFACE
    YSE_DLL   # activate __declspec(dllimport) for consumers linking against the shared library
)

# Mirror YSE_ENABLE_MIDI_DEVICE to consumers of the shared library — yse_objects
# is linked PRIVATE above, so its PUBLIC definitions don't transit through.
# Demos and language bindings need to know whether the MIDI device APIs are
# declared on the engine they're linking against.
if(YSE_ENABLE_MIDI_DEVICE)
  target_compile_definitions(yse INTERFACE YSE_ENABLE_MIDI_DEVICE=1)
endif()
