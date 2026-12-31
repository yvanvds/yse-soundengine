#include "sendingScope.h"

using namespace YSE::PATCHER;

namespace {
  // Constant-initialised, on the RT-safety terms of the event id in inlet.cpp.
  thread_local const sendingScope* tInnermost = nullptr;
} // namespace

sendingScope::sendingScope(const pObject* sender) : sender_(sender), outer_(tInnermost) {
  tInnermost = this;
}

sendingScope::~sendingScope() {
  tInnermost = outer_;
}

bool sendingScope::Holds(const pObject* sender) {
  for (const sendingScope* scope = tInnermost; scope != nullptr; scope = scope->outer_)
    if (scope->sender_ == sender) return true;
  return false;
}
