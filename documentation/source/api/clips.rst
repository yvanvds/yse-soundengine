Clocks and clips
================

A **domain clock** is a named beat clock owned by the engine. You create and
steer it through ``YSE::System()``: ``createClock``, ``destroyClock``,
``clockExists``, ``setTempo``, ``beatPosition`` and ``currentTempo`` (see
:doc:`core`). A **clip** plays a looping list of beat-timed notes against one
of those clocks, into synths or MIDI output ports.

Event times and loop passes count from the clip's **origin** on the clock:

- ``play()`` starts at once and puts the origin at the clock's beat 0. Clips
  with the same loop length stay in phase, and a clip without a loop plays
  nothing on a clock that is already past its events.
- ``playAt(beat)`` starts when the clock reaches ``beat`` and puts the origin
  there, so the clip plays from its own beat 0. ``beat`` need not be a multiple
  of the loop length. If the clock is already past it, the clip joins in phase
  and skips the events it missed.

``stopAt(beat)`` ends the clip on a beat: nothing starts at or after it, and
sounding notes are released there. ``cancelPlayAt()`` and ``cancelStopAt()``
drop a pending start or stop, and ``stop()`` drops both.

:doc:`/tutorials/15_clocks_and_clips` walks through both, and
:doc:`/patcher/time` shows how a patch uses the same clocks. The C API
equivalents are in :doc:`c_api` (``yse_clip.h`` and the clock functions in
``yse_system.h``).

.. doxygenfile:: clip/clip.hpp
   :project: libYSE
