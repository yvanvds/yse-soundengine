#include "coldText.h"

#include "pListArgs.h"
#include "pSelector.h"
#include <charconv>

using namespace YSE::PATCHER;

namespace {

  // False when it is not one number, or an int that is too large for one.
  bool Read(std::string_view text, ExprValue& number) {
    while (!text.empty() && IsSelectorSeparator(text.front()))
      text.remove_prefix(1);
    while (!text.empty() && IsSelectorSeparator(text.back()))
      text.remove_suffix(1);
    if (text.empty()) return false;
    if (TokenLooksLikeFloat(text.data(), text.size())) {
      number.isInt = false;
      return ReadNumericToken(text.data(), text.size(), number.f);
    }
    // Not by way of a float, which has no room for all digits of an int.
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto read = std::from_chars(begin, end, number.i);
    return read.ec == std::errc() && read.ptr == end;
  }

} // namespace

void coldTexts::Set(const void* row, std::size_t inlet, std::string_view text) {
  ExprValue number;
  if (!Read(text, number))
    coldRow::SetNone(row, inlet);
  else if (number.isInt)
    coldRow::Set(row, inlet, number.i);
  else
    coldRow::Set(row, inlet, number.f);
}

coldTexts::coldTexts(const void* row, std::size_t count)
  : count_(coldRow::Get(row, count, own_.data())) {}

const coldRow::value* coldTexts::Find(std::size_t inlet) const {
  for (std::size_t i = 0; i < count_; i++)
    if (own_[i].inlet == inlet) return &own_[i];
  return nullptr;
}

std::string_view coldTexts::Get(std::size_t inlet, std::string_view last) {
  const coldRow::value* const own = Find(inlet);
  if (own == nullptr) return last;
  // When it is still there it keeps its spelling, `007` for example.
  ExprValue there;
  if (Read(last, there) && there.isInt != own->real &&
      (there.isInt ? there.i == own->number : there.f == own->Real())) {
    return last;
  }
  const int length =
      ExprFormatValue(own->real ? ExprValue::Float(own->Real()) : ExprValue::Int(own->number),
                      digits_, kExprValueTextMax);
  return {digits_, static_cast<std::size_t>(length)};
}
