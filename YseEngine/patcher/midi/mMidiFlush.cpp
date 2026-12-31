// `.midiflush` (issue #537). See mMidiFlush.h for the design; this file is the
// wire format, the tracking state machine and the flush.
//
// No platform guard, deliberately — see the header.
#include "mMidiFlush.h"

#include "../pListArgs.h"
#include "../pObjectList.hpp"

#include <algorithm>
#include <cstddef>

using namespace YSE::PATCHER;

namespace {

  // The wire format. Spelled here rather than shared with mMidiCodec.cpp for
  // the reason that file gives for spelling it rather than sharing it with
  // mMidiIn.cpp: seven constants that have not changed since 1983 are not worth
  // a header binding two translation units together.
  constexpr unsigned char kStatusMask = 0xF0;
  constexpr unsigned char kChannelMask = 0x0F;
  constexpr unsigned char kDataMask = 0x7F;

  constexpr unsigned char kNoteOff = 0x80;
  constexpr unsigned char kNoteOn = 0x90;
  constexpr unsigned char kProgramChange = 0xC0;
  constexpr unsigned char kChannelPressure = 0xD0;

  constexpr unsigned char kFirstStatus = 0x80;
  constexpr unsigned char kSysExStart = 0xF0;
  constexpr unsigned char kSysExEnd = 0xF7;
  constexpr unsigned char kFirstSystem = 0xF0;
  constexpr unsigned char kFirstRealTime = 0xF8;

  constexpr int kByteMax = 255;

  // How many data bytes a channel-voice message of this status carries.
  int VoiceDataBytes(unsigned char status) {
    const unsigned char kind = status & kStatusMask;
    return (kind == kProgramChange || kind == kChannelPressure) ? 1 : 2;
  }

  // How many data bytes a system-common message carries. 0xF4 and 0xF5 are
  // undefined and read as carrying none, which is the reading that lets the
  // decoder recover at the next status byte rather than swallowing it.
  int SystemDataBytes(unsigned char status) {
    switch (status) {
    case 0xF1:
      return 1; // MIDI time code quarter frame
    case 0xF2:
      return 2; // song position pointer
    case 0xF3:
      return 1; // song select
    default:
      return 0; // tune request, end of exclusive, and the undefined pair
    }
  }

  // What `messageTurns::Owe` gets: everything that is sounding has to be released.
  constexpr unsigned kOwedRelease = 1;

  // Whether a message can end a note: a note-off or a note-on in it, or data bytes
  // in front, which are of a running status. The bytes of a dump are not.
  bool CanEndNote(const unsigned char* bytes, std::size_t count) {
    if (count == 0) return false;
    return bytes[0] < kFirstStatus || std::any_of(
                                          bytes, bytes + count,
                                          [](unsigned char byte) {
                                            return (byte & kStatusMask) == kNoteOff ||
                                                   (byte & kStatusMask) == kNoteOn;
                                          });
  }

  // Appends one number to a list being built, with the separator a list needs
  // between its atoms and none in front of its first. Allocation-free as long
  // as the caller reserved the string, which the constructor does; `WriteInt`
  // is the patcher's own decimal writer, which neither allocates nor reads
  // locale state.
  void AppendNumber(std::string& out, int value) {
    char digits[FORMAT_INT_WIDTH];
    const std::size_t written = WriteInt(value, digits);
    if (!out.empty()) out.push_back(' ');
    out.append(digits, written);
  }

} // namespace

#define className mMidiFlush

CONSTRUCT() {
  ADD_IN_0;
  REG_BANG_IN(Flush);
  REG_INT_IN(StreamInt);
  REG_FLOAT_IN(StreamFloat);
  REG_LIST_IN(StreamList);

  ADD_OUT_ANY;

  // Taken on the control thread before the object is wired: from here on the flush
  // only ever writes into storage that already exists. A byte is at most three
  // digits, and a space.
  scratch.reserve(static_cast<std::size_t>(MIDI_BYTE_LIST_MAX) * 4);

  ADD_DESCRIPTION("Passes a MIDI byte stream through and remembers which notes it left sounding. A "
                  "bang sends a note-off for each of them.");
  ADD_CATEGORY(pCategory::MIDI);

  INLET_DOC(0, "midi",
            "MIDI bytes as a list of byte values, a message from a sender object, or one int at a "
            "time; all pass through. A bang sends a note-off for every sounding note.",
            "0-255");
  OUTLET_DOC(0, "midi",
             "The stream, unchanged, plus the note-offs a bang sends, as lists such as 128 60 0.",
             "0-255");
}

INT_IN(StreamInt) {
  (void)inlet;
  // Not a MIDI byte. Ignored rather than clamped, which is `.midiparse`'s
  // reading: clamping would turn a stray number into a status byte and
  // desynchronise the stream that follows it.
  if (value < 0 || value > kByteMax) return;
  if (Refused()) return;
  const auto byte = (unsigned char)value;
  if (!turns.Enter()) {
    Wait(Message::KIND::BYTE, &byte, 1, thread);
    return;
  }
  Byte(byte);
  outputs[0].SendInt(value, thread);
  turns.Leave(*this, thread);
}

FLOAT_IN(StreamFloat) {
  StreamInt((int)value, inlet, thread);
}

LIST_IN(StreamList) {
  (void)inlet;
  if (Refused()) return;

  // On the stack, so nothing here allocates.
  unsigned char numbers[MIDI_BYTE_LIST_MAX];
  int count = 0;
  const midiByteList spelling = ReadMidiByteList(value, numbers, MIDI_BYTE_LIST_MAX, count);
  if (spelling == midiByteList::refused) {
    // A numeric list with a number that is not a byte in it, or one longer than
    // the buffer. Not a MIDI message: dropped whole rather than passed on in
    // part, which is `.midiout`'s reading and the safer one at a device.
    dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // The binary spelling: the characters are already the bytes.
  const bool binary = spelling == midiByteList::characters;
  const unsigned char* bytes =
      binary ? reinterpret_cast<const unsigned char*>(value.data()) : numbers;
  const std::size_t length = binary ? value.size() : (std::size_t)count;

  if (!turns.Enter()) {
    Wait(binary ? Message::KIND::CHARACTERS : Message::KIND::NUMBERS, bytes, length, thread);
    return;
  }
  for (std::size_t i = 0; i < length; i++)
    Byte(bytes[i]);

  // Passed on whole and in the spelling it arrived in, after the tracking, so
  // that the object's own idea of what is sounding is settled before anything
  // downstream can act on the message.
  outputs[0].SendList(value, thread);
  turns.Leave(*this, thread);
}

BANG_IN(Flush) {
  (void)inlet;
  if (Refused()) return;
  if (!turns.Enter()) {
    Wait(Message::KIND::FLUSH, nullptr, 0, thread);
    return;
  }
  Release(thread);
  turns.Leave(*this, thread);
}

bool mMidiFlush::Refused() {
  if (!turns.Nested()) return false;
  // A patch has wired this object's outlet back into its inlet, and neither the
  // decoder nor the flush is re-entrant.
  dropped.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void mMidiFlush::Wait(Message::KIND kind, const unsigned char* bytes, std::size_t count,
                      YSE::THREAD thread) {
  // Another thread is mid-message. Never waited for: this is a path the audio
  // callback takes.
  bool placed = false;
  if (count <= MIDI_BYTE_LIST_MAX && !turns.Owing()) {
    Message message;
    message.kind = kind;
    message.count = (std::uint16_t)count;
    std::copy_n(bytes, count, message.bytes);
    placed = turns.Push(message);
  }
  if (!placed) {
    if (kind != Message::KIND::FLUSH) dropped.fetch_add(1, std::memory_order_relaxed);
    if (kind == Message::KIND::FLUSH || CanEndNote(bytes, count)) turns.Owe(kOwedRelease);
  }
  turns.Settle(*this, thread);
}

void mMidiFlush::Carry(const Message& message, YSE::THREAD thread) {
  if (message.kind == Message::KIND::FLUSH) {
    Release(thread);
    return;
  }

  for (std::size_t i = 0; i < message.count; i++)
    Byte(message.bytes[i]);
  if (message.kind == Message::KIND::BYTE) {
    outputs[0].SendInt((int)message.bytes[0], thread);
    return;
  }
  scratch.clear();
  if (message.kind == Message::KIND::CHARACTERS) {
    scratch.append(reinterpret_cast<const char*>(message.bytes), message.count);
  } else {
    for (std::size_t i = 0; i < message.count; i++)
      AppendNumber(scratch, (int)message.bytes[i]);
  }
  outputs[0].SendList(scratch, thread);
}

void mMidiFlush::CatchUp(unsigned, YSE::THREAD thread) {
  Release(thread);
}

void mMidiFlush::Release(YSE::THREAD thread) {
  for (int channel = 0; channel < CHANNELS; channel++) {
    for (int word = 0; word < WORDS; word++) {
      const std::uint32_t bits = held[channel][word];
      if (bits == 0) continue;
      // Cleared before anything is sent, so an outlet wired somewhere that
      // reads this object back sees a set that is already emptied of what is
      // on its way out.
      held[channel][word] = 0;
      for (int bit = 0; bit < 32; bit++) {
        if ((bits & (1u << bit)) == 0) continue;
        heldCount--;
        Emit(channel, (word * 32) + bit, thread);
      }
    }
  }
}

void mMidiFlush::Teardown(YSE::THREAD thread) {
  // The patcher's stop pass (issue #758). A flush and nothing else — the same
  // handler a bang runs, re-entrancy guard included — because the whole point
  // of the pass is that at this moment the patch is still wired and this object
  // is still able to do what a bang would have made it do.
  Flush(0, thread);
}

void mMidiFlush::Byte(unsigned char value) {
  // A real-time message is one byte and may appear anywhere at all, including
  // between the bytes of another message. It disturbs neither running status
  // nor a dump in progress, which is the rule that lets a clock pass through a
  // chord without breaking it.
  if (value >= kFirstRealTime) return;

  if (value >= kFirstStatus) {
    // Any status byte ends a system-exclusive dump, whether or not the device
    // bothered to send an EOX first. Hardware does exactly this when it is
    // interrupted, and a decoder that waited for the EOX would swallow every
    // message after it — and with them every note-on inside.
    if (inSysEx) {
      inSysEx = false;
      if (value == kSysExEnd) return;
    }

    systemStatus = 0;
    systemNeeded = 0;
    dataCount = 0;

    if (value >= kFirstSystem) {
      // Every system message clears running status; real time does not, which
      // is handled above.
      runningStatus = 0;
      if (value == kSysExStart) {
        inSysEx = true;
        return;
      }
      const int needed = SystemDataBytes(value);
      if (needed > 0) {
        systemStatus = value;
        systemNeeded = needed;
      }
      return;
    }

    runningStatus = value;
    return;
  }

  // A data byte.
  if (inSysEx) return;

  if (systemStatus != 0) {
    // Counted through rather than read: the point of following a system message
    // at all is that its data bytes are not notes.
    systemNeeded--;
    if (systemNeeded <= 0) systemStatus = 0;
    return;
  }

  // No status to read it under: a stream joined part-way through, or a device
  // that sent rubbish. Dropped rather than guessed at.
  if (runningStatus == 0) return;

  data[dataCount] = value;
  dataCount++;
  if (dataCount < VoiceDataBytes(runningStatus)) return;

  // Running status: the count goes back to zero and the status stays, so the
  // next pair of data bytes is another message of the same kind.
  dataCount = 0;
  Voice(runningStatus);
}

void mMidiFlush::Voice(unsigned char status) {
  const unsigned char kind = status & kStatusMask;
  if (kind != kNoteOn && kind != kNoteOff) return;

  const int channel = (int)(status & kChannelMask);
  const int pitch = (int)(data[0] & kDataMask);
  // Both spellings of a release: a note-off message, and a note-on whose
  // velocity is 0. Folding them together here is not cosmetic — an object that
  // understood only one would flush notes the device had already let go.
  const bool on = (kind == kNoteOn) && ((data[1] & kDataMask) != 0);

  Mark(channel, pitch, on);
}

void mMidiFlush::Mark(int channel, int pitch, bool on) {
  std::uint32_t& word = held[channel][pitch / 32];
  const std::uint32_t bit = 1u << (pitch % 32);

  if (on) {
    if ((word & bit) == 0) {
      word |= bit;
      heldCount++;
    }
    return;
  }

  if ((word & bit) != 0) {
    word &= ~bit;
    heldCount--;
  }
}

void mMidiFlush::Emit(int channel, int pitch, YSE::THREAD thread) {
  scratch.clear();
  AppendNumber(scratch, (int)(kNoteOff | (unsigned char)channel));
  AppendNumber(scratch, pitch);
  // Release velocity 0: the conventional "no velocity information", and what
  // the devices that ignore release velocity — nearly all of them — expect.
  AppendNumber(scratch, 0);
  outputs[0].SendList(scratch, thread);
}

bool mMidiFlush::IsHeld(int channel, int pitch) const {
  // 1-16 from outside, as everywhere a patcher object reports a channel.
  if (channel < 1 || channel > CHANNELS) return false;
  if (pitch < 0 || pitch >= PITCHES) return false;
  return (held[channel - 1][pitch / 32] & (1u << (pitch % 32))) != 0;
}

#undef className
