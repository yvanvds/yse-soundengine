#include "textSender.h"

#include "outlet.h"
#include <array>

using namespace YSE::PATCHER;

namespace {

  struct place {
    std::atomic<bool> taken{false};
    std::string text;
  };
  using places = std::array<place, textSender::PLACES>;

  // Made with the first object that sends a text. Never freed: a thread can still be in a send
  // when the process ends.
  places& Places() {
    static places* const all = new places;
    return *all;
  }

  // The room that every place has for sure.
  std::atomic<std::size_t> reserved{0};

  // The number of a place that is free, or PLACES.
  std::size_t TakePlace(std::size_t capacity) {
    places& all = Places();
    // A place that was in use during a Reserve can be too small. It is for when there is no other.
    for (const std::size_t least : {capacity, std::size_t{0}}) {
      for (std::size_t i = 0; i < all.size(); i++) {
        if (all[i].taken.load(std::memory_order_relaxed)) continue;
        if (all[i].taken.exchange(true, std::memory_order_acquire)) continue;
        if (all[i].text.capacity() >= least) return i;
        all[i].taken.store(false, std::memory_order_release);
      }
    }
    return all.size();
  }

} // namespace

void textSender::Reserve(std::size_t capacity) {
  own_.reserve(capacity);
  if (capacity <= reserved.load(std::memory_order_relaxed)) return;
  bool complete = true;
  for (place& one : Places()) {
    if (one.taken.exchange(true, std::memory_order_acquire)) {
      complete = false; // the next object tries again
      continue;
    }
    one.text.reserve(capacity);
    one.taken.store(false, std::memory_order_release);
  }
  if (!complete) return;
  std::size_t before = reserved.load(std::memory_order_relaxed);
  while (before < capacity &&
         !reserved.compare_exchange_weak(before, capacity, std::memory_order_relaxed)) {}
}

textSender::text::text(textSender& sender) : sender_(sender) {
  if (!sender.sending_) {
    sender.sending_ = true;
    text_ = &sender.own_;
  } else {
    place_ = TakePlace(sender.own_.capacity());
    if (place_ == PLACES) {
      sender.CountDrop();
      CountUnsent();
      return;
    }
    text_ = &Places()[place_].text;
  }
  text_->clear();
}

textSender::text::~text() {
  if (place_ != PLACES) {
    Places()[place_].taken.store(false, std::memory_order_release);
  } else if (text_ != nullptr) {
    sender_.sending_ = false;
  }
}

std::string_view textSender::Spell(const textMessage& message, char (&digits)[kExprValueTextMax]) {
  if (message.what == LIST) return {message.text, message.length};
  if (message.what == BANG) return {};
  // The patcher's one spelling of a number: no allocation, no locale, and a float keeps its
  // decimal point.
  const ExprValue value =
      message.what == INT ? ExprValue::Int(message.number) : ExprValue::Float(message.real);
  const int length = ExprFormatValue(value, digits, kExprValueTextMax);
  return {digits, length > 0 ? static_cast<std::size_t>(length) : 0};
}

void textSender::PassOn(outlet& out, const textMessage& message, YSE::THREAD thread) {
  switch (message.what) {
  case BANG:
    out.SendBang(thread);
    return;
  case INT:
    out.SendInt(message.number, thread);
    return;
  case FLOAT:
    out.SendFloat(message.real, thread);
    return;
  default:
    break;
  }
  if (message.whole != nullptr) {
    out.SendList(*message.whole, thread);
    return;
  }
  // It waited, so what is left of it is a copy without a string.
  const text sends(*this);
  if (sends.Get() == nullptr) return;
  sends.Get()->assign(message.text, message.length);
  out.SendList(*sends.Get(), thread);
}
