// Two messages that meet in one object on two threads, for an object that sends (issues #1708,
// #1710, #1712). What belongs together has to come out together, so what is compared is everything
// that came out: it has to be what the messages give on one thread, in one of their orders.

#ifndef YSE_TESTS_PATCHER_MEETING_HPP
#define YSE_TESTS_PATCHER_MEETING_HPP

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "patcher/inlet.h"
#include "patcher/sinks.hpp"
#include "support/together.hpp"

namespace TestHelpers::meeting {

  // What came out, in order: a letter for the outlet, and the value.
  struct Log : SinkBase {
    explicit Log(int outlets) : SinkBase(false) {
      for (int i = 0; i < outlets; i++) {
        const std::string letter(1, static_cast<char>('a' + i));
        inputs.emplace_back(this, i == 0, i);
        inputs.back().RegisterBang([this, letter](int, YSE::THREAD) { Add(letter + "!"); });
        inputs.back().RegisterInt(
            [this, letter](int v, int, YSE::THREAD) { Add(letter + std::to_string(v)); });
        inputs.back().RegisterFloat([this, letter](float v, int, YSE::THREAD) {
          Add(letter + std::to_string(static_cast<int>(v)) + ".");
        });
        inputs.back().RegisterList([this, letter](const std::string& v, int, YSE::THREAD) {
          std::string what(letter);
          what.append("(").append(v).append(")");
          Add(what);
        });
      }
    }
    const char* Type() const override {
      return "list_collisions_log";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(const std::string& what) {
      if (onAdd) onAdd();
      const std::scoped_lock lock(mutex_);
      text_ += what + " ";
    }
    std::string Take() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(text_, std::string());
    }

    std::function<void()> onAdd;

  private:
    std::mutex mutex_;
    std::string text_;
  };

  // Counts what comes in, and stores nothing.
  struct Counter : TestHelpers::SinkBase {
    Counter() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterBang([this](int, YSE::THREAD) { Came(); });
      inputs.back().RegisterInt([this](int, int, YSE::THREAD) { Came(); });
      inputs.back().RegisterFloat([this](float, int, YSE::THREAD) { Came(); });
      inputs.back().RegisterList([this](const std::string&, int, YSE::THREAD) { Came(); });
    }
    const char* Type() const override {
      return "meeting_counter";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
    void Came() {
      const int number = ++count;
      if (onCame) onCame(number);
    }
    std::atomic<int> count{0};
    std::function<void(int)> onCame;
  };

  enum class as { LIST, INT, FLOAT };

  // A message: its inlet, and what it says. Without text it is a bang.
  struct Message {
    int inlet = 0;
    std::string text;
    as kind = as::LIST;
  };
  using Messages = std::vector<Message>;
  inline const Message BANG;
  // The empty message, that some objects take to clear something.
  inline const std::string NOTHING = " ";

  // An object with an inlet for a log on each of its outlets.
  template <typename Object> struct Rig {
    Log out;
    Object obj;

    explicit Rig(const std::string& args, int outlets = 1) : out(outlets) {
      obj.SetParams(args);
      REQUIRE(obj.NumOutputs() >= outlets);
      for (int i = 0; i < outlets; i++)
        Wire(obj, i, out, i);
    }
    void Send(const Message& message) {
      YSE::PATCHER::inlet* const in = obj.GetInlet(message.inlet);
      if (message.text.empty()) {
        in->SetBang(YSE::T_GUI);
      } else if (message.kind == as::INT) {
        in->SetInt(std::stoi(message.text), YSE::T_GUI);
      } else if (message.kind == as::FLOAT) {
        in->SetFloat(std::stof(message.text), YSE::T_GUI);
      } else {
        in->SetList(message.text, YSE::T_GUI);
      }
    }
    void Send(const Messages& messages) {
      for (const Message& message : messages)
        Send(message);
    }
  };

  // Every order of the two sides in which each keeps its own.
  inline void EveryOrder(const Messages& one, const Messages& two, std::size_t a, std::size_t b,
                         Messages& order, const std::function<void(const Messages&)>& with) {
    if (a == one.size() && b == two.size()) {
      with(order);
      return;
    }
    if (a < one.size()) {
      order.push_back(one[a]);
      EveryOrder(one, two, a + 1, b, order, with);
      order.pop_back();
    }
    if (b < two.size()) {
      order.push_back(two[b]);
      EveryOrder(one, two, a, b + 1, order, with);
      order.pop_back();
    }
  }

  struct Meeting {
    Messages one;
    Messages two;
  };

  // Lets the two sides meet again and again. What comes out, and what `after` gives then, has to be
  // what one of the orders gives on one thread.
  template <typename Object>
  void Meet(Rig<Object>& rig, const std::string& what, const std::vector<Meeting>& meetings,
            const Messages& before, const Messages& after) {
    constexpr int ROUNDS = 1000;
    Messages others;
    Together together([&] { rig.Send(others); });
    for (const Meeting& m : meetings) {
      std::set<std::string> right;
      Messages order;
      EveryOrder(m.one, m.two, 0, 0, order, [&](const Messages& messages) {
        rig.Send(before);
        rig.out.Take();
        rig.Send(messages);
        rig.Send(after);
        right.insert(rig.out.Take());
      });
      others = m.one;
      int wrong = 0;
      std::string example;
      for (int round = 0; round < ROUNDS; round++) {
        rig.Send(before);
        rig.out.Take();
        together(round % 256, [&] { rig.Send(m.two); });
        rig.Send(after);
        const std::string came = rig.out.Take();
        if (right.count(came) != 0) continue;
        wrong++;
        example = came;
      }
      std::string expected;
      for (const std::string& text : right)
        expected += "[" + text + "] ";
      CAPTURE(what);
      CAPTURE(m.one[0].text);
      CAPTURE(m.two[0].text);
      CAPTURE(expected);
      CAPTURE(example);
      CHECK(wrong == 0);
    }
  }

  // `others` comes in on another thread while the object sends `message` for the first time, so
  // that it finds the object busy for certain.
  template <typename Object>
  void During(Rig<Object>& rig, const Message& message, const std::function<void()>& others) {
    bool first = true;
    rig.out.onAdd = [&] {
      if (std::exchange(first, false)) std::thread(others).join();
    };
    rig.Send(message);
    rig.out.onAdd = nullptr;
    REQUIRE(!first);
  }

} // namespace TestHelpers::meeting

#endif // YSE_TESTS_PATCHER_MEETING_HPP
