#include "gSubstitute.h"
#include "../../implementations/logImplementation.h"
#include "../coldText.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className gSubstitute

namespace {

  // The separators Parameters::Set and the list outlets use. Hand-rolled rather
  // than std::isspace, which reads locale state another thread may be mutating
  // and is undefined for a negative char.
  inline bool IsSeparator(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
  }

  // The longest list the patcher's own queues carry
  // (patcherImplementation::kValueListCap), so anything that can reach this
  // object through the patcher can also be rewritten by it without the output
  // buffer growing.
  constexpr std::size_t kValueListCap = 256;

  // Worst case: alternating "x " makes a 256-character list out of 128
  // single-character elements, and every one of them may become a
  // TOKEN_CAPACITY-character replacement plus its separator.
  constexpr std::size_t kOutTextCapacity =
      (((kValueListCap + 1) / 2) * (gSubstitute::TOKEN_CAPACITY + 1)) + 1;

  // Max's default replacement — "the second number or symbol specifies the
  // replacement for the match", default 0. Used when a match is given without
  // one, because an empty replacement would leave an empty token in the message.
  constexpr const char* kDefaultReplacement = "0";

  // First whitespace-delimited word of `text`. Empty when there is none, which is
  // what an empty or all-whitespace message is.
  std::string_view FirstToken(std::string_view text) {
    std::size_t start = 0;
    while (start < text.size() && IsSeparator(text[start]))
      start++;
    std::size_t end = start;
    while (end < text.size() && !IsSeparator(text[end]))
      end++;
    return text.substr(start, end - start);
  }

} // namespace

CONSTRUCT() {
  // The message to rewrite. Every kind, since Max routes them all through
  // `anything` and each has elements to match on — a bang's being the symbol
  // `bang`.
  ADD_IN_0;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // The match and the replacement, an inlet each: both are single tokens, so an
  // int and a float mean something on either, and a patch can re-aim one
  // without restating the other. Bang is declined rather than swallowed — see
  // the class documentation.
  ADD_IN_1;
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  ADD_IN_2;
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // Both ANY: a rewritten scalar leaves as the type its replacement reads as,
  // and an unmatched message leaves as the type it arrived as.
  ADD_OUT_ANY;
  ADD_OUT_ANY;

  ADD_PARAM(matchArg);
  ADD_PARAM(replacementArg);
  ADD_PARAM(modeArg);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // Every allocation the message path would otherwise need, taken here on the
  // control thread for the largest message the object will accept.
  match.text.reserve(TOKEN_CAPACITY);
  replacement.text.reserve(TOKEN_CAPACITY);
  sender.Reserve(kOutTextCapacity);

  // A bare .substitute is a wire; ClearParams() is what a re-parse restores it
  // to, so run it here rather than repeating the defaults.
  ClearParams();

  ADD_DESCRIPTION(
      "Replaces every item of a message that equals the match with the replacement, anywhere in "
      "the message. A message with a replacement leaves the left outlet; one with no match leaves "
      "the right outlet unchanged.");
  ADD_CATEGORY(pCategory::LIST);

  INLET_DOC(0, "in",
            "The message to edit: bang, int, float or list. A bang matches the word 'bang'.",
            "any");
  INLET_DOC(1, "match",
            "Sets the item to look for, without sending anything. An empty message clears it, so "
            "everything passes out the right outlet.",
            "any single number or symbol, at most 64 characters");
  INLET_DOC(2, "replacement",
            "Sets what a matched item becomes, without sending anything. An empty message is "
            "ignored.",
            "any single number or symbol, at most 64 characters");

  OUTLET_DOC(0, "out",
             "The message with its matches replaced. A matched int, float or bang sends the "
             "replacement alone, as the int, float or symbol it spells.",
             "any");
  OUTLET_DOC(1, "rest", "The message, unchanged, when nothing in it matched.", "any");

  PARAM_DOC("match", "",
            "The item to look for. Without it nothing matches and every message passes out the "
            "right outlet.",
            "any single number or symbol");
  PARAM_DOC("replacement", "0", "What a matched item is replaced by.",
            "any single number or symbol");
  PARAM_DOC("mode", "",
            "Any third argument replaces only the first match in a message instead of every one.",
            "any single number or symbol");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is the only thing that makes `SetParams("")` a real
// reset — back to the wire — rather than a no-op that leaves the object
// rewriting on its old pair.
PARM_CLEAR() {
  matchArg.clear();
  replacementArg.clear();
  modeArg.clear();

  match.Set(Classify({}));
  replacement.Set(Classify(kDefaultReplacement));
  firstOnly = false;
}

PARM_PARSE() {
  // Control thread only (Parameters::Set), so unlike the inlet path this can
  // afford a reason. Refused rather than truncated, and the object left
  // matching nothing rather than matching half a symbol.
  if (matchArg.size() > TOKEN_CAPACITY) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                          " match is longer than 64 characters; ignored");
    matchArg.clear();
  }
  if (replacementArg.size() > TOKEN_CAPACITY) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                          " replacement is longer than 64 characters; ignored");
    replacementArg.clear();
  }

  match.Set(Classify(matchArg));
  replacement.Set(
      Classify(replacementArg.empty() ? std::string_view(kDefaultReplacement) : replacementArg));

  // Max: "Any third number or symbol sets the 'replace first message only'
  // mode." What it says, rather than what it spells — the token's value is
  // never read.
  firstOnly = !modeArg.empty();
}

gSubstitute::Word gSubstitute::Classify(std::string_view text) {
  Word word;
  word.text = text;
  // Strict on purpose, as the rest of the family is: ExprParseFloatList would
  // read `5abc` as 5 and fold `1e999` to 0, and neither answers "is this token a
  // number at all".
  word.numeric = ReadNumericToken(text.data(), text.size(), word.value);
  // Which of SendInt / SendFloat a scalar substitution uses, so a replacement
  // typed as `7` does not come back as `7.`.
  word.isFloat = word.numeric && TokenLooksLikeFloat(text.data(), text.size());
  return word;
}

template <typename Take>
void gSubstitute::ReadToken(int inlet, std::string_view text, const Take& take) {
  const std::string_view word = FirstToken(text);
  // Nothing but whitespace. For the match that is a real request — it returns
  // the object to being a wire; for the replacement there is nothing to ask
  // for, since an empty replacement would leave an empty token behind.
  if (word.empty() && inlet != 1) return;

  // Refused rather than truncated, and silently, since this may be the audio
  // thread.
  if (word.size() > TOKEN_CAPACITY) return;

  take(word);
}

gSubstitute::Word gSubstitute::Own(const Token& token, coldTexts& stored) {
  const std::string_view text = stored.Get(0, token.text);
  return text.data() == token.text.data() ? token.Get() : Classify(text);
}

bool gSubstitute::TokenMatches(const Word& match, std::string_view text) {
  if (match.text.empty()) return false;

  if (match.numeric) {
    float number = 0.f;
    if (!ReadNumericToken(text.data(), text.size(), number)) return false;
    // Exact, the matcher `.sel` and `.routepass` already apply. A NaN on either
    // side compares unequal, which is what leaves it unmatched.
    return number == match.value;
  }

  return match.text == text;
}

bool gSubstitute::NumberMatches(const Word& match, float value) {
  if (match.text.empty() || !match.numeric) return false;
  // Exact, and compared as a number rather than as the text that spells it: an
  // int and a float that are equal must match the same match, and routing the
  // scalar path through ExprFormatValue first would make that depend on how the
  // formatter happens to spell a denormal.
  return match.value == value;
}

void gSubstitute::SendReplacement(const Word& replacement, YSE::THREAD thread) {
  // The scalar case: the whole message was the matched element, so what leaves
  // is the replacement in the type it reads as — an int stays an int rather
  // than becoming the one-token list that spells it.
  if (replacement.numeric) {
    if (replacement.isFloat) {
      outputs[0].SendFloat(replacement.value, thread);
    } else {
      outputs[0].SendInt((int)replacement.value, thread);
    }
    return;
  }
  // A copy: what comes back from the outlet can change the replacement while it
  // is being handed out.
  const textSender::text sends(sender);
  if (sends.Get() == nullptr) return;
  sends.Get()->assign(replacement.text);
  outputs[0].SendList(*sends.Get(), thread);
}

void gSubstitute::Carry(const textMessage& message, YSE::THREAD thread) {
  if (message.inlet != 0) {
    char digits[kExprValueTextMax];
    Token& token = message.inlet == 1 ? match : replacement;
    ReadToken(message.inlet, textSender::Spell(message, digits),
              [&token](std::string_view word) { token.Set(Classify(word)); });
    return;
  }

  // The numbers of this event go before what another thread stored in between.
  coldTexts storedMatch(&match, 1);
  coldTexts storedReplacement(&replacement, 1);
  const Word from = Own(match, storedMatch);
  const Word to = Own(replacement, storedReplacement);

  // With nothing to match there is nothing to walk, and a list is handed on by
  // reference rather than copied through the rewrite buffer. The same for one in
  // which nothing matched, no elements at all included: it leaves the rightmost
  // outlet exactly as it arrived, spelling included.
  if (message.what == textSender::LIST) {
    if (from.text.empty() || !SendRewritten(message, from, to, thread)) {
      sender.PassOn(outputs[1], message, thread);
    }
    return;
  }

  bool matches = false;
  switch (message.what) {
  case textSender::INT:
    // Widened and compared as a float: this patcher has one numeric type, so
    // `.substitute 5 x` has to answer the int 5 and the float 5.0 alike.
    matches = NumberMatches(from, (float)message.number);
    break;
  case textSender::FLOAT:
    matches = NumberMatches(from, message.real);
    break;
  default:
    // Max: "The bang message matches a 'bang' symbol in the arguments" — .sel's
    // and .routepass's rule, so all three agree on what a bang equals.
    matches = TokenMatches(from, "bang");
    break;
  }
  if (matches) {
    SendReplacement(to, thread);
  } else {
    sender.PassOn(outputs[1], message, thread);
  }
}

bool gSubstitute::SendRewritten(const textMessage& message, const Word& from, const Word& to,
                                YSE::THREAD thread) {
  // Rebuilt in a buffer reserved at construction. The send path is synchronous,
  // so a patch looping the outlet back into an inlet re-enters this function
  // inside the SendList below. It gets another text then.
  const textSender::text sends(sender);
  std::string* const outText = sends.Get();
  if (outText == nullptr) return true; // refused, and counted

  const char* const value = message.text;
  bool replaced = false;
  bool wroteToken = false;

  std::size_t i = 0;
  const std::size_t size = message.length;
  while (i < size) {
    while (i < size && IsSeparator(value[i]))
      i++;
    if (i >= size) break;
    const std::size_t begin = i;
    while (i < size && !IsSeparator(value[i]))
      i++;
    const std::size_t length = i - begin;

    // Single spaces between elements, which is how the patcher spells a list
    // everywhere else; a run of separators in the input therefore collapses.
    if (wroteToken) outText->push_back(' ');
    wroteToken = true;

    // Max's third argument stops after the first match — everything past it is
    // copied through untouched.
    const bool allowed = !firstOnly || !replaced;
    if (allowed && TokenMatches(from, {value + begin, length})) {
      outText->append(to.text);
      replaced = true;
    } else {
      outText->append(value + begin, length);
    }
  }

  if (replaced) outputs[0].SendList(*outText, thread);
  return replaced;
}

BANG_IN(SetBang) {
  sender.Bang(*this, inlet, thread);
}

// A match or a replacement that is a number is kept for its event before it can
// have to wait, so that it is with the thread that sends the rest.

INT_IN(SetInt) {
  if (inlet != 0) coldRow::Set(inlet == 1 ? &match : &replacement, 0, value);
  sender.Int(*this, value, inlet, thread);
}

FLOAT_IN(SetFloat) {
  if (inlet != 0) coldRow::Set(inlet == 1 ? &match : &replacement, 0, value);
  sender.Float(*this, value, inlet, thread);
}

LIST_IN(SetList) {
  if (inlet != 0) {
    ReadToken(inlet, value, [this, inlet](std::string_view word) {
      coldTexts::Set(inlet == 1 ? &match : &replacement, 0, word);
    });
  }
  sender.List(*this, value, inlet, thread);
}

#undef className
