File input and output
=====================

Several patcher objects can load their contents from a file and save them to
one: ``.coll``, ``.textfile``, ``.qlist``, ``.mtr``, ``.seq``, and the
dictionary pair ``.dict.serialize`` / ``.dict.deserialize``. They all use one
mechanism, so they all behave the same way: a ``read`` or ``write`` never
touches the disk inside the message. It is a request, and the result arrives
a block or more later.

This page explains that model, its limits and its failure behaviour, and then
lists what each object reads and writes. The stores themselves are described
in :doc:`data`.

Why file access is asynchronous
-------------------------------

A message handler runs on whichever thread delivered the message. Inside a
patch that is usually the audio thread (see :doc:`messages`). Opening a file
there would block the audio callback and cause a dropout. A ``read`` that
arrives on another thread this time may arrive on the audio thread the next
time. So every file-capable object treats every ``read`` and ``write`` as if
it were on the audio thread, and hands the disk work to a background thread.

How a request travels
---------------------

1. **The request.** ``read notes.txt`` claims one of the patcher's file slots
   and copies the path into it. For ``write``, the object first builds the
   file's text and copies it into the slot too, so the object may change or
   even be deleted afterwards. Claiming a slot does not wait, lock or
   allocate, so this is safe on any thread.
2. **The disk work.** The engine's background thread pool (the one that also
   loads sound files) reads or writes the file.
3. **The delivery.** At the start of the next block the patcher renders,
   after the deferred messages that are due (see :doc:`time`), each finished
   request is handed back to the object that asked. A read replaces the
   object's contents and then bangs its *file* outlet. Everything this
   triggers counts as one new logical event, as if the file had been the
   stimulus (see :doc:`messages`).

Some consequences:

- **Nothing arrives inside the message.** A ``read`` followed at once by a
  ``bang`` does not play the file just read: the ``bang`` reaches the old
  contents. Wire the object's *file* outlet to whatever should happen next.
  ``.mtr`` and ``.seq`` have a *file* outlet for exactly this reason.
- **Results do not arrive by themselves while nothing renders.** A patcher
  that is not attached to a sound or an insert (see :doc:`index`) keeps its
  finished requests until it renders, or until the next ``PassData``,
  ``PassBang`` or ``SetParams`` from the host.
- **Deleting the object cancels the delivery.** If the requesting object is
  deleted or replaced by an edit before the result arrives, the result is
  dropped. The background work itself cannot be cancelled, so a ``write``
  still reaches the disk.
- **The file outlet is always the last outlet.** It was added to objects that
  already existed, so it comes after all their other outlets. This keeps the
  cords of older saved patches in place.

Limits
------

The file slots belong to the patcher and are shared by all its objects. The
patcher allocates the space for the files (about half a megabyte) the first time
an object that reads or writes a file through them joins it, such as ``.coll``
or ``~seq``, and for ``~polybuffer``. An object that only plays or fills a
``~buffer`` does not need that space.

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Limit
     - Value
   * - Requests in progress at once, per patcher
     - 4
   * - Longest path
     - 511 characters
   * - Largest file that can be read or written
     - 128 KiB (131072 bytes)

A slot is busy from the request until the next audio block hands its result
to the object, so it stays taken after the work itself has finished.

A request is **refused** when all four slots are busy, when the path is
empty or too long, or when the text to write is larger than 128 KiB. A
refused request does nothing at all, and
``patcher::FileRequestsDropped`` / ``yse_patcher_file_requests_dropped``
counts it. The sampling objects that take a message box full of file work,
``~buffer``, ``~polybuffer``, ``~waveform``, ``~sfplay``, ``~sflist`` and
``~playlist``, are the exception to the first rule: a message that finds
every slot busy waits in the object, up to 64 of them, and is sent at a
later block in the order it came. Only a message past those 64 is dropped.
Any other object's request that finds every slot busy is dropped at once.
Either way the log names the object and the message, one line per object
until the host next reads the log. A file larger than 128 KiB is refused
whole on reading. It is never cut short, because half a collection is a
different collection. ``.coll`` at its full size of 256 entries writes less
than 100 KiB, so this limit is only reached by files written elsewhere.

When a file does fit, the object's own capacity still applies (see
:ref:`data-limits`). Records past it are dropped, and a record that is too
long is skipped, but the rest of the file loads.

Where paths point
-----------------

- An **absolute** path is used as given for reading. Without a path
  resolver, a ``write`` to one is refused (see :ref:`files-trust`).
- A **relative** path is relative to the process's current working
  directory, not to the location of the patch file. Without a path
  resolver, a ``write`` must stay inside that directory.
- When the host has installed a **custom file reader** with ``YSE::IO()``
  (for example to read from packed assets), reads go through it and the path
  is passed to it unchanged. That layer can only read, so every ``write``
  fails while it is active.
- When the host has installed a **path resolver**, the host decides, for
  every name, relative or absolute. See the next section.

The host's path resolver
------------------------

A host that keeps patch files in a place of its own, such as next to the
open project, installs a path resolver on the patcher:
``patcher::SetPathResolver`` in C++, ``yse_patcher_set_path_resolver`` in the
C API. While it is installed, every file access that the patch triggers asks
the host first. That covers the ``read`` and ``write`` messages of all the
objects on this page, ``~seq`` and ``~capture``, the sound files that
``~buffer`` reads and writes, its file argument included, the sound files
``~sfinfo`` reports on, those ``~sfplay``, ``~sflist`` and ``~playlist``
stream, those ``~sfrecord`` records into, the instruments and scales
``~sfizz`` reads, and the wavetables ``~wavetable`` reads.

Each request carries the name exactly as the patch gave it, whether the file
is read or written, and the requesting patcher and object (type and ID). The
host answers with the path to use, or refuses:

1. The background thread hands the request to the resolver and parks that
   file job. Other patchers' file jobs keep running. This patcher's later
   requests are put to the host too, but none of them does its work before
   the parked one has. So a patch's file work happens in the order it was
   sent, whether a message names a file or not, and in whatever order the
   host answers. Its results also reach the objects in that order.
2. The host answers with ``patcher::ResolveReply`` /
   ``yse_patcher_resolve_reply``, from any thread: from inside the callback, or
   later. A host whose language cannot answer a callback on a foreign thread,
   such as Dart, answers later.
3. The job resumes and opens exactly the path the host gave. The engine
   does not resolve it any further, so the answer should be an absolute path.
   When a custom file reader is active, the answer is the name passed to it.

The request fails, the way a missing file does, when the host refuses it,
answers with an empty path or one longer than 511 characters, or does not
answer within the timeout given at installation (5 seconds by default). The
timeout is checked while the patcher renders. An answer for a request that
has already failed, or whose patcher has been destroyed, is refused.

A request made while the resolver is installed is always answered by that
host. If the resolver is removed before the engine has asked it, the request
fails and a warning is logged. The engine does not fall back to its own rules
for it, so a ``write`` never lands in the working directory because the
resolver went away in the meantime. A message that waits in its object for a
file slot counts as made when it arrived, not when it gets its slot.

The voices that a synth made of the patcher (:doc:`synth_voice`) ask the same
resolver. Once the patcher is destroyed they get no files any more, if it had
one.

Destroying a patcher fails every request that is still waiting. To let a
request the user just triggered land, such as a ``write`` sent right before
the patch closes, keep the resolver installed and keep answering until
``patcher::FileRequestsInFlight`` / ``yse_patcher_file_requests_in_flight``
reads 0, and only then destroy the patcher. That count covers every request
that is waiting for the background thread, running on it, or waiting for the
host's answer. A request that waits for an answer stays in the count until it
is answered or its timeout is checked, and the timeout is only checked while
the patcher renders, so put a limit on the wait. A finished request that
waits for a render to deliver it is not in the count, though it still holds
its slot, and neither is a message that waits in one of those objects for a
slot.

While the old patch waits like this it still holds its sample buffers, and
buffers are shared by name, so a patch opened in the meantime with a
``~buffer`` of the same name would adopt the old samples. Call
``patcher::ReleaseSharedNames`` / ``yse_patcher_release_shared_names`` on the
closing patcher first: the pending ``write`` still saves the old samples, and
the new patch gets a buffer of its own. See :ref:`c-api-closing-a-patch`.

With a resolver installed, ``~buffer`` reads its file argument in the
background as well, after the host has answered. Its *loaded* outlet bangs
when the file is in. Without a resolver it reads the file while the patch
loads, as before.

.. _files-trust:

Which files a patch may touch
-----------------------------

A file name reaches the engine from one of two places: the host's own code,
or a patch the host chose to load. A patch is data, and it may come from
anywhere, for example a download. So the engine does not treat its file names
as trusted, and the policy for them belongs to the host. The host applies
that policy through its path resolver (see the previous section). With a
resolver installed, the engine applies no rules of its own. The host answers
for every name, relative or absolute, read or written, and the engine opens
exactly what the host answers.

Without a resolver, the engine applies a fixed rule to every file a patch
writes: the ``write`` messages of the objects on this page, ``~seq`` and
``~capture``, the sound files that ``~buffer`` and ``~polybuffer`` write
(``write`` and its typed forms, ``~polybuffer``'s ``send`` of one, and its
``writetofolder``), and those ``~sfrecord`` records into (``open``, and
``start`` with a file). A write truncates the file it names, so it is
**confined** to the working directory:

- An absolute path is refused, and so is any path with a root. On Windows
  that includes a drive (``C:notes.txt``), a path that starts with a
  backslash, and a network share (``\\server\share``).
- A path that leaves the working directory through ``..`` is refused.
  ``songs/../notes.txt`` stays inside and is allowed, ``../notes.txt`` is
  refused.
- A relative path inside the working directory, sub-folders included, is
  written as before. A name that is the working directory itself, such as
  ``.``, is refused, so ``writetofolder`` names a sub-folder.

The check is made on the name, so a symbolic link that the user placed inside
the working directory is still followed. A patch cannot create one.

Reads are not confined. A patch may read a file by absolute path or through
``..``, so patches that load data from a fixed place keep working. A host that
wants to limit reads too installs a resolver.

A refused sound-file write fails the way the object's other failed writes do:
``~sfrecord`` opens no file, so a ``1`` that follows records nothing, and
``~buffer`` and ``~polybuffer`` count the failure and do not bang. The
warning described under *When something goes wrong* is logged for these too.

When something goes wrong
-------------------------

Every failure is reported the same way, whatever the cause:

- the file does not exist or cannot be opened,
- the file is larger than 128 KiB,
- a ``write`` while a custom file reader is installed,
- a ``write``, without a path resolver, to an absolute path or one that
  leaves the working directory (see :ref:`files-trust`),
- the request was refused (see *Limits*),
- the host's path resolver refused the name or did not answer in time,
- the host's path resolver was removed before the engine asked it about a
  request made while it was installed.

**A failed read changes nothing.** The object keeps its current contents and
its *file* outlet stays silent. Nothing is logged, because the failure is
handled on the audio thread. If a *file* outlet never bangs, check the path
(relative to the working directory), the size, and whether a custom file
reader is installed.

**A write has no success signal.** None of these objects has an outlet that
reports a finished write. A failed write is silent too, with one exception:
a write refused because its path is absolute or leaves the working directory
logs a warning that names the path. The background thread logs it, not the
object, so the audio thread is not involved.

``.dict.deserialize`` and ``.seq`` also check what they read. A document
that is not valid JSON, or a file that is not a MIDI sequence, is a failed
read.

File names and bare messages
----------------------------

A headless patcher has no file dialog. So a bare ``read`` or ``write``
without a name reuses the last name the object was given. If it has never
been given one, it does nothing.

``.textfile`` and ``.seq`` take a file name as their creation argument. The
object reads that file as soon as it joins a patcher, so the file is read
when the patch loads. The name is also the default for a bare ``read`` or
``write``, so a bare ``write`` saves back over the same file. The other
objects have no file-name argument.

Formats, object by object
-------------------------

.. list-table::
   :header-rows: 1
   :widths: 20 20 40 20

   * - Object
     - Messages
     - Format
     - File outlet
   * - ``.coll``
     - ``read``, ``readagain``, ``write``, ``writeagain``
     - coll text, one record per line
     - outlet 3
   * - ``.textfile``
     - ``read``, ``write``
     - plain text, one stored line per line
     - outlet 2
   * - ``.qlist``
     - ``read``, ``write``
     - cue-list text, one cue per line
     - outlet 2
   * - ``.mtr``
     - ``read``, ``write``, in inlet 0 or a track inlet
     - track text, one event per line
     - the last outlet
   * - ``.seq``
     - ``read``, ``write [file] [format]``
     - read: Standard MIDI File or seq text; write: Standard MIDI File
     - outlet 3
   * - ``.dict.serialize``
     - ``write``
     - JSON
     - none
   * - ``.dict.deserialize``
     - ``read``
     - JSON
     - outlet 0 sends the reference

``.table``, ``.funbuff``, ``.bag``, ``.capture`` and ``.array`` do not read or
write files. ``.table`` and ``.funbuff`` can save their contents with the
patch instead (see :ref:`data-saved`).

``.coll``
~~~~~~~~~

One record per line, ``<address>, <message>;``:

.. code-block:: text

   1, 60 64 67;
   2, 62 65 69;
   intro, 0 0 0;

An entry that has both a number and a symbol address (after ``assoc``)
writes both, the number first. A read accepts them in either order. A read
replaces the whole collection. ``readagain`` and ``writeagain`` repeat the
last read or write. ``filetype`` is accepted and does nothing.

A message that contains a comma or a semicolon cannot survive the round
trip, because those characters end the address and the record.

``.textfile``
~~~~~~~~~~~~~

Plain text, one stored line per line of the file. The last line ends with a
newline only when it has been closed with ``cr``, so a write followed by a
read gives back exactly what was there. A carriage return at the end of a
line is dropped on reading, so files with Windows line endings load the same
lines. A read replaces all lines.

``.qlist``
~~~~~~~~~~

A cue-list text format: one cue per line, each ending with a semicolon. On
reading, either a semicolon or a line break ends a cue, so hand-written files
without semicolons also load. A line of numbers followed by a message is split
into two cues, exactly as when it arrives on the inlet. A read replaces the
list and rewinds the cursor. Playback that is running continues into the new
list.

``.mtr``
~~~~~~~~

A plain text format. Each track is written as ``track <n>;``, then one
``<delta> <message>;`` per event, then ``end;``. A bang is written as the word
``bang``. ``read`` and ``write`` in inlet 0 cover all tracks. In a track's own
inlet they cover only that track, and a read there takes the first track in
the file. A read replaces the tracks it covers and stops their playback.

Only this text format is read and written. To keep the recorded tracks
inside the patch, use ``embed 1`` instead (see :ref:`data-saved`).

``.seq``
~~~~~~~~

``read`` accepts a Standard MIDI File (format 0 or 1, up to 32 tracks, merged
into one sequence) or a seq text file (a time in milliseconds followed
by the bytes of the MIDI message). The file's tempo map is applied, and meta
events are kept in the sequence and sent out of the meta outlet during
playback. A read stops playback.

``write`` always produces a Standard MIDI File: format 0 by default, or format
1 when a non-zero format number follows the name
(``write song.mid 1``). A format-1 file has a first track with the meta events
and anything without a channel, then one track per MIDI channel in use.

``.seq`` saves nothing with the patch, so its file is the only place its
contents are kept.

Dictionaries as JSON
~~~~~~~~~~~~~~~~~~~~

``.dict.serialize <name>`` sends its dictionary as one line of compact JSON
out of its outlet. That message is limited to 255 characters, so a larger
dictionary is refused there. ``write <file>`` writes the same document to a
file instead, up to 128 KiB.

``.dict.deserialize <name>`` reads a JSON file with ``read <file>`` and
replaces the whole dictionary with it. The JSON is parsed on the background
pool as well, and the new contents are installed at the start of a later
block, or on the next ``System::update()`` while nothing renders the patcher.
Then ``dictionary <name>`` goes out of outlet 0, so the rest of
the ``.dict`` family can use the result. A document that fails to parse
changes nothing.

Both use the same nested JSON as a saved patch (see :doc:`data`), so a file
written by one is read back by the other.

Arrays have no file route. ``.array.deserialize`` takes a JSON array on its
inlet only, up to 255 characters.
