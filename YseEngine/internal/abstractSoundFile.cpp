/*
  ==============================================================================

    soundFile.cpp
    Created: 28 Jan 2014 11:49:20am
    Author:  yvan

  ==============================================================================
*/

#include "../internalHeaders.h"
#include "../synth/sampleStream.h"
#include <string.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

namespace {

  // The speed in frames of the source per sample. The product can overflow: an
  // infinity would make a position that never comes back (issue #1561).
  Flt frameStep(Flt speed, Flt adjustment) {
    constexpr Flt largest = std::numeric_limits<Flt>::max();
    return std::clamp(speed * adjustment, -largest, largest);
  }

  // Brings a position outside [0, len) back into a looping source. Beyond one
  // length it takes the remainder: a step per length would take long at a very
  // large speed, and forever once a Flt cannot tell pos - len from pos (issue
  // #1561). A backward position can round up to len.
  void wrapBackward(Flt& pos, Flt len) {
    pos += len;
    if (pos >= 0.f) return;
    pos = std::fmod(pos, len);
    if (pos < 0.f) pos += len;
  }
  void wrapForward(Flt& pos, Flt len) {
    pos -= len;
    if (pos >= len) pos = std::fmod(pos, len);
  }

} // namespace

std::atomic<long> YSE::INTERNAL::abstractSoundFile::s_liveInstances{0};

long YSE::INTERNAL::abstractSoundFile::liveInstances() {
  return s_liveInstances.load(std::memory_order_acquire);
}

YSE::INTERNAL::abstractSoundFile::abstractSoundFile(bool interleaved)
  : useInterleavedBuffer(interleaved),
    _iBuffer(nullptr),
    _iBufferBack(nullptr),
    _audioBuffer(nullptr),
    _multiChannelBuffer(nullptr),
    state(NEW),
    _sampleRateAdjustment(1.f),
    _length(0),
    _channels(0),
    _needsReset(false),
    _frontBufferBase(0),
    _frontValidFrames(0),
    _frontTerminal(false),
    idleTime(0) {
  _refillJob.owner = this;
  // All constructors delegate here, so this single increment covers every
  // abstractSoundFile instance (issue #218 test oracle).
  s_liveInstances.fetch_add(1, std::memory_order_release);
}

YSE::INTERNAL::abstractSoundFile::abstractSoundFile(const std::string& fileName, bool interleaved)
  : abstractSoundFile(interleaved) {
  this->fileName = fileName;
}

YSE::INTERNAL::abstractSoundFile::abstractSoundFile(YSE::DSP::buffer* buffer)
  : abstractSoundFile(false) {
  _audioBuffer = buffer;
}

YSE::INTERNAL::abstractSoundFile::abstractSoundFile(MULTICHANNELBUFFER* buffer)
  : abstractSoundFile(false) {
  _multiChannelBuffer = buffer;
}

Bool YSE::INTERNAL::abstractSoundFile::create(Bool stream) {
  if (_audioBuffer != nullptr) {
    // don't load anything when using an existing buffer
    _streaming = false;
    _endReached = false;
    _needsReset = false;
    // Publish the source length once, here on the (single-threaded) create path.
    // The audio-thread read() no longer writes _length, so a buffer-backed file
    // shared across sounds (addFile dedups by buffer pointer) is free of the
    // formal data race that concurrent render-thread writes would create
    // (issue #286).
    _length = (Int)_audioBuffer->getLength();
    if (_length == 0) {
      // Refused like an empty multichannel source below: looping it, the read
      // loop would wrap the position by nothing forever (issue #1556).
      LogImpl().emit(E_ERROR, "sound: buffer source has no audio to play");
      state = INVALID;
      return true;
    }
    // A DSP::buffer is a single-channel container, so a buffer-backed source is
    // always mono. Publishing it here matters because implementationObject::
    // create() sizes its output with filebuffer.resize(file->channels()): while
    // this stayed at the constructor's 0 the sound got no output buffers at all,
    // so readNonInterleaved()'s per-channel loop iterated over nothing — the play
    // position never left frame 0 and not a single sample was rendered, even
    // though the sound reported itself ready, playing and of the right length
    // (issue #657).
    _channels = 1;
    state = READY;
    return true;
  }

  if (_multiChannelBuffer != nullptr) {
    // Same contract as the single-buffer branch above, for the multichannel
    // source: there is nothing to load, so the source description is published
    // here on the (single-threaded) create path and the file goes straight to
    // READY. Without this branch a MULTICHANNELBUFFER-backed sound fell through
    // to the file loader below with an empty `fileName`, opened an invalid
    // SndfileHandle, ended at FILESTATE::INVALID and was dropped by
    // implementationObject::setup() — the sound never played at all (issue
    // #658). readNonInterleaved() has always had a working _multiChannelBuffer
    // branch; it was simply unreachable.
    _streaming = false;
    _endReached = false;
    _needsReset = false;

    // One DSP::buffer per channel. readNonInterleaved() resolves each channel's
    // own length inside its per-channel loop, so channels of differing lengths
    // already loop / stop at their own boundary. `_length` is what the sound
    // reports and what setFilePos clamps a seek to, so it takes the *shortest*
    // channel: a seek clamped to a longer channel's length would index past the
    // end of a shorter one on the very first frame of the read loop.
    const std::size_t channelCount = _multiChannelBuffer->size();
    Int shortest = 0;
    for (std::size_t c = 0; c < channelCount; c++) {
      const Int len = (Int)_multiChannelBuffer->at(c).getLength();
      if (c == 0 || len < shortest) shortest = len;
    }

    if (channelCount == 0 || shortest == 0) {
      // Nothing playable. An empty vector would size the sound's output with
      // filebuffer.resize(0) — the zero-output-buffer defect #657 fixed for the
      // single-buffer overload — and a zero-length channel would index an empty
      // buffer and spin in the read loop's recalibration. INVALID is the same
      // verdict an unreadable file gets, so implementationObject::setup() drops
      // the sound cleanly. Note this still returns true: addFile() turns a false
      // into a null soundFile, which the buffer create() overloads dereference
      // unchecked.
      LogImpl().emit(E_ERROR, "sound: multichannel buffer source has no audio to play");
      state = INVALID;
      return true;
    }

    _length = shortest;
    _channels = (Int)channelCount;
    state = READY;
    return true;
  }

  _streaming = stream;
  _endReached = false;

  // load sound into memory
  _needsReset = false;

  if (state == NEW) {
    state = LOADING;
    Global().addSlowJob(this);
  }
  return true;
}

Bool YSE::INTERNAL::abstractSoundFile::read(std::vector<DSP::buffer>& filebuffer, Flt& pos,
                                            UInt length, Flt speed, Bool loop, SOUND_STATUS& intent,
                                            Flt& volume) {
  if (useInterleavedBuffer)
    return readInterleaved(this, filebuffer, pos, length, speed, loop, intent, volume);
  else
    return readNonInterleaved(this, filebuffer, pos, length, speed, loop, intent, volume);
}

void YSE::INTERNAL::abstractSoundFile::requestRefill(Bool loop) {
  // An offline render waits for the disk, so where a stream starts, jumps or ends
  // does not depend on the speed of the machine (issue #1683). It waits here, and
  // not where the data runs out, so that a fill always reads with the loop flag of
  // the block that asked for it. On a device this never waits.
  const bool offline = SYNTH::sampleStreamer::rendersOffline();
  if (offline) _refillJob.join(); // one from before this render
  armRefill(loop);
  if (offline) _refillJob.join();
}

void YSE::INTERNAL::abstractSoundFile::armRefill(Bool loop) {
  // Called from the audio thread. Publishes the current loop flag and schedules
  // at most one back-buffer refill on the slow pool. Never touches the disk.
  _streamLoop.store(loop, std::memory_order_relaxed);
  // A filled back buffer is already waiting to be swapped in — nothing to do,
  // but for two that are dropped here, so another fill takes their place before
  // the front buffer runs out:
  // - One of an older generation (issue #1508): its fill was still running when
  //   the stream turned around, and landed after. streamSwap() would refuse it,
  //   but only once there is nothing left to play.
  // - A last buffer read without a loop that holds nothing, when the stream
  //   loops now (issue #1289). Its fill read nothing, so the disk position is
  //   the region's end (backward: its start), where the looping fill goes on by
  //   wrapping.
  // The fields are read after the acquire load of _backReady, which publishes
  // them. No other fill can publish between that load and the store: the one
  // that published this buffer was the only one, and the next is armed below.
  if (_backReady.load(std::memory_order_acquire)) {
    const Bool stale =
        _backGen.load(std::memory_order_relaxed) != _fillGen.load(std::memory_order_relaxed);
    const Bool emptyEnd = loop && _backTerminal.load(std::memory_order_relaxed) &&
                          !_backLooped.load(std::memory_order_relaxed) &&
                          _backValidFrames.load(std::memory_order_relaxed) == 0;
    if (!stale && !emptyEnd) return;
    _backReady.store(false, std::memory_order_relaxed);
  }
  // Self-heal a leaked claim (issue #844): threadPool::addJob drops an enqueue
  // when the pool is inactive (and on background-ring overflow), and
  // threadPool::shutdown() releases still-queued jobs without running them.
  // All of those leave _refillInFlight set with nothing queued or running, so
  // every CAS below would fail forever and the stream would be permanently
  // silent. The signature is unambiguous from this (single) audio-side actor:
  // a live cycle holds inQueue == true from the arm (our own start() inside
  // addJob) until after fillBackBuffer() has cleared _refillInFlight, so
  // "claimed but not queued" can only be a dropped/drained arm — or a stale
  // read of an already-retired cycle's claim, for which releasing it again is
  // a no-op (the post-CAS _backReady re-check below still keeps that cycle's
  // published buffer: reading inQueue == false acquired the worker's final
  // store, ordering its _backReady publication before the re-check).
  if (_refillInFlight.load(std::memory_order_acquire) && !_refillJob.isQueued()) {
    _refillInFlight.store(false, std::memory_order_release);
  }
  // Schedule exactly one refill; _refillInFlight is cleared by fillBackBuffer().
  Bool expected = false;
  if (_refillInFlight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    // An in-flight fill can complete between the _backReady check above and
    // winning the flag — publishing the back buffer and then releasing
    // _refillInFlight — in which case both reads answered "schedule" and the
    // job queued here would overwrite the published-but-unconsumed back buffer,
    // skipping one STREAM_BUFFERSIZE of audio at the next swap (issue #841).
    // Having won the flag, no fill is running, so a re-check decides safely:
    // the fill's release store of _refillInFlight (which this CAS acquired)
    // ordered its _backReady publication before it, and every other _backReady
    // writer runs on the audio-side actor this call belongs to (the callback
    // thread or the render worker holding this sound's channel — serialized
    // block to block by the render pool's handoff). If the buffer landed,
    // undo the claim and keep it.
    if (_backReady.load(std::memory_order_acquire)) {
      _refillInFlight.store(false, std::memory_order_release);
      return;
    }
    // The previous run's pool bookkeeping may still be in flight (issue #844):
    // fillBackBuffer() clears _refillInFlight inside run(), but the worker's
    // activate() stores `isDone = true; inQueue = false;` only after run()
    // returns. Winning the claim inside that window and arming now would let
    // start()'s fresh `isDone = false; inQueue = true;` be clobbered by the
    // worker's trailing stores: the re-queued job would later be popped as
    // already-done, the refill skipped, and _refillInFlight stuck true —
    // permanent silence (and a job sitting in the ring with inQueue false,
    // which a racing ~soundFile join() would no longer wait for). inQueue is
    // the worker's genuinely last store into the job (issue #239), so only
    // observing it false proves the worker is completely finished and a
    // start() after it cannot be clobbered. While it is still true, undo the
    // claim and let the next read() retry: the window is a handful of
    // instructions wide and this path is re-entered every audio block.
    if (_refillJob.isQueued()) {
      _refillInFlight.store(false, std::memory_order_release);
      return;
    }
    Global().addSlowJob(&_refillJob);
  }
}

void YSE::INTERNAL::abstractSoundFile::retarget(Long target) {
  _seekTarget.store(target, std::memory_order_relaxed);
  // Before the bump, never after it: a fill can start on the new generation the
  // moment it is there, and dropping that one would lose the target it read
  // from (issue #1507). A fill of the old one that still lands is told by its
  // tag.
  _backReady.store(false, std::memory_order_relaxed);
  // Release: a fill that sees the new generation sees the target too.
  _fillGen.fetch_add(1, std::memory_order_release);
}

void YSE::INTERNAL::abstractSoundFile::fillBackBuffer() {
  Bool loop = _streamLoop.load(std::memory_order_relaxed);
  // Tag this fill with the generation observed at the start. reset() (on stop)
  // and seek() bump _fillGen, so the audio thread discards a fill that began
  // before the stop/seek instead of playing its stale position (issue #185).
  uint32_t gen = _fillGen.load(std::memory_order_acquire);
  // The first fill of a generation seeks to its target; the ones after it read
  // on. The generation alone decides that (issue #1507): a fill that ran while
  // the target was being handed over is of the old one, whatever it saw of the
  // new, so the next still seeks. A target stored for a generation yet to come
  // may be read here, but then this fill is dropped too.
  if (gen != _filledGen) {
    _filledGen = gen;
    _needsReset = true;
  }
  // The direction, after the generation: a turn or seek stores it before it
  // bumps _fillGen, so a fill that sees the new generation reads the new
  // direction, and one that sees the old one is discarded (issue #1288).
  Bool backward = _streamBackward.load(std::memory_order_relaxed);
  UInt valid = fillBuffer(_iBufferBack, loop, backward);
  // Publish: these are read by the audio thread after its acquire load of
  // _backReady, so the release store below makes them visible.
  _backValidFrames.store((Long)valid, std::memory_order_relaxed);
  _backTerminal.store(valid < STREAM_BUFFERSIZE, std::memory_order_relaxed);
  _backLooped.store(loop, std::memory_order_relaxed);
  _backGen.store(gen, std::memory_order_relaxed);
  _backReady.store(true, std::memory_order_release);
  // Release, and only after the _backReady publication above: requestRefill's
  // winning CAS acquires this store, which is what guarantees its re-check of
  // _backReady sees the buffer this fill just published (issue #841). The
  // reverse order would reopen the race it closes: a claim won between the two
  // stores would re-check before the publication and still schedule the
  // overwriting fill.
  //
  // Note this store lands *before* the worker's activate() epilogue
  // (`isDone = true; inQueue = false;`), so a claim can be won while that
  // bookkeeping is still pending. requestRefill() compensates: it refuses to
  // arm while _refillJob.isQueued() is still true (issue #844).
  _refillInFlight.store(false, std::memory_order_release);
}

Bool YSE::INTERNAL::abstractSoundFile::readNonInterleaved(abstractSoundFile* file,
                                                          std::vector<DSP::buffer>& filebuffer,
                                                          Flt& pos, UInt length, Flt speed,
                                                          Bool loop, SOUND_STATUS& intent,
                                                          Flt& volume) {
  /** Yes, this function uses goto...
      It is highly optimized for speed and this is the best way I could find
      to ensure good performance. Suggestions are welcome.
  */

  if (file->state != READY) return false;

  // adjust speed for sample rate
  speed = frameStep(speed, file->_sampleRateAdjustment);

  // Non-interleaved sources (audio-buffer / multichannel) are never streaming;
  // streaming always uses the interleaved path, so no disk refill happens here
  // (issue #185). Guard it so a future change can't reintroduce a blocking read.
  assert(!file->_streaming);

  // this is for a smooth fade-in to avoid glitches
  if (intent == SS_WANTSTOPLAY) {
    intent = SS_PLAYING;
    volume = 0.f;
  }

  Flt startPos = pos;
  YSE::SOUND_STATUS startIntent = intent;
  Flt startVolume = volume;

  // Now start filling the channels.
  // Most sounds will probably only have one channel. At any rate, it is
  // assumed that soundFile and soundImplementation have the same amount
  // of channels.
  FOREACH(filebuffer) {
    // these are to reset to starting point in case of multi channel sounds
    pos = startPos;
    volume = startVolume;
    intent = startIntent;

    // this assumes the output and file have the same number of channels
    Flt* out = filebuffer[i].getPtr();
    const Flt* in;

    // Read the source length into a local; never write the shared member from
    // this render-thread path (issue #286). _length is published once at
    // create/load time. The multichannel source length is per-channel, so it is
    // resolved inside this FOREACH iteration.
    Int len;
    if (file->_audioBuffer) {
      in = file->_audioBuffer->getPtr();
      len = (Int)file->_audioBuffer->getLength();
    } else if (file->_multiChannelBuffer) {
      in = file->_multiChannelBuffer->at(i).getPtr();
      len = (Int)file->_multiChannelBuffer->at(i).getLength();
    } else {
      in = file->_buffer[i];
      len = file->_length;
    }

    UInt l = length;

    // A seek can put the position on the end of the source, one frame past the
    // last (issue #1552). Resolve that before the first read. Backward the last
    // frame is the first to play: nextafter and not len - 1, which a Flt rounds
    // back up to len in a very long source.
    if (pos >= len) {
      if (speed >= 0) goto calibrate;
      pos = std::nextafter(static_cast<Flt>(len), 0.f);
    }

  startAgain:
    // evaluate intent and see what course to take
    while (l > 0) {

      // if intent is stopped or paused, we can just fill the rest of the
      // buffer with zeroes. Normally, stopped or paused sounds are not
      // even processed, but we get here when a sounds starts as 'wants_to_pause',
      // fades out to zero and still has to fill the rest of the buffer.
      if (intent == SS_STOPPED || intent == SS_PAUSED) {
        // fill the rest with zero's
        for (; l > 7; l -= 8, out += 8) {
          out[0] = 0.f;
          out[1] = 0.f;
          out[2] = 0.f;
          out[3] = 0.f;
          out[4] = 0.f;
          out[5] = 0.f;
          out[6] = 0.f;
          out[7] = 0.f;
        }
        while (l--)
          *out++ = 0.f;
        goto nextBuffer; // this output channel buffer is full if we get here
      }

      // Most of the time a sound will just play at full volume. This has nothing
      // to do with the sound volume itself (which will be applied afterwards) but
      // with sounds fading in and out at start, stop and pause (to avoid glitches).
      // Therefore, this is the most important part to optimize for speed.
      else if (intent == SS_PLAYING_FULL_VOLUME) {
      mainLoop:

        // if playing backwards and we're past the beginning of the soundFile in
        // less than 16 steps, move one by one
        if ((speed < 0) && ((pos + speed * 16) < 0)) {
          while (l--) {
            *out++ = in[(UInt)pos];
            pos += speed;
            // check if we're past the beginning and readjust position if so
            if (pos < 0) goto calibrate;
          }
          goto nextBuffer; // this output channel buffer is full if we get here
        }

        // if playing forward and we're past the end of the soundFile in
        // less than 16 steps, move one by one
        else if ((speed > 0) &&
                 ((pos + speed * 16) >= (file->_streaming ? STREAM_BUFFERSIZE : len))) {
          while (l--) {
            *out++ = in[(UInt)pos];
            pos += speed;
            // check if we're past the end and readjust position if so
            if (pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;
          }
          goto nextBuffer; // this output channel buffer is full if we get here
        }

        // at this point, we can be sure our current position allows for
        // 16 more frames without recalibration
        else {
          // if the output still needs more than 16 frames, add 16 at once
          if (l > 15) {
            out[0] = in[(UInt)pos];
            pos += speed;
            out[1] = in[(UInt)pos];
            pos += speed;
            out[2] = in[(UInt)pos];
            pos += speed;
            out[3] = in[(UInt)pos];
            pos += speed;
            out[4] = in[(UInt)pos];
            pos += speed;
            out[5] = in[(UInt)pos];
            pos += speed;
            out[6] = in[(UInt)pos];
            pos += speed;
            out[7] = in[(UInt)pos];
            pos += speed;
            out[8] = in[(UInt)pos];
            pos += speed;
            out[9] = in[(UInt)pos];
            pos += speed;
            out[10] = in[(UInt)pos];
            pos += speed;
            out[11] = in[(UInt)pos];
            pos += speed;
            out[12] = in[(UInt)pos];
            pos += speed;
            out[13] = in[(UInt)pos];
            pos += speed;
            out[14] = in[(UInt)pos];
            pos += speed;
            out[15] = in[(UInt)pos];
            pos += speed;

            l -= 16;
            out += 16;

            // check if we're past the end and readjust position if so
            if (pos < 0 || pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;

            // since l > 15, the output buffer is not full yet
            goto mainLoop;
          }
          // almost at the end of the output buffer, handle one
          // frame at a time now
          else {
            while (l-- > 0) {
              *out++ = in[(UInt)pos];
              pos += speed;

              // check if we're past the end and readjust position if so
              if (pos < 0 || pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;
            }
          }
          goto nextBuffer; // this output channel buffer is full if we get here
        }
      }

      // Sound plays, but not at full volume. So we're fading in
      else if (intent == SS_PLAYING) {
        while (l--) {
          *out++ = in[(UInt)pos] * volume;
          pos += speed;
          volume += 0.005f;
          if (pos < 0 || pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;
          if ((volume >= 1.f)) {
            // full volume is reached. Move to the optimized version
            volume = 1.f;
            intent = SS_PLAYING_FULL_VOLUME;
            goto startAgain;
          }
        }
        goto nextBuffer; // this output channel buffer is full if we get here
      }

      // Still playing, but fading out to pause
      else if (intent == SS_WANTSTOPAUSE) {
        while (l--) {
          *out++ = in[(UInt)pos] * volume;
          pos += speed;
          volume -= 0.005f;
          if (pos < 0 || pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;
          if ((volume <= 0.f)) {
            // fade out complete, switch intent to paused and restart
            // The rest of the buffer will be filled with zeroes
            volume = 0.f;
            intent = SS_PAUSED;
            goto startAgain;
          }
        }
        goto nextBuffer; // this output channel buffer is full if we get here
      }

      // Still playing, but fading out to stop
      else if (intent == SS_WANTSTOSTOP) {
        while (l--) {
          *out++ = in[(UInt)pos] * volume;
          pos += speed;
          volume -= 0.005f;
          if (pos < 0 || pos >= (file->_streaming ? STREAM_BUFFERSIZE : len)) goto calibrate;
          if ((volume <= 0.f)) {
            // fade out complete, switch intent to stopped and restart
            // The rest of the buffer will be filled with zeroes
            volume = 0.f;
            intent = SS_STOPPED;
            goto startAgain;
          }
        }
        goto nextBuffer; // this output channel buffer is full if we get here
      }

    calibrate: {
      // if we get here, pos is past the end or before the beginning
      // recalibrate position now. We can't simply set it to the end
      // or the beginning because this won't work with speed <> 1
      if (pos < 0) wrapBackward(pos, static_cast<Flt>(len)); // looping backwards
      if (pos >= len) {
        if (loop && len > 0)
          wrapForward(pos, static_cast<Flt>(len));
        else {
          // if no loop, fill the rest of the buffer with zero's
          pos = 0;
          intent = SS_STOPPED;
        }
      }
    }
    }

  // This label creates a safe point to start processing the next channel when the
  // current one is done
  nextBuffer:;
  }

  // make sure position is reset to zero if playing has stopped during this read
  if (intent == SS_STOPPED) {
    pos = 0;
  }
  return true;
}

// Try to bring the prefetched back buffer in as the new front buffer. Runs on
// the audio thread; never touches the disk. See issue #185.
YSE::INTERNAL::abstractSoundFile::swapResult
YSE::INTERNAL::abstractSoundFile::streamSwap(abstractSoundFile* file, Flt& pos, Flt& streamEnd,
                                             Bool loop) {
  if (file->_frontTerminal) {
    // The last buffer: its fill reached the end of the region. One read with a
    // loop that still ended found nothing more to read. One read without a
    // loop ends the stream only while it still does not loop: with loop on
    // now, the stream goes on, as a looping fill would have, with the next
    // fill wrapping at the region's end (issue #1289). The end is decided by
    // the loop flag of now, not of the fill.
    if (!loop || file->_frontLooped) return SWAP_TERMINAL;
    file->_frontTerminal = false;
  }

  // One load of _backReady decides (issue #1484). A second one can see a fill
  // that landed after the first, and must not skip the generation check: that
  // fill may have begun before a stop or seek, and would play its stale audio.
  if (!file->_backReady.load(std::memory_order_acquire)) {
    file->requestRefill(loop); // prefetch not ready yet — caller emits silence
    return SWAP_UNDERRUN;
  }

  // Drop a back buffer prefetched before a stop (its stream position is stale)
  // so it is refilled from the current position instead of played on restart.
  if (file->_backGen.load(std::memory_order_relaxed) !=
      file->_fillGen.load(std::memory_order_relaxed)) {
    file->_backReady.store(false, std::memory_order_relaxed);
    file->requestRefill(loop);
    return SWAP_UNDERRUN;
  }

  // Publish-safe: _backValidFrames/_backTerminal were written before the
  // _backReady release store we just acquired above.
  Long consumed = file->_frontValidFrames;
  Flt* tmp = file->_iBuffer;
  file->_iBuffer = file->_iBufferBack;
  file->_iBufferBack = tmp;
  file->_frontValidFrames = file->_backValidFrames.load(std::memory_order_relaxed);
  file->_frontTerminal = file->_backTerminal.load(std::memory_order_relaxed);
  file->_frontLooped = file->_backLooped.load(std::memory_order_relaxed);
  file->_backReady.store(false, std::memory_order_relaxed);
  if (file->_streamBackward.load(std::memory_order_relaxed)) {
    // Backward (issue #1288): the new buffer holds the frames before the old
    // one, so the base steps down by its length and `pos` comes in from its
    // end.
    file->_frontBufferBase -= file->_frontValidFrames;
    pos += (Flt)file->_frontValidFrames;
  } else {
    file->_frontBufferBase += consumed;
    pos -= (Flt)consumed;
  }
  streamEnd = (Flt)file->_frontValidFrames;
  file->requestRefill(loop); // prefetch the next buffer
  return SWAP_DONE;
}

// Called on stop (audio thread): reset to frame 0 and arm an async re-prime so
// the next play starts at the beginning. reset() empties the front state and
// bumps the fill generation; requestRefill schedules the from-0 refill now so a
// prompt restart finds it ready.
void YSE::INTERNAL::abstractSoundFile::streamReprime(abstractSoundFile* file, Bool loop) {
  file->reset();
  file->requestRefill(loop);
}

// A reversible stream read at a speed of the other sign (issue #1288). Audio
// thread; never touches the disk. The front buffer plays on in the new
// direction. The back buffer was prefetched for the old one, so the
// generation bump drops it (and any fill in flight), and the next fill seeks
// to the front buffer's other edge: its first frame backward, the frame
// after its last forward, folded into the region where the count has wrapped.
void YSE::INTERNAL::abstractSoundFile::streamTurn(abstractSoundFile* file, Flt& pos, Bool backward,
                                                  Bool loop) {
  const Long base = file->_frontBufferBase;
  const Long target = file->streamFold(backward ? base : base + file->_frontValidFrames);
  file->_streamBackward.store(backward, std::memory_order_relaxed);
  // The last buffer one way is not the last the other way.
  file->_frontTerminal = false;
  file->retarget(target);
  // A backward reader waiting below the front buffer starts forward at it.
  if (!backward && pos < 0.f) pos = 0.f;
  file->requestRefill(loop);
}

void YSE::INTERNAL::abstractSoundFile::regionBounds(Long& first, Long& last) const {
  first = _regionStart.load(std::memory_order_relaxed);
  last = _regionEnd.load(std::memory_order_relaxed);
  if (last < 0 || last > _length) last = _length;
  if (first > last) first = last;
}

Long YSE::INTERNAL::abstractSoundFile::streamFold(Long frame) const {
  Long first = 0;
  Long last = 0;
  regionBounds(first, last);
  if (frame >= first && frame <= last) return frame;
  const Long span = last - first;
  if (span <= 0) return first;
  Long into = (frame - first) % span;
  if (into < 0) into += span;
  return first + into;
}

void YSE::INTERNAL::abstractSoundFile::streamSkipTurns(Flt& pos, Flt streamEnd,
                                                       Bool backward) const {
  Long first = 0;
  Long last = 0;
  regionBounds(first, last);
  const auto span = static_cast<Flt>(last - first);
  if (span <= 0.f) return;
  if (backward) {
    if (pos >= -span) return;
    pos = std::fmod(pos, span);
    if (pos >= 0.f) pos -= span; // still before the front buffer
  } else if (pos - streamEnd >= span) {
    pos = streamEnd + std::fmod(pos - streamEnd, span);
  }
}

Dbl YSE::INTERNAL::abstractSoundFile::streamFrame(Flt pos) const {
  Long first = 0;
  Long last = 0;
  regionBounds(first, last);
  const Dbl frame = streamPosition(pos);
  const auto start = static_cast<Dbl>(first);
  // Unlike in streamFold(), the end is not kept: the start plays there.
  if (frame >= start && frame < static_cast<Dbl>(last)) return frame;
  const auto span = static_cast<Dbl>(last - first);
  if (span <= 0.0) return start;
  Dbl into = std::fmod(frame - start, span);
  if (into < 0.0) into += span;
  return start + into;
}

//////////////////////////////////////////////////////////////////////////////////
// interleaved read function
//////////////////////////////////////////////////////////////////////////////////

Bool YSE::INTERNAL::abstractSoundFile::readInterleaved(
    abstractSoundFile* file, std::vector<DSP::buffer>& filebuffer, Flt& pos, UInt length, Flt speed,
    Bool loop, SOUND_STATUS& intent,
    Flt& volume) { // NOSONAR S3776: audio-thread inner-loop state machine, profiled — splitting it
                   // inserts function-call overhead per sample
  /** Yes, this function uses goto...
  It is highly optimized for speed and this is the best way I could find
  to ensure good performance. Suggestions are welcome.
  */

  if (file->state != READY) return false;

  // adjust speed for sample rate
  speed = frameStep(speed, file->_sampleRateAdjustment);

  // A stream plays backward only when its owner made it reversible (issue
  // #1288); a streaming YSE::sound holds at a negative speed, as it always has.
  if (file->_streaming && speed < 0 && !file->_reversible) speed = 0;

  // For streaming, `pos` is buffer-local in [0, streamEnd) where streamEnd is the
  // count of real frames in the current front buffer (issue #185). For other
  // sources the per-sample checks below use the local `len` (issue #286).
  Flt streamEnd = (Flt)file->_frontValidFrames;

  if (file->_streaming) {
    // A speed of the other sign turns a reversible stream around (issue #1288).
    if (speed != 0 && (speed < 0) != file->_streamBackward.load(std::memory_order_relaxed)) {
      streamTurn(file, pos, speed < 0, loop);
    }
    const Bool backward = file->_streamBackward.load(std::memory_order_relaxed);
    // Backward, a reader past the front buffer's end (a turn there, or a
    // buffer still empty) starts on its last frame.
    if (backward && pos >= streamEnd) pos = streamEnd - 1.f;
    // Keep the refill pipeline primed (schedules at most one slow-pool fill).
    file->requestRefill(loop);
    // Resolve any buffer boundary reached on a previous block *before* indexing
    // into the front buffer in the state machine below. Never blocks on disk.
    // Forward the boundary is the front buffer's end, backward its start.
    if (loop) file->streamSkipTurns(pos, streamEnd, backward);
    while (backward ? pos < 0 : pos >= streamEnd) {
      swapResult r = streamSwap(file, pos, streamEnd, loop);
      if (r == SWAP_DONE) continue;
      // Terminal (EOF) or underrun: emit a silent block and retry next callback.
      FOREACH(filebuffer) {
        Flt* o = filebuffer[i].getPtr();
        for (UInt k = 0; k < length; ++k)
          o[k] = 0.f;
      }
      if (r == SWAP_TERMINAL) {
        intent = SS_STOPPED;
        streamReprime(file, loop);
        pos = backward ? -1.f : 0.f;
      } else if (intent == SS_WANTSTOPAUSE || intent == SS_WANTSTOSTOP) {
        volume = 0.f; // the fade-out has reached silence (issue #1540)
      }
      return true;
    }
  }

  // this is for a smooth fade-in to avoid glitches
  if (intent == SS_WANTSTOPLAY) {
    intent = SS_PLAYING;
    volume = 0.f;
  }

  // set cursor to the output buffer start
  FOREACH(filebuffer) filebuffer[i].cursor = filebuffer[i].getPtr();

  // x is updated inside the body as the cursor advances. The goto-based state
  // machine re-enters at `startAgain` rather than falling through to the loop
  // header, so control never reaches the end of the body — which is why S1751
  // ("loop body executes at most once") fires here. Termination is guaranteed
  // by the explicit `x >= length` break below. See the function-level S3776
  // justification.
  for (UInt x = 0; x < length;) { // NOSONAR

    // set position in filebuffer, according to nr of channels
    // UInt channelPos = ((UInt)pos) * file->_channels;

    const Flt* in;

    // Read the source length into a local; never write the shared member from
    // this render-thread path (issue #286). _length is published once at
    // create/load time.
    Int len;
    if (file->_audioBuffer) {
      in = file->_audioBuffer->getPtr();
      len = (Int)file->_audioBuffer->getLength();
    } else {
      in = file->_iBuffer;
      len = file->_length;
    }

    // As in readNonInterleaved() (issue #1552). A stream did this above.
    if (!file->_streaming && pos >= len) {
      if (speed >= 0) goto calibrate;
      pos = std::nextafter(static_cast<Flt>(len), 0.f);
    }

  startAgain:

    if (intent == SS_STOPPED || intent == SS_PAUSED) {
      // fill the rest with zero's
      while (x < length) {
        FOREACH(filebuffer) * filebuffer[i].cursor++ = 0;
        x++;
      }
      break;
    }

    // Most of the time a sound will just play at full volume. This has nothing
    // to do with the sound volume itself (which will be applied afterwards) but
    // with sounds fading in and out at start, stop and pause (to avoid glitches).
    // Therefore, this is the most important part to optimize for speed.
    else if (intent == SS_PLAYING_FULL_VOLUME) {
      // mainLoop:

      while (x < length) {
        FOREACH(filebuffer) * filebuffer[i].cursor++ = (in[((UInt)pos) * file->_channels + i]);
        pos += speed;
        x++;

        // S134: nesting follows the state-machine structure documented at function level.
        if (pos < 0 || pos >= (file->_streaming ? streamEnd : len)) { // NOSONAR
          goto calibrate;
        }
      }
    }

    // Sound plays, but not at full volume. So we're fading in
    else if (intent == SS_PLAYING) {
      while (x < length) {
        FOREACH(filebuffer) * filebuffer[i].cursor++ =
            (in[((UInt)pos) * file->_channels + i]) * volume;
        pos += speed;
        volume += 0.005f;
        x++;

        if (pos < 0 || pos >= (file->_streaming ? streamEnd : len)) goto calibrate;

        if ((volume >= 1.f)) {
          // full volume is reached. Move to the optimized version
          volume = 1.f;
          intent = SS_PLAYING_FULL_VOLUME;
          goto startAgain;
        }
      }
    }

    // Still playing, but fading out to pause
    else if (intent == SS_WANTSTOPAUSE) {
      while (x < length) {
        FOREACH(filebuffer) * filebuffer[i].cursor++ =
            (in[((UInt)pos) * file->_channels + i]) * volume;
        pos += speed;
        volume -= 0.005f;
        x++;

        if (pos < 0 || pos >= (file->_streaming ? streamEnd : len)) goto calibrate;

        if ((volume <= 0.f)) {
          // fade out complete, switch intent to paused and restart
          // The rest of the buffer will be filled with zeroes
          volume = 0.f;
          intent = SS_PAUSED;
          goto startAgain;
        }
      }
    }

    // Still playing, but fading out to stop
    else if (intent == SS_WANTSTOSTOP) {
      while (x < length) {
        FOREACH(filebuffer) * filebuffer[i].cursor++ =
            (in[((UInt)pos) * file->_channels + i]) * volume;
        pos += speed;
        volume -= 0.005f;
        x++;

        if (pos < 0 || pos >= (file->_streaming ? streamEnd : len)) goto calibrate;

        if ((volume <= 0.f)) {
          // fade out complete, switch intent to paused and restart
          // The rest of the buffer will be filled with zeroes
          volume = 0.f;
          intent = SS_STOPPED;
          goto startAgain;
        }
      }
    }

  calibrate:
    if (file->_streaming) {
      // Boundary reached mid-block. Swap in prefetched buffers (never blocks on
      // disk — see issue #185). On underrun, zero-fill the rest of this block and
      // resume next callback. On EOF, stop. Backward the boundary is the front
      // buffer's start (issue #1288).
      Bool silence = false;
      const Bool backward = file->_streamBackward.load(std::memory_order_relaxed);
      if (loop) file->streamSkipTurns(pos, streamEnd, backward);
      while (backward ? pos < 0 : pos >= streamEnd) {
        swapResult r = streamSwap(file, pos, streamEnd, loop);
        if (r == SWAP_DONE) {
          in = file->_iBuffer; // the front buffer pointer changed
          continue;
        }
        if (r == SWAP_TERMINAL) {
          pos = 0;
          intent = SS_STOPPED;
          volume = 0.f;
        } else {
          silence = true; // underrun
        }
        break;
      }
      if (silence && x < length) {
        // The fade-out has reached silence, and a play() goes on from there
        // (issue #1540).
        if (intent == SS_WANTSTOPAUSE || intent == SS_WANTSTOSTOP) volume = 0.f;
        while (x < length) {
          FOREACH(filebuffer) * filebuffer[i].cursor++ = 0;
          x++;
        }
      }
    } else {
      // if we get here, pos is past the end or before the beginning
      // recalibrate position now. We can't simply set it to the end
      // or the beginning because this won't work with speed <> 1
      if (pos < 0) wrapBackward(pos, static_cast<Flt>(len)); // looping backwards
      if (pos >= len) {
        if (loop && len > 0)
          wrapForward(pos, static_cast<Flt>(len));
        else {
          // if no loop, fill the rest of the buffer with zero's
          pos = 0;
          intent = SS_STOPPED;
        }
      }
    }

    if (x >= length) {
      break;
    }

    goto startAgain;
  }

  // make sure position is reset to zero if playing has stopped during this read
  if (intent == SS_STOPPED) {
    pos = 0;
    // For a stopped stream, arm an async re-prime from frame 0 so the next play
    // starts at the beginning. No disk I/O on the audio thread (issue #185).
    // A backward stream starts again from its end, read from a `pos` of -1
    // (issue #1288).
    if (file->_streaming) {
      streamReprime(file, loop);
      if (file->_streamBackward.load(std::memory_order_relaxed)) pos = -1.f;
    }
  }
  return true;
}

Bool YSE::INTERNAL::abstractSoundFile::contains(const std::string& fileName) {
  return strcmp(this->fileName.c_str(), fileName.c_str()) == 0;
}

Bool YSE::INTERNAL::abstractSoundFile::contains(YSE::DSP::buffer* buffer) {
  return this->_audioBuffer == buffer;
}

Bool YSE::INTERNAL::abstractSoundFile::contains(MULTICHANNELBUFFER* buffer) {
  return this->_multiChannelBuffer == buffer;
}

YSE::INTERNAL::abstractSoundFile::~abstractSoundFile() {
  s_liveInstances.fetch_sub(1, std::memory_order_release);
}

Int YSE::INTERNAL::abstractSoundFile::channels() {
  return _channels;
}

UInt YSE::INTERNAL::abstractSoundFile::length() {
  return _length;
}

YSE::INTERNAL::FILESTATE YSE::INTERNAL::abstractSoundFile::getState() {
  return state;
}

YSE::INTERNAL::abstractSoundFile& YSE::INTERNAL::abstractSoundFile::reset() {
  // Called on stop (audio thread only — from read() and dspFunc_parseIntent).
  // Resets to frame 0 for the next play: the audio-owned front state is emptied
  // so the next read() swaps in a freshly-filled buffer, the next disk fill seeks
  // back to 0, and the generation is bumped so any fill that started before this
  // stop (stale position) is discarded rather than played on restart. The
  // prefetched back buffer is dropped for the same reason. (issue #185)
  //
  // "Frame 0" is the start of the stream's region (issue #1155), which is 0
  // unless region() narrowed it. A stream reading backward starts at the
  // region's end instead (issue #1288), its reader at a `pos` of -1.
  Long first = 0;
  Long last = 0;
  regionBounds(first, last);
  const Long start = _streamBackward.load(std::memory_order_relaxed) ? last : first;
  _frontValidFrames = 0;
  _frontTerminal = false;
  _frontBufferBase = start;
  retarget(start);
  return *this;
}

Bool YSE::INTERNAL::abstractSoundFile::loadStream() {
  // create(true) without the slow-pool hop (issue #1155): the caller is a
  // control or background thread that wants the stream ready when this
  // returns.
  if (state != NEW) return state == READY;
  _streaming = true;
  _endReached = false;
  _needsReset = false;
  state = LOADING;
  loadStreaming();
  return state == READY;
}

void YSE::INTERNAL::abstractSoundFile::region(Long start, Long end) {
  if (start < 0) start = 0;
  _regionStart.store(start, std::memory_order_relaxed);
  _regionEnd.store(end, std::memory_order_relaxed);
}

void YSE::INTERNAL::abstractSoundFile::prime(Long frame, Bool loop, Bool backward) {
  // Loader side, before the audio thread reads (issue #1155): the same fill
  // the slow pool does, into the front buffer, from `frame`. Not terminal, as
  // loadStreaming()'s first fill is not: the end is decided by the back-buffer
  // fills, which know the loop flag at the time.
  if (frame < 0) frame = 0;
  _streamBackward.store(backward, std::memory_order_relaxed);
  _seekTarget.store(frame, std::memory_order_relaxed);
  _needsReset = true;
  _filledGen = _fillGen.load(std::memory_order_relaxed);
  _backReady.store(false, std::memory_order_relaxed);
  if (!backward) {
    const UInt valid = fillBuffer(_iBuffer, loop, false);
    _frontValidFrames = static_cast<Long>(valid);
    _frontTerminal = false;
    _frontBufferBase = frame;
    return;
  }
  // Backward (issue #1288): the state seek(frame, loop, true) leaves, an empty
  // front buffer at `frame`, with the back buffer already filled and handed
  // over for the current generation, so the reader's first swap (from a `pos`
  // of -1) finds it. Not terminal, as above.
  const UInt valid = fillBuffer(_iBufferBack, loop, true);
  _frontValidFrames = 0;
  _frontTerminal = false;
  _frontBufferBase = frame;
  _backValidFrames.store(static_cast<Long>(valid), std::memory_order_relaxed);
  _backTerminal.store(false, std::memory_order_relaxed);
  _backLooped.store(loop, std::memory_order_relaxed);
  _backGen.store(_fillGen.load(std::memory_order_relaxed), std::memory_order_relaxed);
  _backReady.store(true, std::memory_order_release);
}

void YSE::INTERNAL::abstractSoundFile::seek(Long frame, Bool loop, Bool backward) {
  // Audio-thread entry point for a play-position change on a streaming sound
  // (issue #217). Like reset() this empties the audio-owned front state and bumps
  // the fill generation so any refill that started before this seek (stale
  // position) is discarded rather than played. The difference is the target
  // frame: the next disk fill seeks to `frame` instead of 0. The disk seek and
  // fill run on the slow pool (fillBuffer via requestRefill), never here.
  if (frame < 0) frame = 0;
  if (frame > _length) frame = _length;
  // The direction before the generation bump, so the fill reads it with the
  // target (issue #1288).
  _streamBackward.store(backward, std::memory_order_relaxed);
  _frontValidFrames = 0;
  _frontTerminal = false;
  _frontBufferBase = frame;
  retarget(frame);
  // Prompt the from-`frame` refill now so a read() soon after finds it ready.
  // The read() path re-requests if this one is dropped (stale back buffer), so
  // scheduling is guaranteed even under a racing in-flight fill.
  requestRefill(loop);
}

bool YSE::INTERNAL::abstractSoundFile::inUse(Flt dt) {
  // Runs on the slow-pool GC job (issue #186), never the audio thread. The idle
  // timer is advanced by the elapsed time the caller measured between GC passes
  // (previously Time().delta() accumulated per audio callback). clientList is
  // guarded because attach/release run on other threads.
  std::scoped_lock lk(clientListMutex);
  if (clientList.empty()) {
    idleTime += dt;
  }
  if (idleTime > 30) {
    return false;
  }
  return true;
}

void YSE::INTERNAL::abstractSoundFile::attach(YSE::SOUND::implementationObject* impl) {
  std::scoped_lock lk(clientListMutex);
  for (auto i = clientList.begin(); i != clientList.end(); ++i) {
    if (*i == impl) return;
  }
  clientList.emplace_front(impl);
}

void YSE::INTERNAL::abstractSoundFile::release(SOUND::implementationObject* impl) {
  std::scoped_lock lk(clientListMutex);
  auto previous = clientList.before_begin();
  for (auto i = clientList.begin(); i != clientList.end(); ++i) {
    if (*i == impl) {
      clientList.erase_after(previous);
      return;
    }
    previous++;
  }
  // this point should not be reached
  assert(false);
}

void YSE::INTERNAL::abstractSoundFile::run() {
  if (_streaming)
    loadStreaming();
  else
    loadNonStreaming();
}
