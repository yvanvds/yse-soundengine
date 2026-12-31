#include "gRouter.h"
#include "../../implementations/logImplementation.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>

using namespace YSE::PATCHER;

#define className gRouter

namespace {

  // An int as text, through the patcher's one int formatter rather than
  // std::to_string. Control-thread only (the construction-time clamp logs).
  std::string IntText(int value) {
    char digits[YSE::PATCHER::FORMAT_INT_WIDTH];
    const std::size_t written = YSE::PATCHER::WriteInt(value, digits);
    return std::string(digits, written);
  }

  // One whitespace-delimited token at `cursor` read as an int, with `cursor`
  // left past it. An int token reads as itself; a float token is accepted only
  // when it is whole (`1.`, `1.0`, `1e0`), and reads as that int (#1231).
  //
  // The float half is what lets `.matrixctrl` drive this object directly: it
  // spells every cell value as a float, so a cell switched on arrives as
  // `0 1 1.`. A fractional token (`0.5`) is still refused rather than
  // truncated — it names no port and no on/off state, so the strictness that
  // keeps `connect 0 1 please` from looking like a working connection keeps it
  // out too. Out-of-range values saturate at the `int` limits, as
  // `ReadIntArgAt` does. No allocation and no exception; the float path costs
  // `ReadNumericToken`'s one bounded stack copy.
  bool ReadIndexToken(const std::string& text, std::size_t& cursor, int& out) {
    std::size_t start = cursor;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t'))
      start++;
    std::size_t end = start;
    while (end < text.size() && text[end] != ' ' && text[end] != '\t')
      end++;
    if (end == start) return false;

    if (!YSE::PATCHER::TokenLooksLikeFloat(text.c_str() + start, end - start)) {
      std::size_t intCursor = start;
      if (!YSE::PATCHER::ReadIntArgAt(text, intCursor, out) || intCursor != end) return false;
      cursor = end;
      return true;
    }

    float number = 0.f;
    if (!YSE::PATCHER::ReadNumericToken(text.c_str() + start, end - start, number)) return false;
    if (std::floor(number) != number) return false;
    if (number >= 2147483647.f)
      out = 2147483647;
    else if (number <= -2147483648.f)
      out = -2147483647 - 1;
    else
      out = static_cast<int>(number);
    cursor = end;
    return true;
  }

  // Exactly `count` integers starting at `at`, with nothing but whitespace
  // after them. Returns false and writes nothing useful otherwise.
  //
  // Strict on both ends on purpose. A short list is not the message Max
  // documents — `connect 0` names no outlet — and a long one is not either:
  // without the trailing check `connect 0 1 please` would quietly become
  // `connect 0 1` and a patch's typo would look like a working connection.
  // Same real-time properties as `ReadIndexToken`, which reads each number.
  bool ReadExactInts(const std::string& text, std::size_t at, int* out, int count) {
    std::size_t cursor = at;
    for (int i = 0; i < count; i++) {
      if (!ReadIndexToken(text, cursor, out[i])) return false;
    }
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t'))
      cursor++;
    return cursor == text.size();
  }

  // True when `text` is the bare message word `word`, or that word followed by
  // arguments. Max types `clear`, `dump` and `print` as taking an `arguments
  // [list]`, so trailing text is tolerated where those three are concerned;
  // `MatchWord` alone would reject the bare word, which is the form a patch
  // actually sends.
  bool IsWordMessage(const std::string& text, const char* word, std::size_t wordLength) {
    if (text.size() < wordLength) return false;
    if (text.compare(0, wordLength, word) != 0) return false;
    if (text.size() == wordLength) return true;
    const char separator = text[wordLength];
    return separator == ' ' || separator == '\t';
  }

  constexpr char kControlDoc[] =
      "Sets the connections: '<inlet> <outlet> <0/1>', 'connect <inlet> <outlet>', 'disconnect "
      "<inlet> <outlet>', 'patch <inlet> <outlet>', 'clear' and 'dump'. Inlets and outlets count "
      "from 0, starting at the first data inlet.";

  constexpr char kDataInletDoc[] =
      "A message here goes out, unchanged, every outlet this inlet is connected to, right to "
      "left.";

  constexpr char kDataOutletDoc[] =
      "Messages from every inlet connected to this outlet, unchanged.";

  constexpr char kDumpOutletDoc[] =
      "The answer to 'dump': one '<inlet> <outlet> <state>' list for every inlet and outlet "
      "pair.";

} // namespace

CONSTRUCT() {
  // Every port is built by ShapePorts(), so a saved `.router 4 8` comes back
  // with four routable inlets and eight routable outlets. The clear callback is
  // what makes `SetParams("")` return the object to Max's no-argument shape
  // rather than leaving the previous counts in place.
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(creationArgs);

  // Both counts default to DEFAULT_PORTS. Also the shape ClearParams()
  // restores.
  ShapePorts();

  ADD_DESCRIPTION(
      "Routes messages from its data inlets to its outlets, unchanged, as set by connection "
      "messages. Any inlet can reach any number of outlets, and the routing can change while the "
      "patch runs.");
  ADD_CATEGORY(pCategory::ROUTING);
  PARAM_DOC_REST("inlets", "2",
                 "How many data inlets, then how many data outlets (2 each by default).",
                 "1-256, optional outlets 1-256");
}

void gRouter::ShapePorts() {
  // Rebuilt rather than resized: both port *counts* come from the arguments, so
  // the two sides and the matrix have to agree. Safe because every caller runs
  // before the object is wired or published — the constructor, and the two
  // parameter callbacks, which patcherImplementation::CreateObjectUnlocked runs
  // before AssignGraphIds. A *live* SetParams never reaches here on a published
  // object: registering the callbacks makes ParamsNeedRebuild() true, so #234
  // replaces the object instead.
  int counts[2] = {DEFAULT_PORTS, DEFAULT_PORTS};
  int requested[2] = {DEFAULT_PORTS, DEFAULT_PORTS};
  bool clamped[2] = {false, false};
  int read = 0;

  for (const std::string& token : creationArgs) {
    if (read >= 2) break;

    // Parameters::Set splits on single spaces, so a run of them yields empty
    // tokens; an empty argument is not a number.
    if (token.empty()) continue;

    float number = 0.f;
    // Strict on purpose, as the rest of the family is: ExprParseFloatList would
    // read `5abc` as 5 and fold `1e999` to 0, and neither answers "is this
    // creation argument a number at all".
    if (!ReadNumericToken(token, number)) continue;

    requested[read] = ExprToInt(number);
    counts[read] = requested[read];
    if (counts[read] > MAX_PORTS) counts[read] = MAX_PORTS;
    if (counts[read] < MIN_PORTS) counts[read] = MIN_PORTS;
    clamped[read] = (requested[read] != counts[read]);
    read++;
  }

  // The control thread, before the object is wired or published, so this is the
  // one place a clamp can be *said* rather than merely made observable through
  // InletCount() and OutletCount().
  static const char* const kSides[2] = {"inlet", "outlet"};
  for (int side = 0; side < 2; side++) {
    if (!clamped[side]) continue;
    INTERNAL::LogImpl().emit(E_WARNING, std::string("patcher: .router ") + kSides[side] +
                                            " count " + IntText(requested[side]) + " is outside " +
                                            IntText(MIN_PORTS) + "-" + IntText(MAX_PORTS) +
                                            "; clamped to " + IntText(counts[side]));
  }

  inletCount = counts[0];
  outletCount = counts[1];

  inputs.clear();
  outputs.clear();

  // Inlet 0 is the object's active one, as it is everywhere else in the
  // patcher. Here that coincides with Max's leftmost inlet being the one that
  // routes nothing: it takes the connection messages, and a list is the only
  // thing it accepts, since bang, int and float have no meaning on it and a
  // handler that swallowed them could not say so.
  ADD_IN_0;
  REG_LIST_IN(SetList);
  inputs.back().SetDoc("connections", kControlDoc, "list");

  for (int i = 0; i < inletCount; i++) {
    // Labelled by the number the connection messages use, which counts these
    // inlets from 0 and not the physical inlet they sit at.
    inputs.emplace_back(this, false, i + 1);
    REG_BANG_IN(SetBang);
    REG_INT_IN(SetInt);
    REG_FLOAT_IN(SetFloat);
    REG_LIST_IN(SetList);
    inputs.back().SetDoc(InletLabel(i), kDataInletDoc, "any");
  }

  for (int i = 0; i < outletCount; i++) {
    // ANY, because the object forwards whichever of bang, int, float and list
    // arrived rather than producing a kind of its own.
    ADD_OUT_ANY;
    outputs.back().SetDoc(OutletLabel(i), kDataOutletDoc, "any");
  }

  // Max's right outlet, and it always carries a list — "a series of single line
  // lists in the form inlet-number outlet-number state" — so it is typed as one.
  ADD_OUT_LIST;
  outputs.back().SetDoc("dump", kDumpOutletDoc, "list");

  // Rebuilt with the ports so the two can never disagree on how many there are;
  // a re-parse deliberately forgets the routing, since the ports it described
  // no longer exist.
  matrix.clear();
  matrix.resize((std::size_t)inletCount * (std::size_t)outletCount, 0);
}

PARM_CLEAR() {
  // Runs on the control thread before the parameter string is re-read, and is
  // the whole of `SetParams("")`: Parameters::Set returns without calling the
  // parse callback for an empty argument, so this has to leave Max's
  // no-argument object behind rather than one still holding the previous
  // counts.
  creationArgs.clear();
  ShapePorts();
}

PARM_PARSE() {
  ShapePorts();
}

bool gRouter::Connected(int inlet, int outlet) const {
  if (inlet < 0 || inlet >= inletCount) return false;
  if (outlet < 0 || outlet >= outletCount) return false;
  return matrix[((std::size_t)inlet * (std::size_t)outletCount) + (std::size_t)outlet] != 0;
}

int gRouter::ConnectionCount() const {
  int count = 0;
  for (unsigned char cell : matrix) {
    if (cell != 0) count++;
  }
  return count;
}

int gRouter::SnapshotRow(int inlet, unsigned char* row) const {
  if (inlet < 0 || inlet >= inletCount) return 0;

  // ShapePorts() clamps outletCount to MAX_PORTS, which is what makes `row` big
  // enough. Said again here so the bound on the write is a local fact: the
  // caller reads back exactly as many entries as this returns, and neither the
  // compiler nor the analyzer should have to carry an invariant across two
  // functions to see that every one of them was written.
  const int count = (outletCount > MAX_PORTS) ? MAX_PORTS : outletCount;

  const std::size_t base = (std::size_t)inlet * (std::size_t)outletCount;
  for (int i = 0; i < count; i++)
    row[i] = matrix[base + (std::size_t)i];
  return count;
}

void gRouter::SetConnection(int inlet, int outlet, bool on) {
  // A cell the object does not have is not an error to report, it is a message
  // with nothing to address — .gate's, .spray's and .decode's reading of an
  // index out of range.
  if (inlet < 0 || inlet >= inletCount) return;
  if (outlet < 0 || outlet >= outletCount) return;
  matrix[((std::size_t)inlet * (std::size_t)outletCount) + (std::size_t)outlet] = on ? 1 : 0;
}

void gRouter::Patch(int inlet, int outlet) {
  if (inlet < 0 || inlet >= inletCount) return;
  if (outlet < 0 || outlet >= outletCount) return;

  // A whole column in one pass: "connects an inlet to an outlet and disconnects
  // all other inlets that are currently connected to that outlet". Done here
  // rather than as a clear followed by a connect so the outlet is never
  // momentarily sourceless — the sends that happen in between would otherwise
  // fall through a hole the patch never asked for.
  for (int i = 0; i < inletCount; i++)
    matrix[((std::size_t)i * (std::size_t)outletCount) + (std::size_t)outlet] =
        (i == inlet) ? 1 : 0;
}

void gRouter::Clear() {
  for (unsigned char& cell : matrix)
    cell = 0;
}

void gRouter::AppendInt(std::string& line, int value) {
  char digits[FORMAT_INT_WIDTH];
  const std::size_t written = WriteInt(value, digits);
  line.append(digits, written);
}

void gRouter::Dump(YSE::THREAD thread) {
  // The dump outlet is an ordinary outlet, so a patch can wire it back to the
  // control inlet in one cord. Without this a dump line arriving there would
  // start a second full dump inside the first, and each of *its* lines a third:
  // the send-depth guard bounds the depth of that, but the breadth is
  // inletCount * outletCount per level and multiplies.
  if (dumping) return;
  const turnText line(turns);
  if (line.Get() == nullptr) return;
  std::string& text = *line.Get();
  dumping = true;

  const std::size_t dumpOutlet = (std::size_t)outletCount;

  for (int in = 0; in < inletCount; in++) {
    for (int out = 0; out < outletCount; out++) {
      // Refilled per line into memory reserved beforehand, so a dump of
      // any size touches no allocator. Read live rather than from a snapshot:
      // the whole matrix can be 65536 cells, which is not a thing to copy on a
      // message path, and a re-entrant connection change during a dump is a
      // patch describing a matrix it is simultaneously editing.
      text.clear();
      AppendInt(text, in);
      text.push_back(' ');
      AppendInt(text, out);
      text.push_back(' ');
      AppendInt(text, Connected(in, out) ? 1 : 0);
      outputs[dumpOutlet].SendList(text, thread);
    }
  }

  dumping = false;
}

BANG_IN(SetBang) {
  // Max: "bang received in any but the leftmost inlet will be sent to all
  // outlets that are connected to that inlet." The control inlet does not
  // register this handler at all, so `inlet` is always a routable one here.
  unsigned char row[MAX_PORTS] = {};
  // SnapshotRow returns 0..MAX_PORTS, but a return bound is not something the
  // analyzer carries back across the call (#1312): it takes any int, and
  // `count - 1` from INT_MIN wraps to an index past the end. Clamped at both
  // ends here and at each fan-out below, so the read of `row` is bounded where
  // it happens.
  const int count = std::clamp(SnapshotRow(inlet - 1, row), 0, MAX_PORTS);
  for (int i = count - 1; i >= 0; i--) {
    if (row[i]) outputs[(std::size_t)i].SendBang(thread);
  }
}

INT_IN(SetInt) {
  unsigned char row[MAX_PORTS] = {};
  const int count = std::clamp(SnapshotRow(inlet - 1, row), 0, MAX_PORTS);
  // Max's universal right-to-left order, so a downstream collector sees the
  // last outlet before outlet 0.
  for (int i = count - 1; i >= 0; i--) {
    if (row[i]) outputs[(std::size_t)i].SendInt(value, thread);
  }
}

FLOAT_IN(SetFloat) {
  unsigned char row[MAX_PORTS] = {};
  const int count = std::clamp(SnapshotRow(inlet - 1, row), 0, MAX_PORTS);
  for (int i = count - 1; i >= 0; i--) {
    if (row[i]) outputs[(std::size_t)i].SendFloat(value, thread);
  }
}

LIST_IN(SetList) {
  if (inlet != 0) {
    // Max: "Any Max message received in any but the leftmost inlet will be sent
    // to all outlets that are connected to that inlet." Forwarded by text and
    // untouched — the message words below are methods of the *control* inlet
    // only, so `connect 0 1` arriving here is data and not a method call, which
    // is what makes the crossbar transparent to whatever passes through it.
    unsigned char row[MAX_PORTS] = {};
    const int count = std::clamp(SnapshotRow(inlet - 1, row), 0, MAX_PORTS);
    for (int i = count - 1; i >= 0; i--) {
      if (row[i]) outputs[(std::size_t)i].SendList(value, thread);
    }
    return;
  }

  std::size_t at = 0;
  int args[3] = {0, 0, 0};

  // Checked before `connect`, since "disconnect" does not begin with "connect"
  // but the pair is easy to get the wrong way round with a prefix test.
  if (MatchWord(value, "disconnect", 10, at)) {
    // Max: "The word disconnect, followed by two numbers that specify inlet and
    // outlet numbers, disconnects an inlet from an outlet."
    if (ReadExactInts(value, at, args, 2)) SetConnection(args[0], args[1], false);
    return;
  }

  if (MatchWord(value, "connect", 7, at)) {
    // Max: "connects an inlet to an outlet. Multiple inlets can be connected to
    // multiple outlets, and vice versa."
    if (ReadExactInts(value, at, args, 2)) SetConnection(args[0], args[1], true);
    return;
  }

  if (MatchWord(value, "patch", 5, at)) {
    // Max: "connects an inlet to an outlet and disconnects all other inlets
    // that are currently connected to that outlet."
    if (ReadExactInts(value, at, args, 2)) Patch(args[0], args[1]);
    return;
  }

  if (IsWordMessage(value, "clear", 5)) {
    // Max: "Clears the state of the switching matrix, All inlets are
    // disconnected from all outlets."
    Clear();
    return;
  }

  if (IsWordMessage(value, "dump", 4)) {
    Dump(thread);
    return;
  }

  if (IsWordMessage(value, "print", 5)) {
    // Max prints to the Max Console. This patcher is headless and has none, and
    // the engine's log is not a substitute: no patcher object logs from a
    // message handler, because a handler runs on whichever thread sent the
    // message. Accepted and silent rather than treated as data — a patch that
    // sends it means a method call, and `dump` is the form it can read.
    return;
  }

  // Max: "A list of three numbers received in the left inlet is interpreted as
  // specifying an inlet number, an outlet number, and a 0 or 1 specifying the
  // state of a connection." Exactly three — a shorter list names no cell, and a
  // longer one is not the message either. Any non-zero state connects, the
  // reading .decode takes of its own on/off inlets, since a state of 2 meaning
  // "leave it alone" would surprise every patch that computed it.
  if (ReadExactInts(value, 0, args, 3)) SetConnection(args[0], args[1], args[2] != 0);
}
