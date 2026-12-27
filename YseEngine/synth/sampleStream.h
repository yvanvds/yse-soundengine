/*
  ==============================================================================

    sampleStream.h
    What a layer of a sampler voice plays past the heads in memory, read from the
    disk while it plays (issue #1477).

    A voice claims a stream from the one pool of the process and tells it where it
    is. Two loader threads keep the window of the stream filled ahead of it. The
    voice never waits, locks or allocates for that, except when it renders offline.

    Frames are counted in the order in which they play: the place of a frame is its
    number in the file, plus the length of the loop for each time the voice went
    back to the start of it. So a loop is no special case in the window.

    Design: docs/design/sampler_streaming.md ("Streams", "When the disk is too
    slow", "Offline").

  ==============================================================================
*/

#ifndef YSE_SYNTH_SAMPLESTREAM_H
#define YSE_SYNTH_SAMPLESTREAM_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "residentSample.hpp"
#include "../headers/types.hpp"
#include "../utils/mpmcQueue.hpp"

namespace YSE {
  namespace SYNTH {

    struct sampleFile;
    class frameDecoder;

    // A place in the play order that is never reached.
    constexpr std::int64_t NO_PLACE = std::numeric_limits<std::int64_t>::max();

    // A file that voices can stream, for as long as the instrument that has it is
    // loaded. The loader threads run while there is one. Made and destroyed off the
    // audio thread; the destructor waits until no loader works on a stream of it.
    class streamedFile {
    public:
      // The file that `sample` was read from.
      streamedFile(std::string path, const residentSample& sample);
      ~streamedFile();
      streamedFile(const streamedFile&) = delete;
      streamedFile& operator=(const streamedFile&) = delete;

      // As it was at loading. A file that is different now is not played.
      const std::string path;
      const sampleFormat format;
      const int channels; // that are kept
      const long frames;
      const Flt rate;
    };

    // Which frames a voice wants, in the order in which it plays them.
    struct playOrder {
      std::int64_t start = 0; // the first place that it wants
      std::int64_t end = NO_PLACE; // the first one after `start` that it does not
      // Before `leaveAt` the frames go round the loop. From there on, or without a
      // loop, the place of a frame is `unrolled` more than its number.
      bool looping = false;
      std::int64_t loopStart = 0, loopEnd = 0; // both part of it
      std::int64_t leaveAt = NO_PLACE;
      std::int64_t resumeAt = NO_PLACE; // nothing is wanted from leaveAt up to here
      std::int64_t unrolled = 0;

      std::int64_t loopFrames() const {
        return loopEnd - loopStart + 1;
      }
      // Whether the frame at this place is one of a turn of the loop.
      bool inLoop(std::int64_t place) const {
        return looping && place < leaveAt;
      }
      std::int64_t frameAt(std::int64_t place) const {
        if (!inLoop(place)) return place - unrolled;
        return place <= loopEnd ? place : loopStart + (place - loopStart) % loopFrames();
      }
    };

    // One layer reading from the disk. The public functions are for the voice that
    // claimed it, on the one thread that renders that voice.
    class sampleStream {
    public:
      sampleStream();
      ~sampleStream();
      sampleStream(const sampleStream&) = delete;
      sampleStream& operator=(const sampleStream&) = delete;

      // Play this from now on. With `keep`, it differs from the order before only
      // from its `leaveAt` on, and what was read of the places before that stays.
      void play(const playOrder& order, bool keep);

      // How far the voice is: the lowest place that it can still read, and how many
      // frames it plays in a second.
      void position(std::int64_t place, double framesPerSecond);

      // Whether the voice waits for every frame, so that none may be skipped.
      void exact(bool on);

      // The places that can be read now: from `first` up to `last`.
      void range(std::int64_t& first, std::int64_t& last) const;

      // The file cannot be read, or not any more.
      bool unreadable() const {
        return failed.load(std::memory_order_acquire);
      }

      // `count` frames from `place` on as float, all of them in `range`.
      void read(std::int64_t place, int count, Flt* left, Flt* right) const;

      // The voice is done with it, and does not touch it any more.
      void giveBack();

    private:
      friend class sampleStreamer;
      friend class streamedFile;

      enum use { FREE, CLAIMED, PLAYING, GIVEN_BACK };

      std::atomic<int> state{FREE};
      std::atomic<const streamedFile*> file{nullptr};

      // Written by the voice. The order is a set of atomics that `sequence` guards:
      // it is odd while the voice writes them, and half of it numbers the orders.
      std::atomic<std::uint32_t> sequence{0};
      std::atomic<std::uint32_t> keptFrom{0}; // the order whose data still counts
      std::atomic<std::int64_t> start{0}, end{0}, loopStart{0}, loopEnd{0};
      std::atomic<std::int64_t> leaveAt{0}, resumeAt{0}, unrolled{0};
      std::atomic<bool> looping{false};
      std::atomic<std::int64_t> played{0}; // position()
      std::atomic<double> speed{0.0};
      std::atomic<bool> complete{false}; // exact()

      // Written by a loader: the places in the window, from `readable` up to the
      // low bits of `filled`, and in its high bits the number of their order.
      static constexpr int PLACE_BITS = 40;
      static constexpr std::uint64_t PLACE_MASK = (std::uint64_t{1} << PLACE_BITS) - 1;
      static constexpr std::uint32_t ORDER_MASK = (std::uint32_t{1} << (64 - PLACE_BITS)) - 1;
      std::atomic<std::uint64_t> filled{0};
      std::atomic<std::int64_t> readable{0};
      std::atomic<bool> failed{false};

      // The voice's own: the number of its last order, of the one whose data still
      // counts, and up to where that does.
      std::uint32_t asked = 0, kept = 0;
      std::int64_t keptUntil = 0;

      // The loaders' own, from here on. Guarded by the lock of the pool, or while
      // `busy` left to the one loader that set it.
      bool update(); // take over the last order; false while the voice writes it
      double urgency(); // seconds until the voice runs out; negative = nothing to read
      void fill(frameDecoder& decoder, double lastRead); // one read, of `lastRead` seconds
      void readChunk(frameDecoder& decoder, double lastRead);
      // Up to `count` frames of a later turn of the loop, from the window itself.
      std::int64_t copyTurn(std::int64_t place, std::int64_t count);
      void publish();
      bool open();
      std::uint8_t* slot(std::int64_t place);

      bool busy = false;
      bool pooled = true; // else made for an offline render
      sampleStream* next = nullptr; // of those
      playOrder now;
      std::uint32_t taken = 0; // the number of `now`
      std::int64_t from = 0, until = 0; // the places in the window
      std::unique_ptr<sampleFile> source;
      std::int64_t sourceAt = 0; // the frame that it reads next
      std::vector<std::uint8_t> window; // a ring
      std::size_t frameSize = 0;
    };

    // The pool of streams and the threads that fill them. There is one for the
    // process, also between sessions: an instrument can outlive System::close().
    class sampleStreamer {
    public:
      static constexpr std::size_t STREAMS = 512; // that can play at once
      static constexpr std::int64_t WINDOW = 65536; // frames, of each
      static constexpr std::int64_t CHUNK = 16384; // frames in one read

      // Why a layer went silent.
      enum trouble { SLOW_DISK, NO_STREAM, UNREADABLE };

      static sampleStreamer& get();

      // ---- the audio side ---------------------------------------------------

      // A stream to play `file` with; null if all of them are in use. An offline
      // render gets one more then, which allocates.
      sampleStream* claim(const streamedFile& file, bool offline);

      // A layer that plays `file` faded out.
      void droppedOut(const streamedFile& file, trouble reason);

      // How many reads were done. An offline render waits for the next one: until
      // it is no longer `seen`, or for a few milliseconds.
      std::uint32_t reads() const {
        return readsDone.load(std::memory_order_acquire);
      }
      void awaitRead(std::uint32_t seen);

      // ---- any thread -------------------------------------------------------

      // The drop-outs since the last resetDropouts().
      static unsigned int dropouts();
      static void resetDropouts();

      // While one exists, the engine renders offline, and voices wait for the disk.
      struct offlineRender {
        offlineRender();
        ~offlineRender();
        offlineRender(const offlineRender&) = delete;
        offlineRender& operator=(const offlineRender&) = delete;
      };
      static bool rendersOffline();

      // ---- for tests ---------------------------------------------------------

      // Stop reading, from when this returns on, or go on.
      void hold(bool on);
      // The streams that voices have now, and the memory that all windows take.
      std::size_t inUse() const;
      std::size_t windowBytes();
      std::size_t windowCount();

    private:
      friend class streamedFile;

      sampleStreamer();
      ~sampleStreamer() = default;

      void add(); // one more streamedFile
      void remove(const streamedFile& file);
      void stop(); // the threads, and free what they made
      void work(); // a loader thread
      sampleStream* choose(); // the stream to read for, now busy
      void release(sampleStream& stream); // one that is given back
      void logTrouble(std::unique_lock<std::mutex>& lock);
      template <typename Function> void each(const Function& function);

      std::unique_ptr<sampleStream[]> streams;
      mpmcQueue<sampleStream*> unused;
      std::atomic<sampleStream*> extra{nullptr}; // the ones made for offline renders
      std::atomic<std::size_t> used{0};
      std::atomic<const streamedFile*> troubles[3] = {{nullptr}, {nullptr}, {nullptr}};
      std::atomic<std::uint32_t> readsDone{0};

      std::mutex files; // held while a streamedFile comes or goes
      std::size_t fileCount = 0;
      std::vector<std::thread> loaders;

      std::mutex guard; // the loaders' side of the streams, and all of the rest
      std::condition_variable wake; // there can be something to read
      std::condition_variable done; // a read is
      std::vector<std::vector<std::uint8_t>> spare; // windows
      int reading = 0; // loaders at work on a stream
      bool quit = false;
      bool held = false;
      double lastRead = 0.0; // seconds that the last read took
      std::chrono::steady_clock::time_point nextLine; // in the log, not before
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SAMPLESTREAM_H
