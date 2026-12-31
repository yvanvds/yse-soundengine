Writing a patcher object
========================

This page is for contributors who want to add an object type to the engine. It
walks through how the existing objects are built: the class and its macros,
inlets and outlets, creation arguments, the documentation every object
carries, signal objects, the optional hooks, registration, and the tests. It
uses two real objects as examples: ``.swap`` (a control object, ``gSwap``) and
``~rand`` (a signal object, ``dRand``).

Read :doc:`realtime` first. It explains which thread a handler runs on and the
rules that follow from that. This page does not repeat them. It shows how an
object meets them.

The files you touch
-------------------

Adding ``.swap`` (issue `#476
<https://github.com/yvanvds/yse-soundengine/issues/476>`_) changed these
files. A new object touches the same set:

.. list-table::
   :header-rows: 1
   :widths: 44 56

   * - File
     - What you add
   * - ``YseEngine/patcher/<folder>/gSwap.h`` and ``.cpp``
     - The object itself. The folder is the family: ``math``,
       ``genericObjects``, ``guiObjects``, ``midi``, ``time``, ``filters``,
       ``generatorObjects``, and the topic folders of the MSP port (see
       `Porting an MSP object`_).
   * - ``YseEngine/patcher/pObjectList.hpp``
     - The type name constant: ``DEFOBJ(G_SWAP, ".swap");``. Also add the
       constant to the grouped list in the comment at the top of the file.
   * - ``YseEngine/patcher/pRegistry.cpp``
     - An ``#include`` of the header and one ``Add(...)`` line.
   * - ``YseEngine/CMakeLists.txt``
     - The ``.cpp`` in ``YSE_SRCS`` **and** in the ``PATCHER_SUPPRESS``
       ``set_source_files_properties`` list.
   * - ``Tests/patcher/test_patcher_swap.cpp``
     - The object's own test file.
   * - ``Tests/CMakeLists.txt``
     - The test file in ``YSE_TEST_SOURCES`` **and** in the
       ``_patcher_test_suppress`` ``set_source_files_properties`` list.
   * - ``documentation/source/_data/patcher_objects.json``
     - Regenerated with ``python yse.py dump-patcher-meta``. Never edit it by
       hand.
   * - ``documentation/source/_data/patcher_notes/<category>.rst``
     - The object's reference notes, if it needs more than its summary (see
       `Documentation`_).

Two CMake lists per side is easy to get wrong. The second list gives patcher
files the warning flags they need (``-Wno-unused-parameter`` and the
``json.hpp`` suppressions). Leave a file out of it and it still builds, but
with a page of warnings.

You do **not** touch the C API. It reads the registry, so a registered object
can be created with ``yse_patcher_create_object`` and is described by the
metadata calls without any change there (see `The C API`_).

Names
-----

Four names identify an object, and they follow fixed patterns:

.. list-table::
   :header-rows: 1
   :widths: 22 30 48

   * - Name
     - Example
     - Rule
   * - Type name
     - ``.swap``, ``~saw``
     - ``~`` for a signal object, ``.`` for a control object. This is the
       string patches, ``DumpJSON`` and the C API use, so it can never change
       once released.
   * - ``YSE::OBJ`` constant
     - ``G_SWAP``, ``D_SAW``
     - ``D_`` for signal objects, ``G_`` for control objects, ``M_`` for MIDI
       objects.
   * - Class
     - ``gSwap``, ``dSaw``
     - ``g`` for control, ``d`` (or the older ``p``) for signal, ``m`` for
       MIDI.
   * - Files
     - ``gSwap.h``, ``gSwap.cpp``
     - The class name.

Most objects follow a Max or Pd object. Keep Max's name and behaviour unless
there is a reason not to, and write the reason down in the header.

The class
---------

An object is a subclass of ``YSE::PATCHER::pObject``, declared with the
macros at the bottom of ``YseEngine/patcher/pObject.h``. This is the
declaration of ``.swap``, from ``math/gSwap.h`` (the long doc comment and the
test accessors are left out):

.. code-block:: cpp

   #pragma once
   #include "../pObject.h"
   #include <cstddef>
   #include <string>

   namespace YSE {
     namespace PATCHER {

       PATCHER_CLASS(gSwap, YSE::OBJ::G_SWAP)
       _NO_MESSAGES
       _NO_CALCULATE

       _BANG_IN(SetLeftBang)
       _INT_IN(SetLeftInt)
       _FLOAT_IN(SetLeftFloat)
       _LIST_IN(SetLeftList)

       _INT_IN(SetRightInt)
       _FLOAT_IN(SetRightFloat)

       _PARM_CLEAR
       _PARM_PARSE

       // ... accessors the tests read ...

     private:
       // ... helpers ...
       std::string argument;
       Value left;
       Value right;
     };

   } // namespace PATCHER
   } // namespace YSE

What the macros do:

``PATCHER_CLASS(className, name)``
   Opens ``class className : public pObject`` with a ``public:`` section,
   declares the constructor, a ``Type()`` that returns ``name``, and a static
   ``Create()`` for the registry. You close the class with ``};`` yourself.
``_NO_MESSAGES`` / ``_DO_MESSAGES``
   Whether the object takes word commands through ``SetMessage``. Most
   objects parse words in their list handler instead and use
   ``_NO_MESSAGES``. ``_DO_MESSAGES`` also makes ``HandlesMessages()`` answer
   true, which changes how a message box's text reaches the object (see
   :doc:`messages`).
``_NO_CALCULATE`` / ``_DO_CALCULATE``
   Whether ``Calculate()`` does anything (see `When an object computes`_).
``_BANG_IN(f)``, ``_INT_IN(f)``, ``_FLOAT_IN(f)``, ``_LIST_IN(f)``, ``_BUFFER_IN(f)``
   Declare one message handler each. Signatures:
   ``(int inlet, THREAD)`` for a bang, ``(value, int inlet, THREAD)`` for the
   others, with ``const std::string&`` for a list and ``DSP::buffer*`` for a
   buffer.
``_PARM_CLEAR`` / ``_PARM_PARSE``
   Declare the two argument callbacks (see `Creation arguments`_).
``_DO_RESET``
   Declares ``ResetDSP()`` for a signal object that must forget its input
   buffer every block (see `Signal objects`_).

The ``.cpp`` defines ``className`` before it uses the definition macros:

.. code-block:: cpp

   #include "gSwap.h"
   #include "../pListArgs.h"
   #include "../pObjectList.hpp"
   #include "gExprEval.h"
   #include <cstddef>
   #include <string>

   using namespace YSE::PATCHER;

   #define className gSwap

After that, ``CONSTRUCT()`` (or ``CONSTRUCT_DSP()`` for a signal object) opens
the constructor, and ``BANG_IN(f)``, ``INT_IN(f)``, ``FLOAT_IN(f)``,
``LIST_IN(f)``, ``BUFFER_IN(f)``, ``CALC()``, ``RESET()``, ``PARM_CLEAR()``
and ``PARM_PARSE()`` open the matching definitions. They expand to ordinary
member function headers, so the parameter names ``value``, ``inlet``,
``buffer`` and ``thread`` are fixed.

The constructor
---------------

The constructor builds the object's whole shape: pins, arguments and
documentation. This is ``.swap``'s, with the comments and the long text
strings shortened:

.. code-block:: cpp

   CONSTRUCT() {
     ADD_IN_0;
     REG_BANG_IN(SetLeftBang);
     REG_INT_IN(SetLeftInt);
     REG_FLOAT_IN(SetLeftFloat);
     REG_LIST_IN(SetLeftList);

     ADD_IN_1;
     REG_INT_IN(SetRightInt);
     REG_FLOAT_IN(SetRightFloat);

     ADD_OUT_ANY;
     ADD_OUT_ANY;

     REG_PARM_CLEAR;
     REG_PARM_PARSE;
     ADD_PARAM(argument);

     ApplyArgument();

     ADD_DESCRIPTION(
         "Reverses the order of a pair of numbers: ... ");
     ADD_CATEGORY(pCategory::MATH);
     INLET_DOC(0, "left",
               "Hot. An int or float is stored and the pair is then released; ... ",
               "any number");
     INLET_DOC(1, "right",
               "Cold — the value is stored for the next release and nothing is sent. ... ",
               "any number");
     OUTLET_DOC(0, "fromRight",
                "The number stored from inlet 1 (or the creation argument), ... ",
                "any number");
     OUTLET_DOC(1, "fromLeft",
                "The number that arrived at inlet 0, as the kind it was given in. ... ",
                "any number");
     PARAM_DOC("right", "0",
               "The initial value of the right slot, ... ",
               "any number");
   }

The constructor runs on the control thread, before the object is part of any
graph, so it may allocate. When a patch creates an object, the patcher calls,
in this order: the constructor, ``SetParams`` with the creation arguments,
then ``SetParent`` with the patcher.

Inlets and outlets
------------------

``ADD_IN_0`` to ``ADD_IN_5`` add an inlet. Inlet 0 is **hot** and the others
are **cold** (see :doc:`messages`). Add them in order. Each ``REG_*_IN``
line that follows attaches a handler to the inlet added last. An inlet takes
exactly the message types you register on it. The others are ignored, and
the metadata reports the set as the inlet's ``accepts`` list.

One handler function may be registered on several inlets. That is why every
handler gets the inlet number, and why ``.swap``'s handlers start with a
check:

.. code-block:: cpp

   INT_IN(SetLeftInt) {
     if (inlet != 0) return;
     left.kind = Kind::INT;
     left.intValue = value;
     Emit(thread);
   }

   INT_IN(SetRightInt) {
     if (inlet != 1) return;
     right.kind = Kind::INT;
     right.intValue = value;
   }

``ADD_OUT_BANG``, ``ADD_OUT_INT``, ``ADD_OUT_FLOAT``, ``ADD_OUT_LIST``,
``ADD_OUT_BUFFER`` and ``ADD_OUT_ANY`` add an outlet of that type. Use
``ANY`` when the outlet can carry more than one type, as ``.swap``'s do: it
forwards an int as an int and a float as a float. Send with
``outputs[i].SendBang(thread)``, ``SendInt``, ``SendFloat``, ``SendList`` or
``SendBuffer``, and always pass on the ``thread`` you were given.

A send is synchronous: it returns only after everything downstream has run.
So:

- **Send right to left.** When one message fires several outlets, send the
  rightmost first (see :doc:`messages`).
- **Copy your state before the first send.** A cord from your outlet back to
  your own inlet runs your handler again, inside the send. ``.swap`` copies
  both values into locals before it sends either of them:

  .. code-block:: cpp

     void gSwap::Emit(YSE::THREAD thread) {
       const Value fromLeft = left;
       const Value fromRight = right;

       Send(1, fromLeft, thread);
       Send(0, fromRight, thread);
     }

When an object computes
~~~~~~~~~~~~~~~~~~~~~~~

After a **hot** inlet's handler returns, the inlet calls the object's
``Calculate()`` (through ``CalculateIfReady``). Objects use this in one of two
ways:

- **Emit from the handler**, and declare ``_NO_CALCULATE``. This is what
  ``.swap`` does, and what most recent objects do. Each handler decides for
  itself whether its message produces output, so a bad list can be ignored
  without sending anything.
- **Store in the handler and emit from** ``CALC()``. The older objects work
  this way. ``.+`` (``gAdd``) stores both operands in its handlers and its
  ``CALC()`` sends the sum. Every message on the hot inlet then produces
  output. Do not do this in a new object: when two threads send at the same
  moment, both can send the last number, and the other one is lost.

For a control object, ``Calculate()`` has no other caller, unless the object
is a poller (see `Optional hooks`_).

Pins that depend on the arguments
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Objects like ``.gate``, ``.route`` and ``.trigger`` take their pin count from
a creation argument. They add the pins from ``PARM_PARSE()`` and remove
them in ``PARM_CLEAR()``. The constructor still builds the shape the object
has **without** arguments, and documents every pin of that shape. That shape
is what the metadata describes.

Creation arguments
------------------

``ADD_PARAM(field)`` registers a member as the next creation argument. The
argument string is split on whitespace and the tokens are written into the
registered fields from left to right. A field can be an ``int``, ``float``,
``std::atomic<int>``, ``std::atomic<float>``, ``std::string`` (one token) or
``std::vector<std::string>`` (the rest of the tokens, so it must come last).
Set the field's default before or after ``ADD_PARAM``. Either works, because
the arguments are only parsed after the constructor. Tokens beyond the last
parameter are ignored.

The patcher stores the argument string as given. ``DumpJSON`` writes that
string, not the values you parsed from it, so a save and a load give the
object back the same arguments.

``REG_PARM_CLEAR`` and ``REG_PARM_PARSE`` register the two callbacks. The
parse callback runs after the tokens are written, so it can turn them into
state or pins. The clear callback runs before, and is the whole of what
``SetParams("")`` does, so it must put the object back in its no-argument
shape. ``.swap`` needs both, because the argument's spelling decides whether
the right slot holds an int or a float:

.. code-block:: cpp

   PARM_CLEAR() {
     argument.clear();
     ApplyArgument();
   }

   PARM_PARSE() {
     ApplyArgument();
   }

Your choice here also decides what a **live** ``SetParams`` does to a running
object (see :doc:`building`):

- If the object registers only numeric fields and no callbacks, the new
  numbers are queued and written into the running object at the start of the
  next block. Its state is kept. Those fields are read on the audio thread,
  so make them atomic if a control thread can write them some other way too.
- If it registers a callback, or a text or list parameter, the patcher builds
  a **new** object with the new arguments and swaps it in. Your object does
  not have to handle a change of arguments while it runs, but it does lose its
  state.

Documentation
-------------

Every object documents itself in its constructor. This text becomes the
object's entry in :doc:`objects/index`, the C API metadata and the JSON
snapshot, so write it for a patch author, not for a reviewer.

``ADD_DESCRIPTION(text)``
   A summary of what the object does: one to three sentences, at most 300
   characters. The C API hands this string to hosts
   (``yse_patcher_get_type_description``), where an editor shows it as a
   tooltip, and it heads the object's reference entry.
``ADD_CATEGORY(pCategory::...)``
   The reference page and palette group it goes in: ``OSC``, ``FILTER``,
   ``MATH``, ``GUI``, ``TIME``, ``MIDI``, ``ROUTING``, ``CONTROL``, ``LIST``,
   ``STRING``, ``COLLECTION``, ``DICT``, ``ARRAY``, ``RANDOM``, ``IO``,
   ``ENCAPSULATION``, ``SEQUENCE``, ``DELAY``, ``DYNAMICS``, ``SAMPLING``,
   ``SPECTRAL`` or ``ANALYSIS``. ``GENERIC`` is refused by a test. Pick
   the closest real category instead.
``INLET_DOC(index, label, doc, range)`` and ``OUTLET_DOC(...)``
   One for every pin the constructor creates. The label is a short name
   (``"left"``, ``"fromRight"``). ``range`` is free text such as
   ``"0-127"``, ``"any number"`` or ``"bang"``, and may be ``""``.
``PARAM_DOC(name, default, doc, range)``
   One for every ``ADD_PARAM``, in the same order. The name is the one a
   patch author sees, and need not be the field's name: ``.swap`` registers
   ``argument`` and documents it as ``"right"``.
``PARAM_DOC_REST(name, default, doc, range)``
   The same, for a last ``std::vector<std::string>`` parameter that takes
   every remaining word: ``.pack``'s ``elements``, ``.prepend``'s
   ``message``, ``~lores``'s ``cutoff`` and resonance. The metadata marks it
   variadic (``yse_patcher_get_param_variadic``, ``"variadic"`` in the
   JSON), so a host checking typed arguments accepts ``.pack 0 0 0`` and
   still flags the ``999`` in ``~sine 440 999``. A list parameter whose
   object reads only its first word keeps ``PARAM_DOC`` and is named in the
   test's ``oneWordLists``.
``ADD_DSP_CLASS(DSP::...)``
   The ``YSE::DSP`` class the object runs, written relative to ``YSE``
   (``ADD_DSP_CLASS(DSP::bandLimitedRandom)``): once per class, the main one
   first. The object's reference entry links to the class, and
   :doc:`/api/dsp_classes` lists the object under it. A ``~`` object must
   name its class; only a graph object that runs none (audio in and out, the
   subpatch boundary) is listed as such in ``test_doc_coverage.cpp``.

Every ``INLET_DOC`` and ``OUTLET_DOC`` indexes into the pins, so call them
after the pins exist.

Anything a patch author needs beyond the summary (the behaviour in detail,
edge cases, message formats, examples) goes in the object's **notes**, in
``documentation/source/_data/patcher_notes/<slug>.rst``, the file for its
category (the slugs are in ``_PATCHER_CATEGORIES`` in
``documentation/source/conf.py``). A marker line naming the object starts
its notes, and they run to the next marker:

.. code-block:: rst

   .. patcher-object:: .swap

   Ordinary reStructuredText: paragraphs, bullet lists, code blocks.

The docs build renders the notes under the summary, before the pin and
parameter tables. ``README.md`` in that directory has the full format.
Implementation details that only matter to contributors (real-time
reasoning, algorithms, threading) belong in source comments, not in either.

Describe YSE on its own terms. The summary, the pin and parameter docs and
the notes never mention Max, even when the object follows a Max object (the
header comment is the place to record that).

The tests check that every pin and every documented parameter has a label
and a text, and that the number of ``PARAM_DOC`` calls equals the number of
``ADD_PARAM`` calls. They cannot check the order, so keep the two lists in
step yourself. They also hold the summary to 300 characters and reject the
word "Max" in it and in the pin and parameter docs. ``DocRuleExempt()`` in
``Tests/patcher/test_doc_coverage.cpp`` is the allow-list for objects that
break that rule. It is empty and must stay empty: every object, including a
new one, follows the rule. The docs build applies the same word
check to the notes files, and fails on notes for an object that does not
exist or that already has notes.

Rules for the handlers
----------------------

Any handler can run on the audio thread (see :doc:`realtime`), so every
message handler, and ``Calculate()``, follows the audio thread's rules: no
allocation, no lock, no I/O, no log line. In practice:

- **Size storage on the control thread.** Allocate buffers in the
  constructor or in ``PARM_PARSE()``, and refuse input that does not fit.
- **Parse without allocating.** Walk a list's ``const std::string&`` in place.
  ``.swap`` reads its two numbers with ``ReadNumericToken`` and
  ``TokenLooksLikeFloat`` from ``pListArgs.h``, into locals on the stack.
- **Guard shared state without waiting.** Two threads can send to one object at
  the same moment (a host ``pHandle::SetFloatData`` while the audio thread
  delivers a queued value). Give an object with state an ``objectTurns`` member
  (``objectTurns.h``) and return it from ``Turns()``, as ``.trigger`` does. Its
  handlers then run one at a time: the thread that came first also carries out
  the message of the other one. Only a message that comes back from an outlet
  still arrives inside the send it came from. So send a text from a
  ``turnText``, not from a member that this message can change.
- **Guard what is not a message.** Contents that a save or a file result also
  reads or changes need a test-and-set flag of their own, that never waits:
  ``.coll``, ``.funbuff`` and ``.table`` each declare a small ``storeGuard``
  class for this. State that a GUI polls from the host must be atomic.
- **A store with a name can wait, offline.** In an offline render the guard of a
  ``storeBinding`` waits until the sounds before this one are done, when other
  patches use the store too (issue `#1689
  <https://github.com/yvanvds/yse-soundengine/issues/1689>`_). So take it while you
  hold nothing that another patcher may need. On a device it never waits. To read
  something in the store without the guard, call ``AwaitTurn()`` first. An object
  that finds stores by name in a background task needs a ``storeFinder``.
- **Count what you refuse.** A refusal on the audio thread cannot log. Keep a
  counter that the tests can read (see :doc:`realtime`).
- **Hand slow work to the engine.** Waiting and scheduling go through
  ``Scheduler()`` (:doc:`time`), files through ``FileIO()`` (:doc:`files`),
  and domain clocks through ``Clocks()``. The recipes are in the headers of
  ``time/messageScheduler.h``, ``io/fileScheduler.h`` and
  ``time/clockBridge.h``.

A ``THREAD`` argument of ``T_GUI`` does not mean "control thread". The engine
also delivers ``T_GUI`` on the audio thread (see :doc:`realtime`), so never
use it as permission to lock or allocate.

Signal objects
--------------

A signal object passes a buffer of 128 samples along each signal cord, once
per block. ``~rand`` is a small complete one. Its header:

.. code-block:: cpp

   PATCHER_CLASS(dRand, YSE::OBJ::D_RAND)
   _NO_MESSAGES
   _DO_CALCULATE

   _FLOAT_IN(SetFrequency)
   _INT_IN(SetFrequencyInt)

   private:
     DSP::bandLimitedRandom random;
     aFlt frequency;
   };

And its source:

.. code-block:: cpp

   CONSTRUCT_DSP() {
     frequency = 0.f;

     // in 0: frequency (signal, float or int)
     ADD_IN_0;
     REG_SIGNAL_IN;
     REG_FLOAT_IN(SetFrequency);
     REG_INT_IN(SetFrequencyInt);

     // out 0: the random signal
     ADD_OUT_BUFFER;

     ADD_PARAM(frequency);

     ADD_DESCRIPTION("Band-limited random signal: picks a new random value at a given frequency and "
                     "glides to it in a straight line. Smooth random modulation for vibrato drift or "
                     "a wandering filter.");
     ADD_CATEGORY(pCategory::OSC);
     ADD_DSP_CLASS(DSP::bandLimitedRandom);
     INLET_DOC(0, "freq",
               "How often a new random value is picked, in Hz: a signal, or a number used while no "
               "signal is connected. The sign is ignored; 0 holds the current value.",
               "0 to the sample rate");
     OUTLET_DOC(0, "out", "The random signal, starting at 0.", "-1 to 1");
     PARAM_DOC("frequency", "0", "Frequency in Hz used while no signal is connected.",
               "0 to the sample rate");
   }

   FLOAT_IN(SetFrequency) {
     frequency = value;
   }

   INT_IN(SetFrequencyInt) {
     frequency = static_cast<float>(value);
   }

   CALC() {
     // A connected frequency signal wins over the number (issue #1036).
     DSP::buffer& out =
         inputs[0].IsConstant() ? random(frequency) : random(inputs[0].Signal(frequency));
     outputs[0].SendBuffer(&out, thread);
   }

How the render drives it:

- ``CONSTRUCT_DSP()`` marks the object as a signal object.
- ``REG_SIGNAL_IN`` makes the inlet a signal inlet. ``CALC()`` reads it with
  ``inputs[n].Signal(fallback)``, which never returns null: it is the buffer
  that arrived, the sum when several cords end on the inlet, or, with no
  cord, the inlet's own buffer filled with ``fallback``.
  ``inputs[n].IsConstant()`` says which, so an object can take a scalar path
  (here ``random(frequency)``) instead of reading a buffer of identical samples.
  The rules a patch author sees are in :ref:`patcher-signal-inlets`.
- Pass the object's float for that inlet as the fallback. The inlet then
  follows the rule for patch authors: the last number sent to it, else the
  creation argument (``ADD_PARAM``), else the default. A connected signal
  wins over it.
- At the start of every block the patcher calls ``ResetDSP()`` on every
  object, which marks each signal inlet as not yet arrived. An object that
  keeps per-block state of its own adds to it with ``_DO_RESET`` and
  ``RESET()``. The macro already contains the opening brace and the call to
  the base, so the body is written ``RESET() // {`` and ends with a plain
  ``}``.
- A signal object with no signal cord into it is a **start point**, and the
  patcher calls its ``Calculate()`` directly. Any other signal object
  computes when every cord into its signal inlets has delivered. Either way
  it runs once per block, on the audio thread, and it must send a buffer on
  every signal outlet.
- ``REG_BUFFER_IN(f)`` registers a handler instead, called with the buffer
  (or the sum) as it arrives. ``~dac`` uses it to keep its channel
  pointers; new objects should read ``Signal()``.
- A number that arrives with ``T_GUI`` on a signal object's hot inlet only
  stores. It does not compute a block early. The next block uses it.
- ``frequency`` is an ``aFlt`` (an atomic float), because a control thread
  writes it while the audio thread reads it.
- The output buffer belongs to the object (here, inside ``DSP::bandLimitedRandom``). It is
  allocated once, when the object is built.

Control outlets on a signal object
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A signal object that reports to the message side of a patch (a level, a
detected edge, the end of a ramp) has a control outlet (``ADD_OUT_FLOAT``,
``ADD_OUT_INT``, ``ADD_OUT_BANG``). ``CALC()`` never calls ``Send*`` on it.
A send runs the receiving handlers at once, in the middle of the block's
traversal, while other signal objects are still waiting for their inputs.
``CALC()`` **arms** the outlet instead, and the patcher sends what was armed
when the traversal is done (issue `#1037
<https://github.com/yvanvds/yse-soundengine/issues/1037>`_). ``~snapshot``
is the reference object:

.. code-block:: cpp

   CALC() {
     DSP::buffer& in = inputs[0].Signal(0.f);
     ...
     if (samplesLeft <= 0.0) {
       outputs[0].ArmFloat(sample);  // sent after the block, not now
       ...
     }
   }

The rules:

- **One message per outlet per block.** ``ArmFloat`` and ``ArmInt`` keep the
  latest value, and any number of ``ArmBang`` calls send one bang. An object
  that has to report how many things happened sends the count.
- **No sample offset.** A message does not say where in the block it
  happened. An object that needs sample accuracy (an interval between two
  edges) counts samples itself and sends the result.
- **When.** After the traversal and before the block's output is summed, on
  the audio thread, dispatched with ``T_GUI`` like the message drains at the
  top of the block. A control object downstream runs as for any message. A
  signal object downstream only stores the value and uses it next block.
- **Order.** Objects flush in storage-ID order, which is the same every time
  a patch is loaded. Within one object the outlets flush right to left. One
  object's flush is one logical message event.
- **Cost.** The patcher only visits signal objects that have a control
  outlet, and one that armed nothing costs one flag test. Arming and flushing
  allocate nothing and take no lock.
- A message handler (a bang asking for a report) is not ``CALC()``, and may
  send at once, as ``~snapshot``'s bang does.
- A test drives a standalone object by calling ``Calculate()`` and then
  ``FlushArmedOutlets(YSE::T_GUI)``, which is what the patcher does.

State that only a host draws, such as a meter's level, a scope's trace or
the number a ``~number`` box shows, is not a message. Keep it in atomics and
report it through ``GetGuiValue()`` (see `GUI objects`_ and the GUI value
protocol in ``pObject.h``). Arm an outlet only for values the patch itself
receives.

Feedback and link cords
~~~~~~~~~~~~~~~~~~~~~~~

The signal graph never has a loop: ``Connect`` refuses a signal cord that
would close one (issue `#1038
<https://github.com/yvanvds/yse-soundengine/issues/1038>`_, and
:ref:`patcher-signal-loops` for what a patch author sees). The traversal
therefore needs no loop handling of its own.

Feedback goes through objects that share a resource instead of passing
samples. ``~tapin`` and ``~tapout`` are the reference pair:

- ``ADD_OUT_LINK`` adds a **link outlet**. It reports ``BUFFER``, so a host
  draws a signal cord, but it carries no samples. It is never pushed
  (``SendBuffer`` on it does nothing) and it is not a dependency, so it
  never holds the reader back and never closes a loop.
- ``REG_LINK_IN`` lets the last inlet added take one link cord, on top of
  whatever else it takes. A link outlet connects to no other inlet.
- The reader finds the object at the other end with
  ``inputs[n].LinkedObject()`` in ``CALC()``. It reads the pinned snapshot,
  so the object it returns stays allocated for the block. Check its
  ``Type()`` before casting.

Because the reader does not wait, it may run before or after the writer in
a block, and that order is not fixed. The shared resource must give the
same result either way. ``DSP::delayLine`` does it like this: the writer
calls ``beginBlock()`` in ``ResetDSP()``, at the top of the block, and taps
read relative to that point and never closer than one block, so they only
see samples written before the block began. Requests that change the line
(``clear``, a new length) are applied in the same ``ResetDSP()``, so every
reader sees them in the same block.

**Named pairs (``~send`` / ``~receive``, #1136).** A pair matched by name
has no cord, so it needs an ordering of its own. The rule decided in #1038:
within one patcher, ``~receive`` runs after the ``~send`` objects of its
name and hears this block's signal, unless that order would close a loop.
Then, and for a ``~send`` in another patcher, it hears the previous block.
The order is decided when the graph is rebuilt, the same way for a given
patch every time, so the sound is deterministic. How it is built:

- ``BuildRenderOrder`` adds a *soft edge* from each ``~send`` to each
  ``~receive`` of its name, taken in storage-ID order. A soft edge holds the
  receive back in the compiled order like a cord, but carries nothing. One
  that would close a loop with the cords and the soft edges already taken
  is cut.
- The samples go through ``DSP::signalBus`` (``dsp/routing/signalBus.hpp``),
  not through the graph. Each sender keeps two blocks. A receiver reads a
  sender of its own patcher (the same *context*) at its latest block, which
  is this block's when the order put the sender first and the previous one
  when a cut put it after. Any other sender it reads at exactly the previous
  block, by the bus's block clock, which the engine advances between
  blocks, so two render workers can run the two patchers at once in either
  order.
- A ``set`` may arrive on the audio thread, while rebinding looks a bus up
  and the new name changes the soft edges. The object stores the name in a
  fixed slot and calls ``RequestSignalBusSync``. A background job then takes
  the patcher's lock, rebinds and rebuilds the graph.

Reading a sample buffer
~~~~~~~~~~~~~~~~~~~~~~~

The sampling objects (``~play``, ``~groove``, ``~index``, ``~wave`` and the
rest) read a ``DSP::sampleBuffer`` by name, the buffer ``~buffer`` holds
(issue `#1039 <https://github.com/yvanvds/yse-soundengine/issues/1039>`_,
design in ``docs/design/sample_buffers.md``). The buffer can be resized or
reloaded from another thread at any moment; a ``DSP::sampleBufferReader``
makes that safe without a lock:

.. code-block:: cpp

   // header
   DSP::sampleBufferReader reader;
   std::string bufferName;

   // PARM_PARSE: control thread. Registering the parse callback makes a
   // name change rebuild the object, so a running block never sees a rebind.
   PARM_PARSE() {
     reader.bind(SharedNames().acquireBuffer(bufferName));
   }

   CALC() {
     DSP::sampleView view = reader.pin();  // once per block
     if (view.empty()) { /* send silence */ }
     const Flt* left = view.channel(0);
     Flt speed = view.sampleRate() / static_cast<Flt>(SAMPLERATE);
     ...
   }  // the view goes here, and with it the claim on the samples

The rules:

- **Pin once per block, at the top of** ``CALC()``. The view shows one
  version of the buffer for the whole block; the next block's ``pin`` sees
  any change. Never keep a view past the end of ``CALC()``: while it exists
  the storage it shows cannot be freed.
- **One reader per object.** A reader is a single claim, so it is pinned
  from one thread at a time.
- In an offline render ``pin()`` waits until the sounds that come before this one
  are done, so that the block has the same samples in every render (issue `#1686
  <https://github.com/yvanvds/yse-soundengine/issues/1686>`_). So hold no guard that
  another patcher may need when you call it. On a device it never waits.
- ``acquire`` creates an empty buffer when the name is not held yet, so the
  object works before its ``~buffer`` exists and plays silence until it is
  filled. Names are process-wide, not scoped to the patcher.
- Name buffers, buffer sets and cue lists through ``SharedNames()``, never
  through ``DSP::sampleBufferRegistry``, ``sampleBufferSet::acquire`` or
  ``fileStreamCues::acquire``: those are the host's, and what they return
  keeps the name taken after the patcher gave it up (issue `#1459
  <https://github.com/yvanvds/yse-soundengine/issues/1459>`_).
- ``view.sampleRate()`` is the rate the samples are at; play at
  ``view.sampleRate() / SAMPLERATE``. Cache neither across blocks.
- The DSP class takes the view (or the reader) per block, not the buffer,
  so it stays a one-thread class. It never edits the buffer: edits allocate.
  To write samples, see `Writing a sample buffer`_.
- A control object that only reports on a buffer, such as ``~info``
  (issue `#1138 <https://github.com/yvanvds/yse-soundengine/issues/1138>`_),
  needs no reader. ``DSP::sampleBuffer::info()`` returns the shape, the rate
  and the last file's path, channels, loops and instrument data in one
  consistent ``DSP::sampleBufferInfo``, but it locks and copies, so call it
  in a ``fileScheduler`` task (``RequestTask``), never in a message handler.
  The task looks the buffer up by name with ``findBuffer`` of the object's
  ``SharedNames()``, whose address goes into the record, and writes the answer
  into that fixed record; ``DeliverFileResult`` sends it.

Writing a sample buffer
~~~~~~~~~~~~~~~~~~~~~~~

An object that writes samples at audio rate, such as ``~poke`` (issue
`#1144 <https://github.com/yvanvds/yse-soundengine/issues/1144>`_) or
``~record``, holds a ``DSP::sampleBufferWriter``. It is used like the
reader: bind it in ``PARM_PARSE``, pin it once per block at the top of
``CALC()``, and write through the ``DSP::sampleWriteView`` it returns:

.. code-block:: cpp

   CALC() {
     DSP::sampleWriteView view = writer.pin();
     if (view.empty()) return;
     view.write(channel, position, block.getPtr(), block.getLength());
   }

- Writes go into the buffer in place: no copy, no lock, no allocation. Every
  reader of the buffer sees them at once, and they keep its shape (a write
  outside it is dropped).
- Every access is a relaxed atomic one, so a reader on another render
  thread may read the same samples meanwhile. Read with ``at`` and
  ``linear``; a plain loop over ``sampleView::channel()`` is only safe from
  the writer's own thread.
- A ``~buffer`` edit made while the object writes wins: what was written
  into the old samples after the edit copied them is lost, and the next
  block writes the edited buffer.
- One writer is one claim. An object that also writes from a message, which
  may arrive on any thread, gives the message path a second writer behind
  an ``exchange(true)`` guard, as ``~poke`` does for its list.
- Loop points in milliseconds become frames through
  ``DSP::sampleRegion::fromMs`` (``dsp/sampling/sampleRegion.hpp``), once
  per block from the pinned view's rate and length, with an end of 0 for the
  buffer's end. ``phase(frame)`` gives the 0-1 sync signal. ``~record``
  (``DSP::bufferRecorder``) is the reference; a player that loops a region
  uses the same helper.
- An interpolating player reads with ``sampleView::cubic``, the 4-point
  kernel of ``interpolate4`` with positions held inside the buffer, and
  crossfades a loop across its jump with ``DSP::loopCrossfade``
  (``dsp/sampling/loopCrossfade.hpp``, Max's ``loopinterp`` and
  ``interptime``). ``~play`` (``DSP::bufferPlayer``, issue
  `#1140 <https://github.com/yvanvds/yse-soundengine/issues/1140>`_) is the
  reference; its done bang is an armed outlet. The output channels and the
  read that mixes buffer channels into them (with the crossfade) are
  ``DSP::playerOutputs`` (``dsp/sampling/playerOutputs.hpp``), shared by
  ``~play`` and ``~groove`` (``DSP::groovePlayer``, issue
  `#1141 <https://github.com/yvanvds/yse-soundengine/issues/1141>`_, the
  reference for a speed-driven player with loop points and a sync outlet).
  ``~phasegroove`` (issue
  `#1142 <https://github.com/yvanvds/yse-soundengine/issues/1142>`_) is that
  same class driven by a phase, through ``groovePlayer::phase``.

Switching buffers with ``set``
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Binding a reader or a writer locks and allocates, and a ``set <name>``
message may arrive on the audio thread, so a sampling object never binds in
a message handler. It holds its reader or writer in a
``PATCHER::bufferBinding`` (``patcher/sampling/bufferBinding.h``, issue
`#1256 <https://github.com/yvanvds/yse-soundengine/issues/1256>`_), which
binds in a ``fileScheduler`` task and hands the result over through a
one-slot mailbox:

.. code-block:: cpp

   // header
   bufferBinding<DSP::sampleBufferReader> binding;  // or a writer

   void SetParent(pObject* p) override {
     pObject::SetParent(p);
     EnableFileIO();  // the scheduler the task goes through
   }
   PARM_PARSE() { binding.Bind(*this, bufferName); }
   MESSAGES() {
     if (binding.HandleSet(*this, message)) return;
     ...
   }
   CALC() {
     binding.Take(*this);  // a waiting rebind, at the top of the block
     DSP::sampleView view = binding.Current().pin();
     ...
   }

- ``Take`` and ``Current`` belong to one thread at a time, the one that
  pins. An object whose message handlers read too (``~peek``) takes under
  its ``exchange(true)`` guard; one whose message path holds a second claim
  (``~poke``'s list) bundles both in one struct with a ``bind`` that binds
  each, and ``CALC()`` takes only when it wins the guard.
- The binding let go is freed by a further task, never on the audio
  thread. The swap needs the patcher to render, since the scheduler hands
  its slots back there.
- A ``set`` is not saved: ``DumpJSON`` writes the name argument. Say so in
  the object's notes.

Porting an MSP object
---------------------

The MSP port (issue `#1034
<https://github.com/yvanvds/yse-soundengine/issues/1034>`_) builds every
object in two layers, decided in `#1035
<https://github.com/yvanvds/yse-soundengine/issues/1035>`_:

- A public ``YSE::DSP`` class does all the signal processing. It works from
  C++ without a patcher.
- A thin ``~`` object maps inlets, outlets and parameters onto that class,
  the way ``~vcf`` wraps ``DSP::vcf``. The wrapper contains no sample math.

Each object issue under #1034 lists the MSP surface to cover (arguments,
messages, attributes). Map every item onto a setter of the DSP class and an
inlet, message or parameter of the wrapper, or say in the PR why it is
dropped. Signal inlets follow `Signal objects`_: unconnected ones read as
the wrapper's float, several cords are summed, and a connected signal wins.
Control outlets follow `Control outlets on a signal object`_: armed in
``CALC()``, sent after the block, and GUI-only state (meters, scopes) goes
through ``GetGuiValue()`` rather than an outlet.

The C API exposes the DSP classes as ``YseDspProcessor`` handles, one header
per category (``yse_dsp_filters.h``, ``yse_dsp_sampling.h`` …; see "Signal
processors" in :doc:`/api/c_api`). The ``~`` object itself needs no C API
change, but a new public DSP class has no C wrapper until one is added to the
header of its category, the way #1296 to #1305 wrapped the existing classes.
Add it in the same PR, or file an issue for it.

Where the files go
~~~~~~~~~~~~~~~~~~

.. list-table::
   :header-rows: 1
   :widths: 44 56

   * - File
     - Rule
   * - ``YseEngine/dsp/<topic>/<class>.hpp`` and ``.cpp``
     - One pair per class, or per small family that shares code (the
       comparison operators). ``<topic>`` is one of ``operators``,
       ``generators``, ``filters``, ``delay``, ``dynamics``, ``sampling``,
       ``spectral``, ``analysis``, ``routing``. The existing flat files in
       ``dsp/`` stay where they are.
   * - ``YseEngine/yse.hpp``
     - An ``#include`` of every new public header, so ``#include "yse.hpp"``
       is all a C++ user needs.
   * - ``YseEngine/CMakeLists.txt``
     - The DSP ``.cpp`` in ``YSE_SRCS`` only. The wrapper ``.cpp`` goes in
       both lists, as for any patcher object.
   * - ``YseEngine/patcher/<folder>/d<Name>.h`` and ``.cpp``
     - The wrapper. Operators go in ``math``, generators in
       ``generatorObjects``, filters in ``filters``. The other topics get a
       folder of their own with the topic's name (``patcher/analysis/``).

What the DSP class looks like
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Follow the existing classes in ``dsp/oscillators.hpp`` and
``dsp/filters.hpp``:

- **Names.** The class is a lowerCamel noun for what it is
  (``DSP::phasor``, ``DSP::stateVariableFilter``), not the MSP name. It is
  declared ``class API`` in ``namespace YSE::DSP`` and documented in its
  header with Doxygen comments.
- **Per block.** ``buffer& operator()(buffer& in)`` processes one block and
  returns a reference to an output buffer the class owns. The reference
  stays valid until the next call.
- **Modulated parameters.** A parameter that MSP accepts as a signal gets a
  scalar and a buffer overload, as ``saw(Flt)`` and ``saw(buffer&)`` do. A
  parameter that is only ever a number gets a plain setter.
- **Per sample.** Where the algorithm is naturally per sample (filters,
  envelope followers), add ``Flt process(Flt)`` as well, and build
  ``operator()`` on it.
- **More than one output.** ``operator()`` returns the first output. The
  others are named accessors returning ``buffer&`` (``peak()``,
  ``index()``), filled by the same call.
- **One thread.** The class is not thread-safe and holds plain ``Flt``
  members. The wrapper owns the ``aFlt`` atomics that the control thread
  writes, and passes their values into the class at the start of
  ``CALC()``.

Parameters and smoothing
~~~~~~~~~~~~~~~~~~~~~~~~

There is no smoothing by default: a patch that needs clean modulation feeds
a signal into the inlet, or uses ``~line``. A class whose parameter would
click or zipper when it jumps (a gain, a cutoff) smooths it itself, with
``onePoleCoef`` and ``onePoleSmooth`` from ``dsp/smoother.hpp``, and says
so in its header. Compute the coefficient at block rate, never per sample.
The wrapper never smooths.

Sample rate
~~~~~~~~~~~

Never derive state once from ``SAMPLERATE`` in the constructor. The engine
can restart at another rate, and state baked at the old rate goes wrong
silently (issues #634 and #636). Instead the class remembers the rate it
built its state for, and rebuilds when the rate changes:

.. code-block:: cpp

   buffer& phasor::operator()(Flt frequency) {
     if (builtRate != SAMPLERATE) prepare();  // recompute rate-derived state
     ...
   }

That is one compare per block. ``ADSRenvelope`` already works this way. The rebuild must itself follow the rules below. Anything
that would need an allocation at the new rate (a delay line sized in
seconds) is sized in the constructor for the highest rate the class
supports, and the rebuild only changes how much of it is used.

Real-time rules
~~~~~~~~~~~~~~~

Processing never allocates, locks or blocks on I/O. In practice:

- The constructor sizes the output buffers, and any internal state, to
  ``STANDARD_BUFFERSIZE``. A delay or a sample buffer takes its maximum size
  as a constructor argument.
- A shorter block resizes the output down with ``buffer::resize``. Resizing
  within the capacity the buffer has held never allocates; a test in
  ``Tests/dsp/test_buffer.cpp`` keeps that true.
- A block is at most ``STANDARD_BUFFERSIZE`` samples, which is what the
  patcher always delivers. A C++ caller with a longer block calls the class
  once per slice of ``STANDARD_BUFFERSIZE`` samples and copies each result
  out. The class never grows its output to fit a longer input.

Frame-domain objects
~~~~~~~~~~~~~~~~~~~~

Objects that work on spectral frames (``~framedelta``, ``~frameaccum``,
``~frameaverage``, ``~frame``, ``~framesnap`` ...) run inside a ``~pfft``.
A ``~pfft`` renders its contents once per frame, as passes of at most
``STANDARD_BUFFERSIZE`` bins in bin order (see :doc:`subpatchers`), so such
an object gets ordinary signal blocks and nothing in the real-time rules
above changes. What it needs besides is to know which bins a block holds:

- The DSP class works on a ``DSP::stftFrame``, a run of bins: ``real[i]``
  and ``imaginary[i]`` are bin ``firstBin + i``, ``count`` of them, of a
  frame of ``bins`` bins (``dsp/spectral/stft.hpp``). Per-bin state (the
  previous frame, a running sum) is indexed with ``firstBin + i``. The same
  class then runs on the whole frame a ``DSP::stft`` callback gets
  (``firstBin`` 0, ``count`` = ``bins``) and on a ``~pfft`` pass.
- The wrapper reads ``PATCHER::CurrentSpectralPass()``
  (``patcher/spectral/spectralPass.h``) in ``CALC()``. Inside a ``~pfft``
  pass it describes the pass (FFT size, frame size, hop, first bin, count,
  pass and frame number), and ``Frame(real, imaginary)`` turns it into the
  ``stftFrame`` over the pass's buffers. Outside a ``~pfft`` it is null;
  the object then decides what a frame is (MSP treats the signal vector as
  the frame).
- Per-bin state is sized when the object is built, from an argument (the
  largest frame it serves), never on the audio thread. A pass with bins
  past the capacity is ignored by the class.

An object whose output bin needs an input bin of a later pass (a centred
smoothing, a bin shift or pitch shift downwards) cannot work pass by pass. It
is *frame-wide* instead (issue #1280), as ``~framesmooth``, ``~gizmo`` and ``~fbinshift`` are:

- It answers ``SpectralFrameWide()`` true (a ``pObject`` virtual, false by
  default). The ``~pfft`` then cuts its subpatch into stages (see
  :doc:`subpatchers`) and runs the object twice per pass: a *consume* step in
  its own stage and an *emit* step in the next, told apart by
  ``CurrentSpectralPass()->emitting``.
- It keeps a ``PATCHER::spectralFrameStore``
  (``patcher/spectral/spectralFrameStore.h``), sized from an argument when
  the object is built. On a consume step it calls ``consume(*pass, channel,
  buffer)`` for each signal input and sends nothing. On an emit step,
  ``if (store.due())`` (the first emit of the frame) it runs its DSP class
  once on the whole frame, ``frame(*pass, ...)`` over ``input(c)`` into
  ``output(c)``, and then sends ``slice(*pass, c)`` on each signal outlet.
- The DSP class works on whole frames (``firstBin`` 0, ``count`` = the
  frame's bins, up to the capacity), as a ``DSP::stft`` callback hands them.

Patcher names
~~~~~~~~~~~~~

- The type name is ``~`` plus the MSP name without its trailing ``~``:
  ``phasor~`` becomes ``~phasor``. Operators follow ``~+``: ``~!-``,
  ``~==``.
- Names that already exist keep their name. ``~saw``, ``~line``, ``~dac``,
  ``~adc``, ``~+``, ``~-``, ``~*`` and ``~/`` were brought in line with MSP
  behaviour under their old names. ``~noise`` and ``~clip`` keep their
  behaviour. ``~sine``, ``~lp``, ``~hp``, ``~bp`` and ``~vcf`` keep their
  Pd-style behaviour, next to the new ``~cycle``, ``~onepole`` and
  ``~reson``.
- MSP aliases (``s~``, ``r~``) are not registered. Each object has one name.
- The class, constant and files follow `Names`_: ``dPhasor``,
  ``YSE::OBJ::D_PHASOR``, ``dPhasor.h``.

Categories
~~~~~~~~~~

Use the closest of: ``OSC`` (generators), ``FILTER``, ``MATH`` (operators
and conversions), ``DELAY`` (delay lines, taps, combs), ``DYNAMICS``
(compressors, limiters, gates, envelope followers), ``SAMPLING`` (recording
into and playing back from buffers), ``SPECTRAL`` (FFT and
frequency-domain work), ``ANALYSIS`` (levels, pitch, zero crossings,
snapshots), ``IO`` and ``ROUTING``. Each has a notes file in
``documentation/source/_data/patcher_notes/``.

Tests
~~~~~

Two test files per port:

- ``Tests/dsp/test_<class>.cpp``, in ``TEST_SUITE("dsp")``, tests the class
  without a patcher against reference output: an impulse response, a known
  sine, or values in closed form. It also changes ``SAMPLERATE`` after
  construction (restore it with a guard, as
  ``test_lfo_rate_robustness.cpp`` does) and checks that the class follows,
  and runs blocks inside a ``TestHelpers::ProbeScope`` to check that
  nothing allocates.
- ``Tests/patcher/test_patcher_<name>.cpp`` tests the wrapper as any object
  (see `The object's own test file`_), through ``Tests/patcher/sinks.hpp``.
  It only needs to show that the pins and parameters reach the class; the
  sample math is already covered.

Both files go in both lists in ``Tests/CMakeLists.txt``.

Optional hooks
--------------

``pObject`` has more virtual functions. The defaults do nothing, so an object
overrides only the ones it needs. Each one is documented in full in
``pObject.h``.

.. list-table::
   :header-rows: 1
   :widths: 30 32 38

   * - Override
     - Called
     - Used by
   * - ``DumpState`` / ``RestoreState``
     - On save and load, on the control thread
     - Objects whose contents are worth saving: ``.coll``, ``.table``,
       ``.funbuff``, ``.dict``, ``.array`` (see :doc:`file_format`)
   * - ``Loadbang``
     - Once, after ``ParseJSON`` has published the whole loaded patch
     - ``.loadbang``, ``.loadmess``, ``.param``
   * - ``Teardown``
     - Once, before the object is deleted or the patcher cleared, while every
       cord still exists
     - ``.makenote``, ``.midiflush``, ``.poly``, ``.sustain``, ``.metro``
   * - ``WantsBlockPoll`` (return ``true``)
     - ``Calculate()`` once per block, before the render
     - The MIDI input objects, whose input arrives on another thread
   * - ``WantsIdlePoll`` (return ``true``), ``HasResult``, ``FinishResult``
     - ``Calculate()`` also while nothing renders the patcher, on the next
       ``System::update()`` or before the next message, when ``HasResult()``
       says there is something for it
     - Pollers that wait for the background pool: ``.array.deserialize``,
       ``.dict.deserialize``
   * - ``SetParent``
     - When the object joins a patcher
     - File objects call ``EnableFileIO()`` here, or ``EnableLargeFileIO()``
       when they read or write a file with ``RequestRead`` or ``RequestWrite``
   * - ``DeliverDeferred`` / ``DeliverFileResult``
     - When a message the object scheduled, or a file it asked for, is ready
     - ``.delay``, ``.pipe``, ``.coll``, ``.textfile``
   * - ``OnPatcherRenamed``
     - After the patcher's name changes
     - Objects that address a shared store by a name scoped to the patcher,
       such as the ``.array`` family (see :doc:`data`)

Saving state
~~~~~~~~~~~~

``DumpState`` writes whatever the object holds beyond its arguments into the
object's ``state`` record, and ``RestoreState`` reads it back into a new
object before the audio thread can see it. Write nothing when there is
nothing to save, so an unused object saves as it always did.

A message may be running on another thread while the patch is saved. So
``DumpState`` takes the object's guard through ``saveGuard``, which waits a
short, bounded time for the message to finish. If the guard is still taken,
return ``false``: the patcher then retries the whole save instead of writing
a file with this object's contents missing. ``.funbuff``:

.. code-block:: cpp

   bool gFunbuff::DumpState(nlohmann::json::value_type& json) {
     const saveGuard guard(busy);
     if (!guard.Held()) return false;

     if (!embed) return true;

     json["embed"] = true;
     for (std::size_t i = 0; i < count; i++) {
       nlohmann::json pair;
       pair["x"] = pairs[i].x;
       pair["y"] = pairs[i].y;
       json["pairs"].push_back(pair);
     }
     return true;
   }

Then add the object's ``state`` format to the table in :doc:`file_format`.

Load and teardown
~~~~~~~~~~~~~~~~~

``Loadbang`` and ``Teardown`` both run on the control thread, outside the
patcher's lock, with ``T_GUI``. Send from your outlets there as from any
handler. ``.loadbang``'s is one line of work:

.. code-block:: cpp

   void gLoadbang::Loadbang(YSE::THREAD thread) {
     fired.fetch_add(1, std::memory_order_relaxed);
     outputs[0].SendBang(thread);
   }

``Loadbang`` only runs after a load. An object created with ``CreateObject``
never gets one.

In a synth voice
~~~~~~~~~~~~~~~~

A ``YSE::synth`` can play copies of a patch as its voices (:doc:`synth_voice`).
A copy is a patcher like any other, so most objects need nothing for it. An
object that reaches outside the patch asks ``InVoiceCopy()`` first. It is set
before ``SetParams`` and ``SetParent``.

- A device port, or a file that all voices would write: do nothing.
  Override ``IdleInVoiceCopy()`` if the object as a whole does nothing, so the
  log can name it, and call ``ReportRefusedWrite()`` for a dropped message.
  Writes through ``FileIO()`` are refused there already.
- Something the constructor took, such as a timer: override
  ``EnterVoiceCopy()``, call the base, and give it back.
- What the host sends to the patcher is sent to each copy after it, by the same
  calls. An object needs nothing for that.
- Content the patcher shares by name with its voices, as ``~buffer`` does: only
  attach to it, and return it from ``SharedContent()``.
- A store with a name, as ``.array`` has: ask ``LeavesToSource(store)`` before a
  message changes it. When that is true the patcher or another voice makes the
  change, and the object only sends on what it can know.
- Values that go out on the named bus, as from ``.s``: ask the patcher's
  ``SendsOnBus()`` first, and override ``LoadSends()`` and ``ShareLoadSends()``.
  What the patch sends for a message or when it is loaded then goes out once, and
  not once per voice. Publish with the patcher's ``BusOrigin()``, or with its
  ``GlobalOrigin()`` what only goes out on the bus, as from ``.s <name> 1``.

GUI objects
-----------

A control that a host draws exposes its state through the GUI value protocol.
:doc:`gui` describes it from the host's side. On the object's side there are
three macros:

``_HAS_GUI``
   Declares ``GetGuiValue()``, which you define with ``GUI_VALUE()``. The
   host can read the value but not write it back.
``_HAS_GUI_SETTABLE``
   The same, plus the promise that inlet 0 accepts, as a list, the exact
   string ``GetGuiValue()`` returns, and ``set 0 <value>``. ``.dial``,
   ``.slider`` and ``.i`` use it.
``_HAS_GUI_CELLS``
   For a control with several cells (``.multislider``, ``.matrixctrl``).
   Adds ``GetGuiValueCount()`` and ``GetGuiValueAt()`` (``GUI_VALUE_COUNT()``,
   ``GUI_VALUE_AT()``), and the same promise with ``set <index> <value>``.

The host polls these on its own thread while the audio thread runs your
handlers. Every field they read must be atomic, a read that also clears must
be one ``exchange``, and ``GetGuiValueAt`` must range-check. The full
contract is the "GUI value protocol" comment in ``pObject.h``. Read it before
you write a GUI object. A settable object is what ``.preset`` can store and
recall.

Registering
-----------

Three edits make the type exist.

1. **The constant**, in ``pObjectList.hpp``, next to its family:

   .. code-block:: cpp

      DEFOBJ(G_SWAP, ".swap");

2. **The registry entry**, in ``pRegistry.cpp``. Include the header with the
   others, and add one line in the constructor:

   .. code-block:: cpp

      #include "math/gSwap.h"

   .. code-block:: cpp

      Add(OBJ::G_SWAP, gSwap::Create);

   An object that opens a MIDI device port goes inside the
   ``#if YSE_ENABLE_MIDI_DEVICE`` block and uses ``AddMidiDevice`` instead.
   The metadata then marks it ``requires_midi_device``. An object that only
   formats or parses MIDI bytes uses ``Add``, outside the guard, so it exists
   on every platform.

3. **The two CMake lists** in ``YseEngine/CMakeLists.txt`` (see
   `The files you touch`_).

The registry key and the second argument of ``PATCHER_CLASS`` must be the
same string. ``Type()`` is what ``DumpJSON`` writes and ``ParseJSON`` looks
up, so if they differ the object saves as one type and loads as another. Use
the ``OBJ::`` constant in both places and they cannot differ.

The C API
---------

There is nothing to add. The C API creates objects by type name
(``yse_patcher_create_object(p, ".swap", "5")``) and enumerates the registry
for its metadata calls (``yse_patcher_get_type_count``,
``yse_patcher_get_inlet_info``, ``yse_patcher_get_metadata_json`` and the
rest; see :doc:`c_api`). Your object appears there as soon as it is
registered, with the documentation from its constructor.

Only a new **category** needs C API work. A new ``pCategory`` value goes
before ``COUNT_`` and needs a mirror in ``YsePCategory`` (``yse_enums.h``,
with the next number), a ``YSE_ASSERT_ENUM`` line in ``yse_enums_check.cpp``,
both switches in ``c_api/yse_patcher.cpp``, a name in
``tools/dump_patcher_metadata``, the name table in
``Tests/patcher/test_c_api_metadata.cpp``, an entry in
``_PATCHER_CATEGORIES`` in ``documentation/source/conf.py`` and a notes file.
Adding a category is a change of its own, not part of adding an object.

Tests
-----

Two kinds of test apply to a new object: the registry-wide tests, which
check every registered object without knowing about yours, and the object's
own test file.

What the registry-wide tests catch
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. list-table::
   :header-rows: 1
   :widths: 38 62

   * - Test
     - Fails when
   * - ``test_doc_coverage.cpp``: "every registered object documents itself"
     - The description is empty, the category is unset, a pin created by the
       constructor has no ``INLET_DOC`` / ``OUTLET_DOC`` label or text, or a
       ``PARAM_DOC`` has an empty name or text.
   * - ``test_doc_coverage.cpp``: "one PARAM_DOC per ADD_PARAM"
     - The object registers a different number of parameters with
       ``ADD_PARAM`` than it documents with ``PARAM_DOC``. The failure lists
       every such object with both counts.
   * - ``test_doc_coverage.cpp``: "a parameter that takes the rest of the
       words says so"
     - The last ``ADD_PARAM`` is a list, documented with ``PARAM_DOC``, and
       the object is not in ``oneWordLists``; or ``PARAM_DOC_REST`` is on a
       parameter that is not a last list.
   * - ``test_doc_coverage.cpp``: "no registered object falls back to
       GENERIC"
     - The category is ``GENERIC``.
   * - ``test_doc_coverage.cpp``: "every ~ object names the DSP classes it
       runs"
     - A ``~`` object has no ``ADD_DSP_CLASS`` and is not on the test's list
       of graph objects, or a class name does not start with ``YSE::DSP::``.
   * - ``test_doc_coverage.cpp``: "every registered object reports its own
       name"
     - ``Type()`` differs from the registry key.
   * - ``test_c_api_metadata.cpp``: "bulk JSON matches dump_patcher_meta
       snapshot per-object"
     - ``patcher_objects.json`` was not regenerated, or was regenerated before
       the object's last documentation or pin change. A newly registered
       object that is missing from the snapshot fails here too.
   * - ``test_c_api_metadata.cpp``: the other cases
     - The C API's view of the registry disagrees with the engine's. These
       pass for any correctly registered object.

These tests only see objects that are registered, and the build only sees
files that are in the CMake lists. So forgetting the registry line or the
CMake entry does not fail them: it fails your own test file, which cannot
create the object or link.

The object's own test file
~~~~~~~~~~~~~~~~~~~~~~~~~~

Name it ``Tests/patcher/test_patcher_<name>.cpp``, and put every case in
``TEST_SUITE("patcher")`` with the object's name and issue number in its
title (``"swap: a bang is a replay, not an exchange of the slots (#476)"``).
The file needs no audio device. ``test_patcher_swap.cpp`` is a good model. It
covers, in order:

- **Registry and shape**: the object can be created through a patcher by its
  type name, is in ``AllNames()``, and has the pins and outlet types it
  should.
- **Behaviour**: every message on every inlet, the arguments (including
  ``SetParams("")`` and a bad or surplus argument), and the edge cases. Most
  cases build the object directly, without a patcher, and wire its outlets to
  the sink objects in ``Tests/patcher/sinks.hpp`` (``OrderSink`` records
  which outlet fired in which order, ``MultiSink`` records the type that
  arrived). Deliver messages with ``GetInlet(n)->SetInt(v, YSE::T_GUI)`` and
  the other setters.
- **Ordering**: right-to-left outlet order, and state copied before the first
  send.
- **Round trip**: build it in a patcher, ``DumpJSON``, ``ParseJSON`` into a
  second patcher, and check it behaves the same. Include ``state`` if the
  object has any.
- **Documentation**: the category, the pin labels and the parameter names,
  which a binding generator keys on.
- **Real-time safety**: drive the message paths with ``YSE::T_DSP`` inside a
  ``TestHelpers::ProbeScope`` (``Tests/support/alloc_probe.hpp``) and check
  that ``TestHelpers::g_alloc_count.load() == 0``. The probe counts only the
  thread that opened it, so drive the object on that thread. Read the notes
  in that header on what it can see on each platform before relying on it.
- **In a real patch**: at least one case that uses the object the way a patch
  would, through ``YSE::patcher``, ``CreateObject`` and ``Connect``.

An object with a GUI value also belongs in
``test_patcher_gui_protocol.cpp``. An object that two threads can reach at
once belongs in ``test_patcher_object_races.cpp``, which the sanitizer
builds also run (``python yse.py test --sanitizer asan`` or ``tsan``).

While you work on the object, run only its cases:

.. code-block:: console

   python yse.py test                                  # configure and build (also runs ctest)
   build-tests/bin/yse_tests --test-case="swap: *"     # then just this object's cases
   build-tests/bin/yse_tests --test-case="doc coverage*,registry:*,c-api metadata*"

Regenerate the snapshot
-----------------------

``documentation/source/_data/patcher_objects.json`` holds the metadata of
every registered object. The object reference pages are generated from it,
and the parity test compares it with the live registry. After every change to
an object's pins or documentation, regenerate it and commit the result:

.. code-block:: console

   python yse.py dump-patcher-meta

This builds the ``dump_patcher_meta`` tool in its own ``build-tools/``
directory (it needs Ninja) and writes the file. The output is sorted, so an
unchanged engine gives an identical file and the diff shows only your object.
Generate it on Windows, where every object is registered. Builds without the
MIDI device backend (macOS, Android) register fewer objects.

Before you commit
-----------------

- ``python yse.py format`` and ``python yse.py analyze <your files>``, and
  clear new findings (see ``CLAUDE.md``).
- Your test file and the registry-wide tests pass.
- ``patcher_objects.json`` is regenerated.
- The object counts at the top of :doc:`index` are updated.
- If the object saves state, its format is in :doc:`file_format`.
- The object is documented by its ``ADD_DESCRIPTION`` / ``PARAM_DOC``
  metadata. ``PROJECT_OVERVIEW.md`` no longer lists objects one by one.

Checklist
---------

- [ ] ``gX.h`` / ``gX.cpp`` in the right family folder, with
  ``PATCHER_CLASS(gX, YSE::OBJ::G_X)`` and ``#define className gX``.
- [ ] Every pin added in the constructor, every inlet with its handlers, and
  every pin with an ``INLET_DOC`` or ``OUTLET_DOC``.
- [ ] ``ADD_DESCRIPTION`` (a summary of at most 300 characters),
  ``ADD_CATEGORY`` (not ``GENERIC``), and one ``PARAM_DOC`` per
  ``ADD_PARAM`` in the same order (``PARAM_DOC_REST`` for a last list that
  takes the rest of the words). Anything longer goes in the category's
  notes file. No mention of Max.
- [ ] No allocation, lock, I/O or log line in any handler or ``Calculate()``.
- [ ] ``DEFOBJ`` in ``pObjectList.hpp``, ``#include`` and ``Add`` in
  ``pRegistry.cpp``.
- [ ] The ``.cpp`` in both lists in ``YseEngine/CMakeLists.txt``.
- [ ] ``test_patcher_x.cpp`` in both lists in ``Tests/CMakeLists.txt``.
- [ ] ``python yse.py dump-patcher-meta`` run and the JSON committed.
- [ ] For an MSP port: the DSP class and its test as well, following
  `Porting an MSP object`_.
