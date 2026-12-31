#pragma once
#include "../pAtomList.h"
#include "../pObject.h"
#include "../pSelector.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief Route a message by what its first item matches, **consuming that
     *         item** — Max's ``route`` (issue #672).
     *
     *  Max: "If the first item of the message is the same as one of the
     *  arguments of route, the rest of the message is sent out the outlet that
     *  corresponds to that argument. If the first item does not match any of
     *  the arguments, the entire message is passed out the rightmost outlet."
     *  And, for the case where the selector was the whole message: "If the
     *  first item of a message matches one of the arguments, but the message
     *  has no additional items, bang is sent out the specified outlet."
     *
     *  ### The stripping is the object
     *
     *  Until #672 this object forwarded the *whole* message out the matched
     *  outlet, which is Max's ``routepass``, not Max's ``route`` — and the
     *  engine's own documentation had described the Max behaviour all along
     *  (``.sel``: "a list is matched on its first element alone and the rest is
     *  dropped — ``.route`` is the object that keeps the remainder"). Code and
     *  docs disagreed, and the code was the odd one out.
     *
     *  Stripping is what makes this a *dispatcher*: ``note 60 100`` becomes
     *  ``60 100`` on the note branch, so the branch works in bare values and
     *  never sees the word that got it there. The pass-through reading is not
     *  lost — it is ``.routepass`` (#483), whose contract guarantees it — so a
     *  patch that relied on the old behaviour swaps the object for that one.
     *
     *  ### The shape, and the no-argument case
     *
     *  Max: "The number of arguments determines the number of outlets, in
     *  addition to the rightmost outlet. ... If there is no argument, there is
     *  one other outlet, which is assigned the number 0." So ``.route note ctl``
     *  has three outlets and a **bare** ``.route`` has two, the first of which
     *  matches the number 0 — the same no-argument rule ``.sel`` reproduces,
     *  from the same sentence in Max's reference.
     *
     *  That default arrived with issue #679. Before it, the outlets were built
     *  in the parameter-parse callback alone, so a bare ``.route`` had *no*
     *  outlets and every message sent to it was dropped — worse than a
     *  degenerate object, because a patch that dropped one in before typing its
     *  arguments lost messages silently rather than passing them on. (Worse
     *  still before #672, which is when the handlers stopped reaching for
     *  ``outputs.back()`` on an empty vector.) ShapePorts() is now called from
     *  the constructor as well as from both parameter callbacks, so **the
     *  object always has at least one match outlet and a fall-through** and no
     *  handler needs an emptiness check.
     *
     *  ``.routepass`` deliberately does the opposite: a bare ``.routepass`` has
     *  the rightmost outlet and nothing else. The two are not inconsistent —
     *  Max documents a default selector for ``route`` and for ``select`` and
     *  none for ``routepass``, and inventing one there would put a branch in a
     *  patch that did not ask for a branch.
     *
     *  ### What leaves a matched outlet
     *
     *  Whatever is left once the leading token is taken off, in the kind that
     *  remainder *is* — the patcher carries a list as text, so the kind has to
     *  be read back out of the text the way Max's parser reads an atom:
     *
     *  - ``.route foo`` + ``foo 1 2`` → the list ``1 2``.
     *  - ``.route foo`` + ``foo 1`` → the **int** 1, not a one-element list;
     *    ``foo 1.5`` → the **float** 1.5, decided by the spelling through the
     *    shared ``TokenLooksLikeFloat``, the same test ``.trigger`` and
     *    ``.match`` use.
     *  - ``.route foo`` + ``foo bar`` → the list ``bar``: a lone symbol has no
     *    type of its own in this patcher.
     *  - ``.route foo`` + ``foo`` → a **bang**. Nothing is left, and Max says
     *    so explicitly.
     *  - ``.route 5`` + the int 5 or the float 5.0 → a **bang**, for the same
     *    reason: the number *was* the message.
     *  - a bang matching a selector spelled ``bang`` → a bang; there is nothing
     *    in a bang to strip.
     *
     *  Anything matching no selector leaves the rightmost outlet whole and in
     *  its own type, so a chain of ``.route`` objects strings together with
     *  each fall-through feeding the next inlet.
     *
     *  ### What matches what
     *
     *  ``.sel``'s matcher, shared with ``.routepass`` — three objects whose
     *  only job is to branch must branch alike. A selector is a **number** or a
     *  **symbol**, decided once when the argument is read, and the two never
     *  match each other: a number matches by value with an int widened to a
     *  float, so ``.route 5`` answers both the int 5 and the float 5.0; a
     *  symbol matches by exact text; a list is matched on its first element
     *  alone, which is a number if it reads as one and a symbol otherwise.
     *
     *  The float half of that is the second defect #672 names. The object used
     *  to compare ``std::to_string(value)`` against the selector text, and
     *  ``std::to_string(5.f)`` is ``"5.000000"`` — a spelling no hand-written
     *  selector ever has, so ``.route 5`` could not match the float 5.0 at all
     *  and ``.route 5.0`` could not either. ``std::to_string`` also allocates
     *  and reads locale state on a handler that runs on whichever thread sent
     *  the message; it is gone from every path here.
     *
     *  The comparison is exact, with the consequences ``.sel`` documents: a
     *  computed float may miss a selector it looks equal to, and a NaN matches
     *  nothing and leaves the rightmost outlet. A selector repeated in the
     *  argument list uses the leftmost of its outlets only.
     *
     *  ### Real-time behaviour
     *
     *  ``Calculate()`` does nothing. Matching is a bounded walk doing a float
     *  compare or a length-checked string compare against a character range —
     *  no ``substr``, no ``std::to_string``, no locale.
     *
     *  A remainder that leaves as a list is copied into a text that was reserved
     *  beforehand, one for every send that is under way (``ProcessTexts``, issue
     *  #1721), so no message allocates, locks or waits. Two threads that meet
     *  here each send their own remainder, and one that comes back from an
     *  outlet does not touch the remainder that is still being sent. The texts
     *  are shared by the whole process, because every synth voice has its own
     *  copy of the patch.
     *
     *  A remainder of more than ``REST_CAPACITY`` characters is **not sent**, and
     *  ``Dropped`` counts it. It is not cut, because what is left of a cut list
     *  is another message. Every list of the list objects fits. What matches no
     *  selector is not copied, so there is no limit to that.
     *
     *  ### Where the matcher lives
     *
     *  In ``SelectorTable`` (``pSelector.h``), shared with ``.sel`` and
     *  ``.routepass`` (issue #680). #672 made this object the *third* copy of a
     *  table, two match functions and a leading-token walk that were already
     *  byte-for-byte identical in the other two, which is how three objects
     *  that are required to branch alike stop doing so. What stays here is the
     *  part this object legitimately does differently: one selector per token
     *  with empty ones kept, so an index into ``list`` is an index into
     *  ``outputs``; the fall back to the single selector ``0``; and the
     *  stripping itself, which is what ``SendRemainder`` does with the offset
     *  ``MatchLeadingToken`` hands back.
     */
    PATCHER_CLASS(gRoute, YSE::OBJ::G_ROUTE)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntValue)
    _FLOAT_IN(SetFloatValue)
    _BANG_IN(SetBangValue)
    _LIST_IN(SetListValue)

    _PARM_CLEAR
    _PARM_PARSE

    /** @brief The longest remainder that is sent as a list: as much as an
     *         ``AtomList`` renders. */
    static constexpr std::size_t REST_CAPACITY = AtomList::RENDER_CAPACITY;

    /** @brief How many remainders were not sent: too long, or every text was in
     *         use (``sendTexts``). Any thread. */
    std::uint64_t Dropped() const {
      return dropped.load(std::memory_order_relaxed);
    }

  private:
    // Sends what is left of @p value from @p offset — the character just past
    // the matched leading token — out outlet @p index, in the kind that
    // remainder is: a bang when nothing is left, an int or a float when it is a
    // single number, and a list otherwise.
    void SendRemainder(int index, const std::string& value, std::size_t offset, YSE::THREAD thread);

    // Rebuild the outlets from the current selector table, docs included: one
    // per selector plus the fall-through. Control thread only — called from the
    // constructor and from the two parameter callbacks, all of which run before
    // the object is wired or published.
    void ShapePorts();

    // The creation arguments, as tokens. One outlet each, plus the
    // fall-through, and the index of a token is the index of its outlet.
    std::vector<std::string> list;

    // `list` resolved into selectors, and the matcher over them — the shared
    // table `.sel` and `.routepass` hold too (#680). One entry per token so the
    // indices stay parallel. Built by ParseParams() on the control thread
    // before the object is published; no message handler writes to it.
    SelectorTable selectors;

    std::atomic<std::uint32_t> dropped{0};
  };
}
}
