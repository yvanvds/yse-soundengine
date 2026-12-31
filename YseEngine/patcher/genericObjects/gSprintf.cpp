#include "gSprintf.h"
#include "../../implementations/logImplementation.h"
#include "../coldText.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include <cmath>
#include <utility>

using namespace YSE::PATCHER;

#define className gSprintf

namespace {

  // The separators Parameters::Set and the list outlets use. Hand-rolled rather
  // than std::isspace, which reads locale state another thread may be mutating
  // and is undefined for a negative char.
  inline bool IsSeparator(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
  }

  // C's default for %f without a precision.
  constexpr int kDefaultPrecision = 6;

  // Longest single rendered value, before padding: a sign, up to nineteen whole
  // digits, a decimal point and PRECISION_MAX decimals is thirty characters, and
  // the exponent-form fallback below needs kExprValueTextMax.
  constexpr std::size_t kRawMax = 48;

  // Room reserved in the output buffer per slot: the widest field a specifier
  // may ask for (WIDTH_MAX), the longest symbol a %s may hold (TOKEN_CAPACITY)
  // and the longest number the writers below can produce all fit inside this,
  // with slack.
  constexpr std::size_t kSlotOutputMax = 96;

  // Powers of ten for the fixed-point writer, indexed by precision. Two tables
  // rather than a pow() call: the double scales the value, the integer splits
  // the rounded result into its whole and fractional halves, and neither costs
  // a library call on the message path.
  const double kScaleFloat[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9};
  const U64 kScaleInt[] = {1ULL,      10ULL,      100ULL,      1000ULL,      10000ULL,
                           100000ULL, 1000000ULL, 10000000ULL, 100000000ULL, 1000000000ULL};

  /**
   *  Writes @p value into @p out the way C's ``%f`` would, with @p precision
   *  decimals, and returns how many characters that took. At most ``kRawMax``.
   *
   *  Hand-rolled for the same reason ``WriteInt`` and ``ExprFormatValue`` are:
   *  this runs on whichever thread sent the message, and ``snprintf`` reads
   *  locale state (so the decimal separator would depend on what another thread
   *  has done to it) and is permitted to allocate for a wide field. It also
   *  keeps the promise the class documentation makes — that no user-supplied
   *  text ever reaches a printf-family function.
   *
   *  A magnitude too large for fixed notation to spell in 64 bits falls back to
   *  ``ExprFormatValue``, which switches to an exponent form; a non-finite value
   *  prints as 0, the answer ``ExprProgram::Evaluate`` already gives.
   */
  std::size_t WriteFixed(float value, int precision, char* out) {
    if (precision < 0) precision = kDefaultPrecision;
    if (precision > gSprintf::PRECISION_MAX) precision = gSprintf::PRECISION_MAX;

    double magnitude = value;
    if (!std::isfinite(magnitude)) magnitude = 0.0;
    const bool negative = magnitude < 0.0;
    if (negative) magnitude = -magnitude;

    const double scaled = magnitude * kScaleFloat[precision];
    // Written as a negated comparison so a NaN that slipped through would take
    // the fallback rather than overflow the conversion below.
    if (!(scaled < 9.0e18)) {
      const int written = ExprFormatValue(ExprValue::Float(value), out, kExprValueTextMax);
      return written > 0 ? (std::size_t)written : 0;
    }

    // Round half away from zero, which is what std::llround is defined to do.
    // C's printf rounds a tie to even instead, so the two differ on an exact
    // half — an input a float that came from a patcher computation practically
    // never is. `scaled` is a magnitude and was just bounded below 9e18, so the
    // conversion cannot overflow the signed result. llround rather than
    // (U64)(scaled + 0.5), which double-rounds for values whose sum is not
    // exactly representable; it allocates nothing and reads no locale.
    const U64 rounded = (U64)std::llround(scaled);
    const U64 whole = rounded / kScaleInt[precision];
    const U64 fraction = rounded % kScaleInt[precision];

    char digits[20];
    int n = 0;
    U64 rest = whole;
    do {
      digits[n++] = (char)('0' + (rest % 10));
      rest /= 10;
    } while (rest != 0);

    std::size_t written = 0;
    if (negative) out[written++] = '-';
    while (n > 0)
      out[written++] = digits[--n];

    if (precision > 0) {
      out[written++] = '.';
      U64 divisor = kScaleInt[precision] / 10;
      while (divisor > 0) {
        out[written++] = (char)('0' + ((fraction / divisor) % 10));
        divisor /= 10;
      }
    }
    return written;
  }

  constexpr char kInletDocHot[] =
      "Hot. A bang, an int, a float or a list formats the message and sends it. When the format "
      "has placeholders this is also the first one's inlet: the value is stored first. A list "
      "fills this placeholder and the ones to its right, one token each.";

  constexpr char kInletDocCold[] =
      "Cold. Stores the value for this placeholder and sends nothing. A number sent to a %s is "
      "stored as its text; a word sent to a %d or %f is ignored and the previous value kept. A "
      "list fills this placeholder and the ones to its right, one token each.";

  constexpr char kOutletDoc[] =
      "The formatted message, as text. Sent once per message on inlet 0, and never while there "
      "is no format.";

} // namespace

CONSTRUCT() {
  // Every port is built by ShapePorts(), because how many inlets there are is a
  // property of the format. The clear callback is what makes SetParams("")
  // return the object to its no-argument shape rather than leaving the previous
  // format's inlets standing.
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(creationArgs);

  // The unconfigured object: one inlet, one outlet, no format — and so nothing
  // sent. Also the shape ClearParams() restores.
  ShapePorts();

  // gSprintf.h explains the design. The format is parsed once, on the control
  // thread, into literal runs and typed slots, and every value is rendered by
  // the patcher's own writers: no user-supplied text ever reaches a
  // printf-family function. Formatting is a bounded walk into a buffer
  // ShapePorts() reserved for the longest message the format can produce, so
  // no message path allocates, locks or blocks, and Calculate() does nothing.
  ADD_DESCRIPTION("Builds a message from a format with printf-style placeholders: '.sprintf "
                  "/voice/%d/freq' sends /voice/3/freq for a 3. Each placeholder has its own "
                  "inlet; inlet 0 formats and sends, the others only store.");
  ADD_CATEGORY(pCategory::STRING);

  PARAM_DOC_REST("format", "",
                 "The format: text with placeholders in it. Each placeholder gets one inlet, in "
                 "order. Supports %d, %f, %s, %c and %%, with the - and 0 flags, a width and a "
                 ".precision. Anything else after a % is logged and copied through as text.",
                 "printf-style format, at most 32 placeholders");
}

void gSprintf::ShapePorts() {
  // Rebuilt rather than patched: the inlet *count* comes from the format, so the
  // compiled pieces, the slots and the ports all have to agree. Safe because
  // every caller runs before the object is wired or published — the constructor,
  // and the two parameter callbacks, which
  // patcherImplementation::CreateObjectUnlocked runs before AssignGraphIds. A
  // *live* SetParams never reaches here on a published object: registering the
  // callbacks makes ParamsNeedRebuild() true, so #234 replaces the object.

  // Max: "If the first argument is the word symout ... the word symout itself is
  // not included in the output of sprintf." Consumed rather than obeyed — see
  // the class documentation on why there is nothing here for it to switch.
  symOut = false;
  std::size_t first = 0;
  if (!creationArgs.empty() && creationArgs[0] == "symout") {
    symOut = true;
    first = 1;
  }

  // Parameters::Set splits on every single space, so joining the tokens back
  // with one space each reproduces the argument string exactly, runs of spaces
  // included.
  format.clear();
  for (std::size_t i = first; i < creationArgs.size(); i++) {
    if (i > first) format.push_back(' ');
    format.append(creationArgs[i]);
  }

  pieces.clear();
  slots.clear();

  bool reportedOverflow = false;
  std::size_t runBegin = 0;
  std::size_t i = 0;
  const std::size_t length = format.size();

  while (i < length) {
    if (format[i] != '%') {
      i++;
      continue;
    }

    Slot slot;
    std::size_t next = i;
    const SpecResult result = ReadSpec(i, slot, next);

    if (result == SpecResult::ESCAPE) {
      // "%%" is one literal per cent sign: end the run *on* the first '%' and
      // resume after the second, so the output carries one of them.
      pieces.push_back({runBegin, (i + 1) - runBegin, -1});
      i += 2;
      runBegin = i;
      continue;
    }

    if (result == SpecResult::INVALID) {
      // The control thread, before the object is published, so this can be said
      // rather than merely made observable. Left as literal text on purpose: a
      // typo that silently ate an inlet would move every argument after it.
      INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                            " does not understand the format specifier in \"" +
                                            format.substr(i) + "\"; copied through as text");
      i++;
      continue;
    }

    if (slots.size() >= MAX_SLOTS) {
      if (!reportedOverflow) {
        INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                              " takes at most 32 changeable arguments; the rest "
                                              "are copied through as text");
        reportedOverflow = true;
      }
      i++;
      continue;
    }

    slots.push_back(std::move(slot));
    pieces.push_back({runBegin, i - runBegin, (int)slots.size() - 1});
    i = next;
    runBegin = next;
  }

  if (runBegin < length) {
    pieces.push_back({runBegin, length - runBegin, -1});
  }

  // Reserved after the vector has stopped growing, so no reallocation can move
  // these strings and lose it. This is the one allocation a %s store would
  // otherwise need.
  for (Slot& slot : slots)
    slot.text.reserve(TOKEN_CAPACITY);

  inputs.clear();
  outputs.clear();

  // One inlet per changeable argument, and always at least one: a format with no
  // changeable arguments in it is still a message a bang can send.
  const std::size_t inletCount = slots.empty() ? 1 : slots.size();
  for (std::size_t pin = 0; pin < inletCount; pin++) {
    if (pin == 0) {
      // Inlet 0 is the object's active one, as it is everywhere else in the
      // patcher, and the only one a bang means anything on.
      ADD_IN_0;
      REG_BANG_IN(SetBang);
    } else {
      inputs.emplace_back(this, false, (int)pin);
    }
    REG_INT_IN(SetInt);
    REG_FLOAT_IN(SetFloat);
    REG_LIST_IN(SetList);
    inputs.back().SetDoc(InletLabel((int)pin), pin == 0 ? kInletDocHot : kInletDocCold,
                         pin < slots.size() ? KindSpelling(slots[pin].kind) : "any");
  }

  // ANY rather than LIST: the object always sends text, but a reader should not
  // have to know that to wire to it.
  ADD_OUT_ANY;
  outputs.back().SetDoc("out", kOutletDoc, "any");

  // Every allocation the message path would otherwise need, taken here for the
  // longest message this format can produce.
  sender.Reserve(format.size() + (slots.size() * kSlotOutputMax) + 1);
}

const char* gSprintf::KindSpelling(Kind kind) {
  switch (kind) {
  case Kind::INT:
    return "%ld";
  case Kind::FLOAT:
    return "%f";
  case Kind::STRING:
    return "%s";
  case Kind::CHAR:
    return "%c";
  }
  return "any";
}

gSprintf::SpecResult gSprintf::ReadSpec(std::size_t pos, Slot& slot, std::size_t& next) const {
  const std::size_t length = format.size();
  std::size_t p = pos + 1;
  if (p >= length) return SpecResult::INVALID;
  if (format[p] == '%') return SpecResult::ESCAPE;

  // Flags. Only the two that mean something for a message: '-' left-aligns in
  // the field and '0' pads a number with zeros. C's '+', ' ' and '#' are about
  // C's own spelling of numbers rather than about the message.
  bool leftAlign = false;
  bool zeroPad = false;
  while (p < length && (format[p] == '-' || format[p] == '0')) {
    if (format[p] == '-') {
      leftAlign = true;
    } else {
      zeroPad = true;
    }
    p++;
  }

  int width = 0;
  int widthDigits = 0;
  while (p < length && format[p] >= '0' && format[p] <= '9') {
    if (widthDigits < 3) width = (width * 10) + (format[p] - '0');
    widthDigits++;
    p++;
  }
  // Refused rather than clamped: a width the object silently shrank would spell
  // the message differently from the way the patch asked for it, and the buffer
  // this bounds is reserved before the object is published.
  if (widthDigits > 3 || width > WIDTH_MAX) return SpecResult::INVALID;

  int precision = -1;
  if (p < length && format[p] == '.') {
    p++;
    precision = 0;
    int digits = 0;
    while (p < length && format[p] >= '0' && format[p] <= '9') {
      if (digits < 2) precision = (precision * 10) + (format[p] - '0');
      digits++;
      p++;
    }
    if (digits > 2 || precision > PRECISION_MAX) return SpecResult::INVALID;
  }

  // Length modifiers: read and thrown away. This patcher has one integer type
  // and one floating-point one, so %ld, %d and %lld all mean the same thing —
  // but Max's own documentation spells an int argument %ld, so refusing them
  // would refuse every format copied over from a Max patch.
  while (p < length && (format[p] == 'l' || format[p] == 'h'))
    p++;
  if (p >= length) return SpecResult::INVALID;

  Kind kind = Kind::INT;
  switch (format[p]) {
  case 'd':
  case 'i':
    kind = Kind::INT;
    break;
  case 'f':
  case 'F':
    kind = Kind::FLOAT;
    break;
  case 's':
    kind = Kind::STRING;
    break;
  case 'c':
    kind = Kind::CHAR;
    break;
  default:
    return SpecResult::INVALID;
  }

  slot.kind = kind;
  slot.leftAlign = leftAlign;
  slot.zeroPad = zeroPad;
  slot.width = width;
  slot.precision = precision;
  next = p + 1;
  return SpecResult::OK;
}

PARM_CLEAR() {
  // Runs on the control thread before the parameter string is re-read, and is
  // the whole of `SetParams("")`: Parameters::Set returns without calling the
  // parse callback for an empty argument, so this has to leave the no-argument
  // object behind rather than one still wearing the previous format's inlets.
  creationArgs.clear();
  ShapePorts();
}

PARM_PARSE() {
  ShapePorts();
}

void gSprintf::Store(std::size_t index, int value) {
  if (index >= slots.size()) return;
  Slot& slot = slots[index];

  switch (slot.kind) {
  case Kind::INT:
  case Kind::CHAR:
    // Max: "A %c argument will convert the int to its ASCII character
    // equivalent" — the same store, read differently when it is rendered.
    slot.intValue = value;
    break;
  case Kind::FLOAT:
    slot.floatValue = (float)value;
    break;
  case Kind::STRING: {
    // WriteInt rather than std::to_string: no allocation into a string the slot
    // already has room for, and no locale.
    char text[FORMAT_INT_WIDTH];
    const std::size_t written = WriteInt(value, text);
    slot.text.assign(text, written);
    break;
  }
  }
  slot.hasValue = true;
}

void gSprintf::Store(std::size_t index, float value) {
  if (index >= slots.size()) return;
  Slot& slot = slots[index];

  switch (slot.kind) {
  case Kind::INT:
  case Kind::CHAR:
    // Truncated through the range-checked conversion rather than cast: a cast of
    // a NaN or of something outside the int range is undefined.
    slot.intValue = ExprToInt(value);
    break;
  case Kind::FLOAT:
    slot.floatValue = value;
    break;
  case Kind::STRING: {
    char text[kExprValueTextMax];
    const int written = ExprFormatValue(ExprValue::Float(value), text, kExprValueTextMax);
    slot.text.assign(text, written > 0 ? (std::size_t)written : 0);
    break;
  }
  }
  slot.hasValue = true;
}

void gSprintf::Store(std::size_t index, std::string_view text) {
  slots[index].text.assign(text);
  slots[index].hasValue = true;
}

// The slots take more than one byte each, so their addresses do for a coldRow.

void gSprintf::Remember(std::size_t index, int value) const {
  if (index >= slots.size()) return;
  if (slots[index].kind == Kind::FLOAT)
    coldRow::Set(slots.data(), index, (float)value);
  else
    coldRow::Set(slots.data(), index, value);
}

void gSprintf::Remember(std::size_t index, float value) const {
  if (index >= slots.size()) return;
  if (slots[index].kind == Kind::INT || slots[index].kind == Kind::CHAR)
    coldRow::Set(slots.data(), index, ExprToInt(value));
  else
    coldRow::Set(slots.data(), index, value);
}

void gSprintf::Remember(std::size_t index, std::string_view text) const {
  coldTexts::Set(slots.data(), index, text);
}

template <typename Take>
void gSprintf::ReadToken(std::size_t index, std::string_view text, const Take& take) const {
  if (slots[index].kind == Kind::STRING) {
    // Refused rather than truncated, and silently, since this may be the audio
    // thread. Half a symbol is a different symbol.
    if (text.size() <= TOKEN_CAPACITY) take(index, text);
    return;
  }

  float number = 0.f;
  // Strict on purpose, as the rest of the family is: ExprParseFloatList would
  // read `5abc` as 5 and fold `1e999` to 0, and neither answers "is this token a
  // number at all".
  if (ReadNumericToken(text.data(), text.size(), number)) {
    take(index, number);
  } else if (slots[index].kind == Kind::CHAR) {
    // A number is Max's own reading — the int as its character code. A symbol
    // has no code to convert, so its first character is the obvious one.
    take(index, (int)(unsigned char)text[0]);
  }
  // Otherwise refused rather than zeroed: a symbol arriving at a number's inlet
  // is a patching mistake, and leaving the previous value standing keeps the rest
  // of the message readable while it is found.
}

template <typename Take>
void gSprintf::Distribute(std::string_view text, std::size_t first, const Take& take) const {
  // Max: "Each item in the list is treated as if it had been received in a
  // separate inlet, up to the number of inlets." Tokens past the last slot have
  // nowhere to go and are dropped. Walked in place, so without an allocation on
  // whichever thread the message arrived on.
  const std::size_t size = text.size();
  std::size_t i = 0;
  std::size_t index = first;

  while (i < size && index < slots.size()) {
    while (i < size && IsSeparator(text[i]))
      i++;
    if (i >= size) break;

    const std::size_t begin = i;
    while (i < size && !IsSeparator(text[i]))
      i++;

    ReadToken(index, text.substr(begin, i - begin), take);
    index++;
  }
}

void gSprintf::RenderSlot(std::string& outText, std::size_t index, coldTexts& stored) const {
  const Slot& slot = slots[index];
  // What this event stored goes before what another thread did in between.
  const coldRow::value* const own = stored.Find(index);
  const bool hasValue = own != nullptr || slot.hasValue;
  const int whole = own != nullptr ? own->number : slot.intValue;
  const float real = own != nullptr ? own->Real() : slot.floatValue;
  char raw[kRawMax];
  const char* body = raw;
  std::size_t length = 0;
  bool numeric = false;

  switch (slot.kind) {
  case Kind::INT:
    // Max: "If no value has been received for a changeable number argument (%ld
    // or %f), 0 will be substituted for that argument."
    length = WriteInt(hasValue ? whole : 0, raw);
    numeric = true;
    break;
  case Kind::FLOAT:
    length = WriteFixed(hasValue ? real : 0.f, slot.precision, raw);
    numeric = true;
    break;
  case Kind::CHAR:
    // Max: "If no value has been received for a %s or %c argument, that argument
    // will be left blank." A code outside the single-byte range has no character
    // to render, and 0 would end the text for anything reading it as C string.
    if (hasValue && whole > 0 && whole < 256) {
      raw[0] = (char)whole;
      length = 1;
    }
    break;
  case Kind::STRING:
    if (hasValue) {
      const std::string_view word = stored.Get(index, slot.text);
      body = word.data();
      length = word.size();
      // C's reading of a precision on %s: at most that many characters.
      if (slot.precision >= 0 && length > (std::size_t)slot.precision) {
        length = (std::size_t)slot.precision;
      }
    }
    break;
  }

  const std::size_t width = slot.width > 0 ? (std::size_t)slot.width : 0;
  if (length >= width) {
    outText.append(body, length);
    return;
  }

  const std::size_t pad = width - length;
  if (slot.leftAlign) {
    outText.append(body, length);
    outText.append(pad, ' ');
    return;
  }
  if (slot.zeroPad && numeric) {
    // The sign stays in front of the zeros — "-005", not "00-5" — which is C's
    // rule and the only spelling that reads back as the number it is.
    std::size_t at = 0;
    if (length > 0 && (body[0] == '-' || body[0] == '+')) {
      outText.push_back(body[0]);
      at = 1;
    }
    outText.append(pad, '0');
    outText.append(body + at, length - at);
    return;
  }
  outText.append(pad, ' ');
  outText.append(body, length);
}

void gSprintf::Emit(YSE::THREAD thread) {
  // A .sprintf nobody has configured is inert rather than a source of empty
  // messages — the .prepend rule that makes it safe to drop an unconfigured
  // object into a working patch.
  if (format.empty()) return;

  // The send path is synchronous, so a patch looping the outlet back into an
  // inlet re-enters this function inside the SendList below. It gets another text
  // then. Appends only, into capacity reserved by ShapePorts().
  const textSender::text sends(sender);
  std::string* const outText = sends.Get();
  if (outText == nullptr) return;

  coldTexts stored(slots.data(), slots.size());
  for (const Piece& piece : pieces) {
    if (piece.length > 0) outText->append(format.c_str() + piece.begin, piece.length);
    if (piece.slot >= 0) RenderSlot(*outText, (std::size_t)piece.slot, stored);
  }

  outputs[0].SendList(*outText, thread);
}

void gSprintf::Carry(const textMessage& message, YSE::THREAD thread) {
  const auto index = (std::size_t)message.inlet;
  switch (message.what) {
  case textSender::INT:
    Store(index, message.number);
    break;
  case textSender::FLOAT:
    Store(index, message.real);
    break;
  case textSender::LIST:
    Distribute({message.text, message.length}, index,
               [this](std::size_t slot, auto value) { Store(slot, value); });
    break;
  default:
    // Max: "In left inlet: Formats the message using the values currently
    // stored." Registered on inlet 0 alone.
    break;
  }
  // Max: "Any of the above messages in the left inlet will format the message
  // and send it out." Every other inlet is cold. The store settles before the
  // send, so a patch that loops the outlet back into an inlet finds the message
  // it is being handed.
  if (message.inlet == 0) Emit(thread);
}

BANG_IN(SetBang) {
  sender.Bang(*this, inlet, thread);
}

// What comes in is kept for its event before it can have to wait, so that it is
// with the thread that sends the rest.

INT_IN(SetInt) {
  Remember((std::size_t)inlet, value);
  sender.Int(*this, value, inlet, thread);
}

FLOAT_IN(SetFloat) {
  Remember((std::size_t)inlet, value);
  sender.Float(*this, value, inlet, thread);
}

LIST_IN(SetList) {
  Distribute(value, (std::size_t)inlet,
             [this](std::size_t slot, auto item) { Remember(slot, item); });
  sender.List(*this, value, inlet, thread);
}

#undef className
