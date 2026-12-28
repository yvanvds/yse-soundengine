/*
  ==============================================================================

    voiceParameters.cpp
    See voiceParameters.hpp and issue #1586.

  ==============================================================================
*/

#include "voiceParameters.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace YSE {
  namespace SYNTH {

    voiceParameters::entry::entry(std::string name, aFlt& value, Flt minimum, Flt maximum,
                                  std::string unit)
      : info{std::move(name), value.load(std::memory_order_relaxed),
             minimum,         maximum,
             std::move(unit), {}},
        number(&value) {}

    voiceParameters::entry::entry(std::string name, aInt& value, std::vector<std::string> labels)
      : info{std::move(name),
             static_cast<Flt>(value.load(std::memory_order_relaxed)),
             0.f,
             labels.empty() ? 0.f : static_cast<Flt>(labels.size() - 1),
             std::string(),
             std::move(labels)},
        choice(&value) {}

    voiceParameters::voiceParameters(std::vector<entry> entries) : entries(std::move(entries)) {}

    int voiceParameters::size() const {
      return static_cast<int>(entries.size());
    }

    const voiceParameter* voiceParameters::info(int index) const {
      if (index < 0 || index >= size()) return nullptr;
      return &entries[static_cast<std::size_t>(index)].info;
    }

    int voiceParameters::find(std::string_view name) const {
      for (int i = 0; i < size(); ++i) {
        if (entries[static_cast<std::size_t>(i)].info.name == name) return i;
      }
      return -1;
    }

    bool voiceParameters::set(int index, Flt value) {
      if (index < 0 || index >= size() || !std::isfinite(value)) return false;
      const entry& e = entries[static_cast<std::size_t>(index)];
      value = std::clamp(value, e.info.minimum, e.info.maximum);
      if (e.choice != nullptr) {
        e.choice->store(static_cast<Int>(std::lround(value)), std::memory_order_relaxed);
      } else {
        e.number->store(value, std::memory_order_relaxed);
      }
      return true;
    }

    bool voiceParameters::set(std::string_view name, Flt value) {
      return set(find(name), value);
    }

    bool voiceParameters::get(int index, Flt& value) const {
      if (index < 0 || index >= size()) return false;
      const entry& e = entries[static_cast<std::size_t>(index)];
      value = e.choice != nullptr ? static_cast<Flt>(e.choice->load(std::memory_order_relaxed))
                                  : e.number->load(std::memory_order_relaxed);
      return true;
    }

    bool voiceParameters::get(std::string_view name, Flt& value) const {
      return get(find(name), value);
    }

  } // namespace SYNTH
} // namespace YSE
