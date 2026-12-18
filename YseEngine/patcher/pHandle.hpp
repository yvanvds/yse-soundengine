#pragma once
#include "../headers/defines.hpp"
#include <atomic>
#include <string>
#include "../headers/enums.hpp"
#include "../utils/vector.hpp"

namespace YSE {
  /// @cond INTERNAL
  namespace PATCHER {
    class pObject;
    class patcherImplementation;
  } // namespace PATCHER
  /// @endcond

  /**
   *  @brief Handle to a single object inside a ``patcher``.
   *
   *  Returned by ``patcher::CreateObject`` and the various lookup methods.
   *  Use it to feed external data into the object's inlets, inspect its
   *  outlets, read or write GUI metadata, and walk the loaded graph after
   *  ``patcher::ParseJSON``.
   *
   *  The patcher owns the underlying object — do not delete the handle
   *  directly; call ``patcher::DeleteObject`` instead.
   *
   *  Every call is for control threads, and every call is safe while another
   *  control thread edits the patch — including a ``SetParams`` on this same
   *  object that rebuilds it and swaps the rebuilt one in behind the handle
   *  (issue #968). ``GetParams``, ``GetGuiProperty``, ``SetGuiProperty`` and
   *  the three connection queries take the patcher's lock. ``Type``,
   *  ``GetName``, ``GetID``, ``GetInputs``, ``GetOutputs`` and the
   *  ``GetGuiValue`` family take none, so GUI polling never waits on an edit.
   *  A call that races such a swap answers for the object before it or the
   *  one after it. Using a handle after ``DeleteObject`` has removed it is
   *  still the caller's error.
   */
  class API pHandle {
  public:
    /** @brief Construct a handle around a patcher object. Engine-internal. */
    pHandle(PATCHER::pObject* obj);

    /** @brief Type identifier of the underlying object (see ``YSE::OBJ``). */
    const char* Type() const;

    /** @brief Send a bang to inlet ``inlet``. */
    void SetBang(unsigned int inlet);

    /** @brief Send an integer to inlet ``inlet``. */
    void SetIntData(unsigned int inlet, int value);

    /** @brief Send a float to inlet ``inlet``. */
    void SetFloatData(unsigned int inlet, float value);

    /** @brief Send a string or list to inlet ``inlet``. */
    void SetListData(unsigned int inlet, const std::string& value);

    /** @brief Reconfigure the object using a new argument string. */
    void SetParams(const std::string& args);

    /** @brief Read a GUI property by key (used by patcher editors). */
    std::string GetGuiProperty(const std::string& key);

    /** @brief Write a GUI property. */
    void SetGuiProperty(const std::string& key, const std::string& value);

    /** @brief Read the contents this object saves with a patch (issue #1350).
     *
     *  Writes into ``state`` the JSON that ``patcher::DumpJSON`` writes under
     *  this object's ``"state"`` key — a ``.coll``'s entries, a ``.function``'s
     *  points — or an empty string for an object that has nothing to save.
     *
     *  Returns false, with ``state`` empty, when the contents could not be
     *  read: a message held the object's store through every retry, the
     *  #940 case a whole-patch save logs. Empty with true means "nothing
     *  saved"; empty with false means "try again".
     *
     *  One difference from the record in a dump: a ``.preset`` names the
     *  objects in its slots by their storage ID (``GetID``) here, not by their
     *  rank in the dump. A rank only means something against a whole-patch
     *  load; an ID means the same thing to the host as to the engine, so a
     *  host copying a ``.preset`` remaps the IDs to its copies.
     *
     *  Takes the patcher's lock. Control threads only.
     */
    bool GetState(std::string& state);

    /** @brief Replace the contents this object saves with a patch (issue #1350).
     *
     *  ``state`` is what ``GetState`` returns, in the same format. Applied the
     *  way a load applies it: the object is rebuilt with its current
     *  parameters, GUI properties, cords, ID and container, ``state`` is
     *  restored into the rebuilt object before the audio thread can see it,
     *  and the rebuilt object replaces this one behind the handle, exactly as
     *  a ``SetParams`` that changes the object's shape does. So it is safe on
     *  a playing patch, and what the object picked up at run time without
     *  saving it (a ``.number``'s value, a filter's memory, a playing file's
     *  position) starts over, as it would after a load.
     *
     *  The load rules hold. Contents shared by name — a named ``.coll``,
     *  ``.dict`` or ``.array``, a ``~polybuffer`` set, an ``~sflist`` cue
     *  table — belong to the name, which is still bound while the object is
     *  rebuilt, so they are kept as they are rather than overwritten (change
     *  them with messages). A ``state`` an object does not save is ignored.
     *
     *  An empty string (or JSON ``null``) is "nothing to restore": true, and
     *  the object is left alone. Throws ``std::exception`` on malformed JSON
     *  or a state the object cannot read, with the object left as it was.
     *  Returns false when there is no object to rebuild. Takes the patcher's
     *  lock. Control threads only.
     */
    bool SetState(const std::string& state);

    /** @brief Number of inlets on this object. */
    int GetInputs();

    /** @brief Number of outlets on this object. */
    int GetOutputs();

    /** @brief Whether inlet ``inlet`` accepts an audio signal. */
    bool IsDSPInput(unsigned int inlet);

    /** @brief Data type produced by outlet ``pin``.
     *
     *  On a subpatcher this answers for the ``.outlet`` / ``~outlet`` claiming
     *  index ``pin`` (``ANY`` / ``BUFFER``), and ``OUT_TYPE::INVALID`` when no
     *  boundary object claims it — the same resolution ``IsDSPInput`` makes on
     *  the inlet side.
     */
    YSE::OUT_TYPE OutputDataType(unsigned int pin);

    /** @brief Whether outlet ``pin`` is a link outlet (issue #1410).
     *
     *  A link outlet, such as ``~tapin``'s, reports ``BUFFER`` but carries no
     *  samples: its cord shares a delay line, connects only to an inlet for
     *  which ``AcceptsLinkInput`` is true, and is no sample dependency, so a
     *  loop through it is legal. False for a pin that names nothing and on a
     *  subpatcher, whose boundary objects carry no link.
     */
    bool IsLinkOutput(unsigned int pin);

    /** @brief Whether inlet ``inlet`` takes a link cord (issue #1410): the
     *  left inlet of ``~tapout``. Resolved through a subpatcher's boundary like
     *  ``IsDSPInput``; false for a pin that names nothing. */
    bool AcceptsLinkInput(unsigned int inlet);

    /** @brief Display name of this object (set in the patcher source). */
    std::string GetName();

    /** @brief Original creation argument string. */
    std::string GetParams();

    /** @brief Storage ID, unique among the owning patcher's live objects.
     *
     *  Assigned by the patcher when the object is created and stable for the
     *  object's lifetime. This is the number ``patcher::DumpJSON`` writes for
     *  the object and that ``GetConnectionTarget`` reports for edges pointing
     *  at it. IDs are *not* unique across patchers — two patchers each number
     *  their own objects from 0 (issue #730) — so use
     *  ``patcher::GetHandleFromID`` on the patcher the object belongs to.
     *
     *  IDs are kept dense: the patcher issues the smallest number no live
     *  object holds, so a deleted object's ID goes to the next object created
     *  and a long editing session does not push a small patch's numbering up
     *  (issue #733). The consequence for a caller is that an ID names an object
     *  only while that object is alive — an ID cached across a delete may
     *  resolve to the object that inherited the number rather than to nothing.
     *  Hold the ``pHandle*`` for a lasting reference; use the ID for storage
     *  and for talking about a patch.
     */
    unsigned int GetID();

    /** @brief Number of connections leaving outlet ``outlet``.
     *
     *  0 when the object has no such outlet — ``SetParams`` can shrink an
     *  object's outlet count, so an outlet number cached across a re-parse may
     *  no longer name anything (issue #737). Compare against ``GetOutputs()``
     *  to tell an absent outlet from an unconnected one.
     *
     *  This and the two queries below take the patcher's lock (issue #966),
     *  so they are safe while another control thread edits the patch, but
     *  each answers on its own: a connection counted here can be gone by the
     *  next call, which then answers ``UINT_MAX``. Control threads only.
     */
    unsigned int GetConnections(unsigned int outlet);

    /** @brief ID of the target object of one connection from outlet ``outlet``.
     *
     *  ``UINT_MAX`` when there is no such outlet or no such connection on it.
     *  Not 0: IDs start at 0 (issue #730), so 0 is a real target.
     */
    unsigned int GetConnectionTarget(unsigned int outlet, unsigned int connection);

    /** @brief Inlet on the target that this connection reaches.
     *
     *  ``UINT_MAX`` (``pObject::kNoInletIndex``) when there is no such outlet
     *  or no such connection on it. Not 0: inlet 0 is the leftmost inlet and
     *  the one most edges arrive at (issue #736).
     */
    unsigned int GetConnectionTargetInlet(unsigned int outlet, unsigned int connection);

    /** @brief Current GUI state of this object, as one string.
     *
     *  For a scalar control (``.slider``, ``.t``, ``.i``, ...) this is the
     *  value; for a structured one (``.rslider``, ``.multislider``,
     *  ``.matrixctrl``) it is every cell, space separated, in index order.
     *  Empty for an object with no GUI state.
     *
     *  Host thread, and it may be *destructive*: ``.b`` reports the press it
     *  is clearing. Poll an object through this call or through
     *  ``GetGuiValueAt`` once per frame, never both. See the GUI value
     *  protocol block in ``patcher/pObject.h`` for the full contract.
     */
    std::string GetGuiValue();

    /** @brief How many cells this object's GUI state has. 1 for a scalar control. */
    unsigned int GetGuiValueCount();

    /** @brief One cell of the GUI state, or "" past the end.
     *
     *  Cell 0 of a scalar control is exactly what ``GetGuiValue`` returns.
     *  Cells are sampled one call at a time and the read is not atomic across
     *  them — use ``GetGuiValue`` when a coherent snapshot matters.
     */
    std::string GetGuiValueAt(unsigned int index);

    /** @brief Whether this object accepts its own GUI state back on inlet 0.
     *
     *  True means the round trip holds: ``SetListData(0, GetGuiValue())``
     *  restores the state that was read, and ``SetListData(0, "set <index>
     *  <value>")`` writes a single cell. That is how a preset is restored —
     *  as ordinary messages on the control thread, never by writing another
     *  object's state directly.
     *
     *  The round trip is the half a preset needs and it holds unconditionally.
     *  The cell form has one carve-out, stated in the protocol block: a
     *  one-cell control whose cell is free text (``.textedit``) takes its whole
     *  inlet verbatim, because a text cell can hold the word ``set``. With one
     *  cell the two forms are the same write anyway.
     *
     *  True for every GUI control that holds state, including the scalar
     *  controls ``.slider``, ``.i``, ``.f``, ``.dial``, ``.incdec`` and ``.t``
     *  (issue #846). False for ``.b``, whose value is a consume-on-read press
     *  report that a restore could only replay; for ``.preset``, whose value
     *  is its read-only active slot; for the message boxes ``.m`` and ``.l``;
     *  and for the non-GUI objects that report a read-only value
     *  (``.counter``, ``.accum``, ...).
     */
    bool GuiValueIsSettable();

    /// @cond INTERNAL
    /// A GUI-value read the C ABI holds for its next call on this handle
    /// (issue #1338). The engine never reads or writes it: it lives here only
    /// because it has to die with the handle. yse_phandle_get_gui_value and
    /// yse_phandle_get_gui_value_at follow the snprintf convention, so a host
    /// asks for the length with a NULL buffer and then reads into a buffer of
    /// that size. Each call used to poll the object, so for a consume-on-read
    /// object (``.b``, a momentary ``.led``) the size query took the press and
    /// the fill read the idle value. A read that does not fit is held here
    /// instead, and the next read of the same value hands it back without
    /// polling. Host thread only, like the GUI value reads themselves.
    struct HeldGuiValue {
      bool held = false;
      bool whole = false; // the whole-state read rather than one cell
      unsigned int cell = 0; // which cell, when !whole
      std::string value;
    };
    HeldGuiValue heldGuiValue;
    /// @endcond

  private:
    // The object this handle stands for. Not fixed: a SetParams that changes
    // the object's shape builds a replacement and swaps it in here, under the
    // owning patcher's lock, retiring the old one (issue #234). So a reader on
    // another thread loads it atomically, and a getter pins the patcher before
    // the load so the reclaimer cannot free the object it loaded (issue #968).
    std::atomic<PATCHER::pObject*> object;
    // The patcher that owns the object, or null for a standalone one (unit
    // tests). Fixed at construction: a replacement joins the same patcher, so
    // finding the patcher never has to go through `object`.
    PATCHER::patcherImplementation* const owner;

    // The object, for the owning patcher when it holds its own lock — the
    // lock every write to `object` is made under.
    PATCHER::pObject* ObjectUnderLock() const {
      return object.load(std::memory_order_relaxed);
    }

    // A getter's read of `object`: pins the owner, then loads (pHandle.cpp).
    class pinnedRead;

    friend class YSE::PATCHER::patcherImplementation;
  };

} // namespace YSE
