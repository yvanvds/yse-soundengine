// `.midiparse` and `.midiformat` (issue #530). See mMidiCodec.h for the
// design; this file is the wire format and the two state machines.
//
// No platform guard, deliberately — see the header.
#include "mMidiCodec.h"

#include "../pListArgs.h"
#include "../pObjectList.hpp"

#include <cstddef>

using namespace YSE::PATCHER;

namespace {

  // The wire format. Spelled here rather than shared with mMidiIn.cpp on
  // purpose: that file is compiled only where a MIDI device backend exists and
  // this one is compiled everywhere, so a shared header would be the only way
  // to link them — for seven constants that have not changed since 1983.
  constexpr unsigned char kStatusMask = 0xF0;
  constexpr unsigned char kChannelMask = 0x0F;
  constexpr unsigned char kDataMask = 0x7F;

  constexpr unsigned char kNoteOff = 0x80;
  constexpr unsigned char kNoteOn = 0x90;
  constexpr unsigned char kPolyPressure = 0xA0;
  constexpr unsigned char kControlChange = 0xB0;
  constexpr unsigned char kProgramChange = 0xC0;
  constexpr unsigned char kChannelPressure = 0xD0;
  constexpr unsigned char kPitchBend = 0xE0;

  constexpr unsigned char kFirstStatus = 0x80;
  constexpr unsigned char kSysExStart = 0xF0;
  constexpr unsigned char kSysExEnd = 0xF7;
  constexpr unsigned char kFirstSystem = 0xF0;
  constexpr unsigned char kFirstRealTime = 0xF8;

  constexpr int kByteMax = 255;

  // How many data bytes a channel-voice message of this status carries. Program
  // change and channel pressure take one; everything else takes two.
  int VoiceDataBytes(unsigned char status) {
    const unsigned char kind = status & kStatusMask;
    return (kind == kProgramChange || kind == kChannelPressure) ? 1 : 2;
  }

  // How many data bytes a system-common message carries. 0xF4 and 0xF5 are
  // undefined and read as carrying none, which is the reading that lets the
  // parser recover at the next status byte rather than swallowing it.
  int SystemDataBytes(unsigned char status) {
    switch (status) {
    case 0xF1:
      return 1; // MIDI time code quarter frame
    case 0xF2:
      return 2; // song position pointer
    case 0xF3:
      return 1; // song select
    default:
      return 0; // tune request, and the undefined pair
    }
  }

  // Appends one number to a list being built, with the separator a list needs
  // between its atoms and none in front of its first. Allocation-free as long
  // as the caller reserved the string, which both objects do in their
  // constructors; `WriteInt` is the patcher's own decimal writer, which neither
  // allocates nor reads locale state.
  void AppendNumber(std::string& out, int value) {
    char digits[FORMAT_INT_WIDTH];
    const std::size_t written = WriteInt(value, digits);
    if (!out.empty()) out.push_back(' ');
    out.append(digits, written);
  }

  int Clamp(int value, int low, int high) {
    if (value < low) return low;
    if (value > high) return high;
    return value;
  }

  int Clamp7(int value) {
    return Clamp(value, 0, 127);
  }

  // The `.midiformat`s that this thread is sending from. A message that comes back
  // from the outlet finds its own among them, and there is no guard that two threads
  // could meet in.
  class sendingScope {
  public:
    explicit sendingScope(const mMidiFormat* sender) : sender_(sender), outer_(innermost) {
      innermost = this;
    }
    ~sendingScope() {
      innermost = outer_;
    }
    sendingScope(const sendingScope&) = delete;
    sendingScope& operator=(const sendingScope&) = delete;
    sendingScope(sendingScope&&) = delete;
    sendingScope& operator=(sendingScope&&) = delete;

    static bool Holds(const mMidiFormat* sender) {
      for (const sendingScope* scope = innermost; scope != nullptr; scope = scope->outer_)
        if (scope->sender_ == sender) return true;
      return false;
    }

  private:
    static thread_local const sendingScope* innermost;
    const mMidiFormat* sender_;
    const sendingScope* outer_;
  };

  thread_local const sendingScope* sendingScope::innermost = nullptr;

} // namespace

// ─── .midiparse ─────────────────────────────────────────────────────────────

#define className mMidiParse

CONSTRUCT() {
  ADD_IN_0;
  REG_INT_IN(ParseInt);
  REG_FLOAT_IN(ParseFloat);
  REG_LIST_IN(ParseList);

  ADD_OUT_LIST; // 0 note
  ADD_OUT_LIST; // 1 polyphonic key pressure
  ADD_OUT_LIST; // 2 control change
  ADD_OUT_INT; // 3 program change
  ADD_OUT_INT; // 4 channel aftertouch
  ADD_OUT_INT; // 5 pitch bend
  ADD_OUT_INT; // 6 channel
  ADD_OUT_LIST; // 7 everything else

  // The object's whole allocation, taken on the control thread before it is
  // wired: from here on a byte arriving on the audio thread only ever appends
  // into storage that already exists.
  raw.reserve(static_cast<std::size_t>(RAW_CHUNK_BYTES) * (FORMAT_INT_WIDTH + 1));
  scratch.reserve(static_cast<std::size_t>(2) * (FORMAT_INT_WIDTH + 1));

  ADD_DESCRIPTION("Splits a raw MIDI byte stream into notes, controllers, program changes, "
                  "pressure, pitch bend and channel. Messages it does not decode leave the "
                  "rightmost outlet as bytes.");
  ADD_CATEGORY(pCategory::MIDI);

  INLET_DOC(0, "midi",
            "MIDI bytes, one int at a time or as a list of byte values. A value outside 0-255 is "
            "ignored.",
            "0-255");
  OUTLET_DOC(0, "note", "Note as \"pitch velocity\"; a release reports velocity 0.", "0-127 0-127");
  OUTLET_DOC(1, "poly", "Polyphonic key pressure as \"pitch pressure\".", "0-127 0-127");
  OUTLET_DOC(2, "control", "Control change as \"controller value\".", "0-127 0-127");
  OUTLET_DOC(3, "program", "Program change, numbered from 1.", "1-128");
  OUTLET_DOC(4, "aftertouch", "Channel pressure: one value for the whole channel.", "0-127");
  OUTLET_DOC(5, "bend", "Pitch bend, coarse byte only, 64 at rest.", "0-127");
  OUTLET_DOC(6, "channel", "The channel the message arrived on. Sent before the typed outlet.",
             "1-16");
  OUTLET_DOC(7, "raw",
             "Every other message as a list of byte values: system exclusive, song position, time "
             "code, clock and the rest.",
             "0-255");
}

INT_IN(ParseInt) {
  (void)inlet;
  // Not a MIDI byte. Ignored rather than clamped: clamping would turn a stray
  // number into a status byte and desynchronise the stream that follows it.
  if (value < 0 || value > kByteMax) return;
  Read([value](auto&& with) { with((unsigned char)value); }, thread);
}

FLOAT_IN(ParseFloat) {
  ParseInt((int)value, inlet, thread);
}

LIST_IN(ParseList) {
  (void)inlet;
  // The guard is taken once for the whole list rather than per byte, so the
  // bytes of one message cannot be interleaved with another thread's.
  Read(
      [&value](auto&& with) {
        std::size_t cursor = 0;
        int number = 0;
        while (ReadIntArgAt(value, cursor, number)) {
          if (number < 0 || number > kByteMax) continue;
          with((unsigned char)number);
        }
      },
      thread);
}

template <typename Bytes> void mMidiParse::Read(const Bytes& bytes, YSE::THREAD thread) {
  if (turns.Nested()) {
    // A patch has wired this object's outlet back into its inlet, and the state
    // machine is not re-entrant.
    dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (turns.Enter()) {
    bytes([&](unsigned char byte) { Byte(byte, thread); });
    turns.Leave(*this, thread);
    return;
  }
  // Another thread is mid-message. Never waited for: this is a path the audio
  // callback takes.
  if (!LeaveBytes(turns, lost, bytes)) dropped.fetch_add(1, std::memory_order_relaxed);
  turns.Settle(*this, thread);
}

void mMidiParse::Carry(const midiBytes& message, YSE::THREAD thread) {
  for (int i = 0; i < message.count; i++)
    Byte(message.bytes[i], thread);
}

void mMidiParse::CatchUp(unsigned owed, YSE::THREAD thread) {
  if ((owed & byteOwed::RELEASE) != 0) {
    held.Release([&](int channel, int pitch) {
      Voice((unsigned char)(kNoteOff | channel), pitch, 0, thread);
    });
  }
  if ((owed & byteOwed::LOST) != 0) Skip(lost.Take(turns), thread);
}

void mMidiParse::Skip(const byteGap& gap, YSE::THREAD thread) {
  if (gap.Empty()) return;
  if (gap.status != 0 || inSysEx || systemStatus != 0) {
    // What the stream was in the middle of has ended, or has a hole in it.
    RawFlush(thread);
    inSysEx = false;
    systemStatus = 0;
    systemNeeded = 0;
    dataCount = 0;
    runningStatus = gap.status < kFirstSystem ? gap.status : 0;
  }
  if (!gap.data || runningStatus == 0 || VoiceDataBytes(runningStatus) == 1) return;
  // Half of a pair can be lost, and then the other half is still to come.
  dataCount = (dataCount + (gap.odd ? 1 : 0)) % 2;
  data[0] = gap.last;
}

void mMidiParse::Byte(unsigned char value, YSE::THREAD thread) {
  if (value >= kFirstRealTime) {
    // A real-time message is one byte and may appear anywhere at all, including
    // between the bytes of another message. Reported at once, on its own, and
    // disturbing neither running status nor a dump in progress — which is why
    // it is built in `scratch` rather than in the raw buffer.
    scratch.clear();
    AppendNumber(scratch, (int)value);
    outputs[7].SendList(scratch, thread);
    return;
  }

  if (value >= kFirstStatus) {
    // Any status byte ends a system-exclusive dump, whether or not the device
    // bothered to send an EOX first. Hardware does exactly this when it is
    // interrupted, and a parser that waited for the EOX would swallow every
    // message after it.
    if (inSysEx) {
      if (value == kSysExEnd) RawByte(value, thread);
      RawFlush(thread);
      inSysEx = false;
      if (value == kSysExEnd) return;
    } else if (value == kSysExEnd) {
      // An EOX with no dump in front of it. Reported rather than swallowed: the
      // raw outlet is where the protocol goes, including the parts of it that
      // arrive out of order.
      RawBegin();
      RawByte(value, thread);
      RawFlush(thread);
      return;
    }

    systemStatus = 0;
    systemNeeded = 0;
    dataCount = 0;

    if (value >= kFirstSystem) {
      // Every system message clears running status. Real time does not, which
      // is handled above — that distinction is the whole reason a clock can
      // pass through a chord without breaking it.
      runningStatus = 0;
      RawBegin();
      RawByte(value, thread);
      if (value == kSysExStart) {
        inSysEx = true;
        return;
      }
      const int needed = SystemDataBytes(value);
      if (needed == 0) {
        RawFlush(thread);
        return;
      }
      systemStatus = value;
      systemNeeded = needed;
      return;
    }

    runningStatus = value;
    return;
  }

  // A data byte.
  if (inSysEx) {
    RawByte(value, thread);
    return;
  }

  if (systemStatus != 0) {
    RawByte(value, thread);
    systemNeeded--;
    if (systemNeeded <= 0) {
      RawFlush(thread);
      systemStatus = 0;
    }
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
  Voice(runningStatus, (int)(data[0] & kDataMask), (int)(data[1] & kDataMask), thread);
}

void mMidiParse::Voice(unsigned char status, int first, int second, YSE::THREAD thread) {
  const int channel = (int)(status & kChannelMask);
  // Right to left, as the input family sends: the channel is out before
  // anything the typed outlet triggers downstream can ask for it.
  outputs[6].SendInt(channel + 1, thread);

  switch (status & kStatusMask) {
  case kNoteOn:
    held.Mark(channel, first, second != 0);
    Pair(0, first, second, thread);
    break;
  // Max's rule, shared with `.notein`: a note-off reports velocity 0 rather
  // than the release velocity it carries, so the two spellings of a release
  // are one shape downstream.
  case kNoteOff:
    held.Mark(channel, first, false);
    Pair(0, first, 0, thread);
    break;
  case kPolyPressure:
    Pair(1, first, second, thread);
    break;
  case kControlChange:
    Pair(2, first, second, thread);
    break;
  case kProgramChange:
    outputs[3].SendInt(first + 1, thread);
    break;
  case kChannelPressure:
    outputs[4].SendInt(first, thread);
    break;
  // The wire sends the fine byte first; reporting the coarse one alone is
  // what makes this the 7-bit reading `.bendin` also gives.
  case kPitchBend:
    outputs[5].SendInt(second, thread);
    break;
  default:
    break;
  }
}

void mMidiParse::Pair(int outlet, int first, int second, YSE::THREAD thread) {
  scratch.clear();
  AppendNumber(scratch, first);
  AppendNumber(scratch, second);
  outputs[(std::size_t)outlet].SendList(scratch, thread);
}

void mMidiParse::RawBegin() {
  raw.clear();
  rawCount = 0;
}

void mMidiParse::RawByte(unsigned char value, YSE::THREAD thread) {
  if (rawCount >= RAW_CHUNK_BYTES) {
    // A dump longer than the buffer leaves in consecutive chunks rather than
    // growing the buffer (which would allocate on the audio thread) or losing
    // its tail (which would corrupt the dump silently).
    outputs[7].SendList(raw, thread);
    raw.clear();
    rawCount = 0;
  }
  AppendNumber(raw, (int)value);
  rawCount++;
}

void mMidiParse::RawFlush(YSE::THREAD thread) {
  if (rawCount == 0) return;
  outputs[7].SendList(raw, thread);
  raw.clear();
  rawCount = 0;
}

#undef className

// ─── .midiformat ────────────────────────────────────────────────────────────

#define className mMidiFormat

CONSTRUCT() {
  // Max's seven inlets in Max's order, so a patch brought across wires the
  // same, plus the raw passthrough after them — see the header for why it is
  // last rather than beside the other message inlets.
  ADD_IN_0;
  REG_INT_IN(FormatInt);
  REG_FLOAT_IN(FormatFloat);
  REG_LIST_IN(FormatList);

  for (int i = 1; i < 8; i++) {
    inputs.emplace_back(this, false, i);
    REG_INT_IN(FormatInt);
    REG_FLOAT_IN(FormatFloat);
    // A list only means something on the inlets that take two numbers and on
    // the raw passthrough. Registering it nowhere else keeps
    // GetAcceptedTypes() reporting the real contract — the `.zl` / `.pack`
    // discipline.
    if (i == 1 || i == 2 || i == 7) REG_LIST_IN(FormatList);
  }

  ADD_OUT_LIST;

  ADD_DESCRIPTION("Builds raw MIDI messages from notes, controllers, program changes, pressure and "
                  "pitch bend. The inverse of .midiparse; each message leaves as a list of byte "
                  "values.");
  ADD_CATEGORY(pCategory::MIDI);

  INLET_DOC(0, "note",
            "\"pitch velocity\"; a bare pitch sends velocity 0, a release. Sends a note-on.",
            "0-127 0-127");
  INLET_DOC(1, "poly", "Polyphonic key pressure as \"pitch pressure\"; a bare pitch sends 0.",
            "0-127 0-127");
  INLET_DOC(2, "control", "Control change as \"controller value\"; a bare number sends value 0.",
            "0-127 0-127");
  INLET_DOC(3, "program", "Program change, numbered from 1.", "1-128");
  INLET_DOC(4, "aftertouch", "Channel pressure: one value for the whole channel.", "0-127");
  INLET_DOC(5, "bend", "Pitch bend, coarse byte, 64 at rest. The fine byte is sent as 0.", "0-127");
  INLET_DOC(6, "channel", "Channel for the messages that follow. Stores only; starts at 1.",
            "1-16");
  INLET_DOC(7, "raw",
            "Byte values passed straight to the outlet, as a list or one at a time. A value "
            "outside 0-255 is dropped; a list is cut at 128 bytes.",
            "0-255");
  OUTLET_DOC(0, "midi",
             "One message per list, such as 144 60 100: a note-on for middle C, velocity 100, "
             "channel 1.",
             "0-255");
}

INT_IN(FormatInt) {
  if (Refused()) return;
  const sendingScope sending(this);
  switch (inlet) {
  case 0:
  case 1:
  case 2:
    // Max: a bare number on a two-number inlet is the first of the pair, the
    // second being 0 — a release, a released key and a controller at zero.
    Two(inlet, value, 0, thread);
    break;
  case 3:
    Emit(kProgramChange, Clamp(value, 1, 128) - 1, thread);
    break;
  case 4:
    Emit(kChannelPressure, Clamp7(value), thread);
    break;
  // The wire sends the fine byte first. This object is the 7-bit half of the
  // pair, so it sends 0 for it.
  case 5:
    Emit(kPitchBend, 0, Clamp7(value), thread);
    break;
  case 6:
    channel.Set(Clamp(value, 1, 16));
    break;
  case 7:
    if (value < 0 || value > kByteMax) {
      dropped.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    outputs[0].SendList(FormatIntList(&value, 1), thread);
    break;
  default:
    break;
  }
}

FLOAT_IN(FormatFloat) {
  FormatInt((int)value, inlet, thread);
}

LIST_IN(FormatList) {
  if (Refused()) return;
  const sendingScope sending(this);
  if (inlet == 7) {
    Raw(value, thread);
    return;
  }

  std::size_t cursor = 0;
  int first = 0;
  int second = 0;
  if (ReadIntArgAt(value, cursor, first)) {
    if (!ReadIntArgAt(value, cursor, second)) second = 0;
    Two(inlet, first, second, thread);
  }
}

void mMidiFormat::Raw(const std::string& bytes, YSE::THREAD thread) {
  // The one message that is too long to be built on the stack.
  const sendTexts::lease lease(texts);
  std::string* const text = lease.Get();
  if (text == nullptr) {
    dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  text->clear();
  std::size_t cursor = 0;
  int count = 0;
  int number = 0;
  bool refused = false;
  while (ReadIntArgAt(bytes, cursor, number)) {
    if (count >= RAW_MAX_BYTES) {
      refused = true;
      break;
    }
    if (number < 0 || number > kByteMax) {
      refused = true;
      continue;
    }
    AppendNumber(*text, number);
    count++;
  }
  if (refused) dropped.fetch_add(1, std::memory_order_relaxed);
  if (count > 0) outputs[0].SendList(*text, thread);
}

void mMidiFormat::Two(int inlet, int first, int second, YSE::THREAD thread) {
  switch (inlet) {
  case 0:
    Emit(kNoteOn, Clamp7(first), Clamp7(second), thread);
    break;
  case 1:
    Emit(kPolyPressure, Clamp7(first), Clamp7(second), thread);
    break;
  case 2:
    Emit(kControlChange, Clamp7(first), Clamp7(second), thread);
    break;
  default:
    break;
  }
}

void mMidiFormat::Emit(unsigned char status, int first, int second, YSE::THREAD thread) {
  const int message[3] = {status + Channel() - 1, first, second};
  outputs[0].SendList(FormatIntList(message, 3), thread);
}

void mMidiFormat::Emit(unsigned char status, int first, YSE::THREAD thread) {
  const int message[2] = {status + Channel() - 1, first};
  outputs[0].SendList(FormatIntList(message, 2), thread);
}

bool mMidiFormat::Refused() {
  if (!sendingScope::Holds(this)) return false;
  dropped.fetch_add(1, std::memory_order_relaxed);
  return true;
}

#undef className
