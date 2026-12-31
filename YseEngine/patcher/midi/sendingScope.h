#pragma once

namespace YSE {
  namespace PATCHER {

    class pObject;

    /**
     *  @brief The objects that the calling thread is sending from, for `.midiformat` and
     *         `.sxformat`: two threads can send from one at the same time, but a message that
     *         comes back from its outlet is refused.
     *
     *  One lives for as long as an object sends. A message that comes in finds with ``Holds``
     *  whether its own thread is in the middle of that. So there is no guard in the object
     *  that two threads could meet in (issues #1704, #1715).
     */
    class sendingScope {
    public:
      explicit sendingScope(const pObject* sender);
      ~sendingScope();
      sendingScope(const sendingScope&) = delete;
      sendingScope& operator=(const sendingScope&) = delete;
      sendingScope(sendingScope&&) = delete;
      sendingScope& operator=(sendingScope&&) = delete;

      static bool Holds(const pObject* sender);

    private:
      const pObject* sender_;
      const sendingScope* outer_;
    };

  } // namespace PATCHER
} // namespace YSE
