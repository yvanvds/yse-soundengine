/*
  ==============================================================================

    player.cpp
    Created: 8 Apr 2015 5:16:24pm
    Author:  yvan

  ==============================================================================
*/

#include <cmath>
#include <utility>
#include "player.hpp"
#include "../internalHeaders.h"
#include "../music/note.hpp"
#include "../synth/synthImplementation.h" // instrument->sendMessage (#156, #1181)
#include "../synth/synthManager.h" // SYNTH::Manager().requestDeletePass (#1181)

namespace {
  // Drop the reference on a scale's or motif's implementation, if there is one.
  template <class T> void letGo(T*& held) {
    if (held != nullptr) held->release();
    held = nullptr;
  }
} // namespace

YSE::PLAYER::implementationObject::implementationObject(player* head,
                                                        SYNTH::implementationObject* instrument)
  : head(head),
    instrument(instrument),
    objectStatus(OBJECT_READY),
    waitTime(0.f),
    activeVoices(1),
    playing(false) {
  minimumPitch.set(0.f);
  maximumPitch.set(128.f);
  minimumVelocity.set(0.f);
  maximumVelocity.set(1.f);
  minGap.set(0.f);
  maxGap.set(1.f);
  minLength.set(0.1f);
  maxLength.set(1.f);
  numVoices.set(1.f);

  // Preallocate every audio-thread pool up to its fixed ceiling so the note
  // generator in update() never allocates (issue #195). All the voices exist
  // up front; activeVoices selects how many are live. Each voice's motif buffer
  // and the shared note / motif pools are reserved once here.
  notes.reserve(MAX_NOTES);
  motifs.reserve(MAX_MOTIFS);
  voices.reserve(MAX_VOICES);
  for (UInt i = 0; i < MAX_VOICES; i++) {
    voices.emplace_back(false);
    voices.back().motif.reserve(MAX_MOTIF_NOTES);
  }
  voices[0].isActive = true;

  if (instrument != nullptr) instrument->retainPlayer(); // dropped on retirement (#1181)
  if (head != nullptr) head->pimpl = this;
}

// The references on the scales, the motifs and the synth are dropped in the
// retirement tick, not here: at the end of the process their managers can be gone.
YSE::PLAYER::implementationObject::~implementationObject() {
  if (head.load() != nullptr) {
    head.load()->pimpl = nullptr;
  }
}

bool YSE::PLAYER::implementationObject::update(Flt delta) {
  // The interface first: once it is gone no message follows, so the loop below
  // sees every scale and motif the player was given (#1566).
  const bool orphaned = head.load() == nullptr;

  // parse messages
  messageObject message;
  while (messages.try_pop(message)) {
    parseMessage(message);
  }

  if (orphaned) {
    // The interface is gone. Release any notes still sounding on the synth so a
    // mid-note teardown does not leave hanging voices, then signal the manager
    // to retire us. This runs on the audio thread (the same thread that
    // generates and expires notes), so touching `notes` here is race-free — it
    // is the old removeInterface() note-off loop moved onto the correct thread
    // and guarded against the no-synth case (#156).
    //
    // `instrument` is the synth's implementation, kept alive by this player's
    // reference, so the flush is safe even if the synth interface was destroyed
    // before this tick (#1181). The reference is dropped only after the last
    // push; a delete pass may already have skipped the synth impl on our
    // account, so ask for another one.
    if (instrument != nullptr) {
      for (auto& n : notes)
        sendNote(false, n);
      instrument->releasePlayer();
      instrument = nullptr;
      SYNTH::Manager().requestDeletePass();
    }
    notes.clear();
    letGo(currentScale);
    letGo(fadeScale);
    for (auto& m : motifs)
      letGo(m.motif);
    motifs.clear();
    return false;
  }

  // update notes and delete on note off. Swap-and-pop keeps this allocation-free
  // (pop_back never releases the reserved buffer) on the audio thread (#195).
  {
    UInt i = 0;
    while (i < notes.size()) {
      if (!notes[i].update(delta)) {
        // A finished note releases its voice on the synth (#156). Guarded so a
        // player with no attached synth (tests) still expires notes normally.
        if (instrument != nullptr) sendNote(false, notes[i]);
        notes[i] = notes.back();
        notes.pop_back();
      } else
        i++;
    }
  }

  // update all modifiers
  minimumPitch.update(delta);
  maximumPitch.update(delta);
  minimumVelocity.update(delta);
  maximumVelocity.update(delta);
  minGap.update(delta);
  maxGap.update(delta);
  minLength.update(delta);
  maxLength.update(delta);
  numVoices.update(delta);
  partialMotif.update(delta);
  playMotif.update(delta);
  motifToScale.update(delta);
  scale.update(delta);
  if (fadeScale != nullptr && !scale.isFading()) {
    letGo(currentScale);
    std::swap(currentScale, fadeScale);
  }

  // don't play new notes if we're stopped
  if (!playing) return true;

  // adjust number of active voices if needed. All MAX_VOICES voices are
  // preallocated, so growing just flips isActive — never allocates — and the
  // fixed polyphony ceiling caps activeVoices at voices.size() (#195).
  while ((UInt)numVoices() > activeVoices && activeVoices < voices.size()) {
    voices[activeVoices].isActive = true;
    activeVoices++;
  }

  while ((UInt)numVoices() < activeVoices && activeVoices > 0) {
    voices[activeVoices - 1].isActive = false;
    activeVoices--;
  }

  // evaluate voices state
  for (UInt i = 0; i < voices.size(); i++) {

    // check motif if it's playing
    if (voices[i].motifPlaying) {
      setVoiceFromMotif(voices[i], delta);
    }

    else if (voices[i].isActive) {
      voices[i].duration -= delta;
      if (voices[i].duration <= 0) {
        // first check if a motif should be played
        MOTIF::implementationObject* next = nullptr;
        if (!motifs.empty() && RandomF() < playMotif()) next = pickMotif();
        if (next != nullptr) {
          voices[i].motifPlaying = true;
          setVoiceFromMotif(voices[i], delta, next);
        }
        // else insert rest if desired
        else if (voices[i].notePlaying && maxGap() > 0) {
          voices[i].duration = RandomF(minGap(), maxGap());
          voices[i].notePlaying = false;
        }
        // else play a random note
        else {
          voices[i].duration = RandomF(minLength(), maxLength());
          voices[i].notePlaying = true;
          Flt pitch = static_cast<Flt>(
              Random(static_cast<Int>(minimumPitch()), static_cast<Int>(maximumPitch())));
          if (scale.isSet()) pitch = scale()->getNearest(pitch);
          // Drop the note rather than grow the pool if the note ceiling is hit,
          // keeping generation allocation-free on the audio thread (#195).
          if (notes.size() < notes.capacity()) {
            notes.emplace_back(pitch, RandomF(minimumVelocity(), maximumVelocity()),
                               voices[i].duration);
            // Start the note on the synth (#156). sendNote() is a
            // non-allocating try_push onto the synth's SPSC inbox.
            if (instrument != nullptr) sendNote(true, notes.back());
          }
        }
      }
    }
  }

  return true;
}

YSE::MOTIF::implementationObject* YSE::PLAYER::implementationObject::pickMotif() {
  // A motif without notes does not count: the host has not filled it yet, or has
  // cleared it to fill it again (#1567).
  // TODO is this really the best way to select a motif on weight?
  UInt totalWeight = 0;
  MOTIF::implementationObject* picked = nullptr;
  for (const auto& m : motifs) {
    if (m.motif->size() == 0) continue;
    if (picked == nullptr) picked = m.motif; // when no motif has a weight
    totalWeight += m.weight;
  }

  const UInt weight = Random(totalWeight);
  totalWeight = 0;
  for (const auto& m : motifs) {
    if (m.motif->size() == 0) continue;
    totalWeight += m.weight;
    if (weight < totalWeight) return m.motif;
  }
  return picked;
}

void YSE::PLAYER::implementationObject::setVoiceFromMotif(voice& v, Flt delta,
                                                          MOTIF::implementationObject* m) {
  if (m != nullptr) {
    if (RandomF() < partialMotif()) {
      // copy just a part from the motif
      UInt start = Random(m->size() - 1);
      UInt count = 1 + Random(m->size() - start - 1);
      UInt end = start + count;
      // Never copy past the voice's reserved motif buffer (#195).
      if (end - start > v.motif.capacity()) end = start + static_cast<UInt>(v.motif.capacity());

      Flt offset = m->getNote(start).getPosition();
      for (; start < end; start++) {
        v.motif.emplace_back(m->getNote(start));
        v.motif.back().setPosition(v.motif.back().getPosition() - offset);
      }

      v.duration = v.motif.back().getPosition() + v.motif.back().getLength();
    } else {
      UInt count = m->size();
      // Never copy past the voice's reserved motif buffer (#195).
      if (count > v.motif.capacity()) count = static_cast<UInt>(v.motif.capacity());
      for (UInt i = 0; i < count; i++) {
        v.motif.emplace_back(m->getNote(i));
      }
      v.duration = m->getLength();
    }

    // transpose within range
    Flt transposition;
    if (m->getValidPitches() != nullptr && m->getValidPitches()->size()) {
      Flt pitch = static_cast<Flt>(m->getValidPitches()->getNearest(static_cast<Flt>(
          (Random(static_cast<Int>(minimumPitch()), static_cast<Int>(maximumPitch()))))));
      transposition = pitch - v.motif[0].getPitch();
    } else {
      transposition =
          static_cast<Flt>(Random(static_cast<Int>(minimumPitch() - v.motif[0].getPitch()),
                                  static_cast<Int>(maximumPitch() - v.motif[0].getPitch())));
    }
    FOREACH(v.motif) {
      v.motif[i].setPitch(v.motif[i].getPitch() + transposition);
    }

    // set volume
    v.motifVolume = RandomF(minimumVelocity(), maximumVelocity());

    v.motifPos = 0;
    v.motifTime = 0;
  }

  // The end of this block, in seconds from the start of the motif. Add the block
  // once only: the notes and the end of the motif go by the same time (#1568).
  v.motifTime += delta;

  while (v.motifPos < v.motif.size() && v.motif[v.motifPos].getPosition() < v.motifTime) {
    MUSIC::note note;
    note = v.motif[v.motifPos];
    // TODO implement other channels later
    note.setChannel(1);
    note.setVolume(note.getVolume() * v.motifVolume);
    if (scale.isSet() && RandomF() < motifToScale()) {
      note.setPitch(scale()->getNearest(note.getPitch()));
    }
    // Drop rather than grow the pool if the note ceiling is hit (#195).
    if (notes.size() < notes.capacity()) {
      notes.push_back(note);
      // Start the motif note on the synth (#156).
      if (instrument != nullptr) sendNote(true, note);
    }
    v.motifPos++;
  }

  if (v.motifTime >= v.duration) {
    v.motif.clear();
    v.motifPlaying = false;
    v.duration = 0;
  }
}

void YSE::PLAYER::implementationObject::useScale(SCALE::implementationObject* next, Flt time) {
  next->sync(); // its pitches, also when no engine update has followed them yet
  letGo(fadeScale);
  if (scale.isSet() && time > 0) {
    fadeScale = next;
  } else {
    letGo(currentScale);
    currentScale = next;
  }
  scale.set(next, time);
}

void YSE::PLAYER::implementationObject::sendNote(bool on, const MUSIC::note& note) {
  // Same message and rounding as SYNTH::interfaceObject::noteOn/noteOff(note),
  // pushed straight onto the impl so the interface is never needed (#1181).
  SYNTH::messageObject m;
  const int channel = note.getChannel();
  const int pitch = static_cast<int>(std::lround(note.getPitch()));
  if (on) {
    m.ID = SYNTH::NOTE_ON;
    m.noteOn.channel = channel;
    m.noteOn.note = pitch;
    m.noteOn.velocity = note.getVolume();
  } else {
    m.ID = SYNTH::NOTE_OFF;
    m.noteOff.channel = channel;
    m.noteOff.note = pitch;
    m.noteOff.velocity = note.getVolume();
  }
  instrument->sendMessage(m);
}

void YSE::PLAYER::implementationObject::removeInterface() {
  // Called from ~player on the interface thread — just publish the orphaning.
  // Outstanding notes are released on the audio thread by update() when it next
  // observes head == nullptr, so the note-off loop that used to live here (and
  // would have raced the audio thread over `notes`) is gone (#156).
  head.store(nullptr);
}

void YSE::PLAYER::implementationObject::parseMessage(const messageObject& message) {
  switch (message.ID) {
  case PLAY:
    playing = message.boolValue;
    break;
  case MIN_PITCH:
    minimumPitch.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MAX_PITCH:
    maximumPitch.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MIN_VELOCITY:
    minimumVelocity.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MAX_VELOCITY:
    maximumVelocity.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MIN_GAP:
    minGap.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MAX_GAP:
    maxGap.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MIN_LENGTH:
    minLength.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MAX_LENGTH:
    maxLength.set(message.floatPair[0], message.floatPair[1]);
    break;
  case VOICES:
    numVoices.set(message.floatPair[0], message.floatPair[1]);
    break;
  case SCALE:
    useScale(static_cast<SCALE::implementationObject*>(message.object.ptr), message.object.time);
    break;
  case ADD_MOTIF:
    wMotif m;
    m.motif = (MOTIF::implementationObject*)message.object.ptr;
    m.motif->sync(); // its notes, also when no engine update has followed them yet
    m.weight = static_cast<UInt>(message.object.time);
    FOREACH(motifs) {
      // no doubles!
      if (motifs[i].motif == m.motif) assert(false);
    }
    // Bounded by MAX_MOTIFS so the motif pool never reallocates on the audio
    // thread; extra motifs past the ceiling are ignored (#195).
    if (motifs.size() < motifs.capacity())
      motifs.emplace_back(m);
    else
      letGo(m.motif);
    break;
  case REM_MOTIF:
    FOREACH(motifs) {
      if (motifs[i].motif == (MOTIF::implementationObject*)message.object.ptr) {
        letGo(motifs[i].motif);
        motifs.erase(motifs.begin() + i);
        break;
      }
    }
    break;
  case ADJUST_MOTIF:
    FOREACH(motifs) {
      if (motifs[i].motif == (MOTIF::implementationObject*)message.object.ptr) {
        motifs[i].weight = (UInt)message.object.time;
        break;
      }
    }
    break;
  case PARTIAL_MOTIF:
    partialMotif.set(message.floatPair[0], message.floatPair[1]);
    break;
  case PLAY_MOTIF:
    playMotif.set(message.floatPair[0], message.floatPair[1]);
    break;
  case MOTIF_FITS_SCALE:
    motifToScale.set(message.floatPair[0], message.floatPair[1]);
    break;
  }
}