/*
  ==============================================================================

    sampleStream.cpp
    See sampleStream.h and docs/design/sampler_streaming.md.

  ==============================================================================
*/

#include "sampleStream.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "../internal/threadName.h"
#include "../internalHeaders.h"
#include "sampleFile.h"

namespace YSE {
  namespace SYNTH {

    namespace {

      // The loader threads. One slow read does not hold up everything then.
      constexpr int LOADERS = 2;
      // How often they look for work: while a stream is in use, and otherwise.
      constexpr std::chrono::milliseconds BUSY_REST{1};
      constexpr std::chrono::milliseconds IDLE_REST{5};
      // Reading starts when the voice has less than so many seconds of memory left,
      // so a note that is shorter never needs the disk.
      constexpr double LEAD = 1.0;
      // A stream that was silent goes on this many times the last read ahead.
      constexpr double SKIP = 2.0;
      // A turn of the loop is copied from the window if this much of that is left.
      constexpr std::int64_t COPY_MARGIN = 1024;

      std::atomic<unsigned int> dropoutCount{0};
      std::atomic<int> offlineRenders{0};

      const char* explain(int reason) {
        switch (reason) {
        case sampleStreamer::NO_STREAM:
          return "too many samples play from the disk at once";
        case sampleStreamer::UNREADABLE:
          return "the file cannot be read any more";
        case sampleStreamer::SLOW_DISK:
        default:
          return "the disk is too slow. A larger budget for the instrument helps";
        }
      }

    } // namespace

    // ---- streamedFile -----------------------------------------------------

    streamedFile::streamedFile(std::string file, const residentSample& sample)
      : path(std::move(file)),
        format(sample.format),
        channels(sample.dataChannels),
        frames(sample.frames),
        rate(sample.fileRate) {
      sampleStreamer::get().add();
    }

    streamedFile::~streamedFile() {
      sampleStreamer::get().remove(*this);
    }

    // ---- sampleStream, the voice's side -----------------------------------

    sampleStream::sampleStream() = default;
    sampleStream::~sampleStream() = default;

    void sampleStream::play(const playOrder& order, bool keep) {
      // A release store of each field after the odd number and an acquire load of
      // it before the number is read again: a loader that got one field of a new
      // order sees that the number changed too.
      const std::uint32_t before = sequence.load(std::memory_order_relaxed);
      asked = ((before + 2) / 2) & ORDER_MASK;
      if (keep)
        keptUntil = order.leaveAt;
      else
        kept = asked;

      sequence.store(before + 1, std::memory_order_relaxed);
      keptFrom.store(kept, std::memory_order_release);
      start.store(order.start, std::memory_order_release);
      end.store(order.end, std::memory_order_release);
      looping.store(order.looping, std::memory_order_release);
      loopStart.store(order.loopStart, std::memory_order_release);
      loopEnd.store(order.loopEnd, std::memory_order_release);
      leaveAt.store(order.leaveAt, std::memory_order_release);
      resumeAt.store(order.resumeAt, std::memory_order_release);
      unrolled.store(order.unrolled, std::memory_order_release);
      sequence.store(before + 2, std::memory_order_release);
      if (state.load(std::memory_order_relaxed) != PLAYING)
        state.store(PLAYING, std::memory_order_release);
    }

    void sampleStream::position(std::int64_t place, double framesPerSecond) {
      speed.store(framesPerSecond, std::memory_order_relaxed);
      played.store(place, std::memory_order_release);
    }

    void sampleStream::exact(bool on) {
      if (complete.load(std::memory_order_relaxed) != on)
        complete.store(on, std::memory_order_release);
    }

    void sampleStream::range(std::int64_t& first, std::int64_t& last) const {
      const std::uint64_t now_ = filled.load(std::memory_order_acquire);
      const auto order = static_cast<std::uint32_t>(now_ >> PLACE_BITS);
      last = static_cast<std::int64_t>(now_ & PLACE_MASK);
      if (order == asked) {
        // all of it
      } else if (order == kept) {
        last = std::min(last, keptUntil);
      } else {
        first = last = 0;
        return;
      }
      // After `filled`: a loader that skips places raises this first, and then what
      // is read here is empty until there is something behind it.
      first = readable.load(std::memory_order_acquire);
    }

    void sampleStream::read(std::int64_t place, int count, Flt* left, Flt* right) const {
      const streamedFile& f = *file.load(std::memory_order_relaxed);
      const std::size_t bytes = frameBytes(f.format, f.channels);
      while (count > 0) {
        const std::int64_t at = place % sampleStreamer::WINDOW;
        const int n = static_cast<int>(std::min<std::int64_t>(count, sampleStreamer::WINDOW - at));
        framesToFloat(window.data() + static_cast<std::size_t>(at) * bytes, f.format, f.channels, n,
                      left, right);
        place += n;
        left += n;
        right += n;
        count -= n;
      }
    }

    void sampleStream::giveBack() {
      state.store(GIVEN_BACK, std::memory_order_release);
    }

    // ---- sampleStream, the loaders' side ----------------------------------

    bool sampleStream::update() {
      const std::uint32_t number = sequence.load(std::memory_order_acquire);
      if (number % 2 != 0) return false;
      const std::uint32_t order = (number / 2) & ORDER_MASK;
      if (order == taken) return true;

      playOrder next_;
      const std::uint32_t base = keptFrom.load(std::memory_order_acquire);
      next_.start = start.load(std::memory_order_acquire);
      next_.end = end.load(std::memory_order_acquire);
      next_.looping = looping.load(std::memory_order_acquire);
      next_.loopStart = loopStart.load(std::memory_order_acquire);
      next_.loopEnd = loopEnd.load(std::memory_order_acquire);
      next_.leaveAt = leaveAt.load(std::memory_order_acquire);
      next_.resumeAt = resumeAt.load(std::memory_order_acquire);
      next_.unrolled = unrolled.load(std::memory_order_acquire);
      if (sequence.load(std::memory_order_relaxed) != number) return false;

      now = next_;
      if (taken == base)
        until = std::min(until, now.leaveAt);
      else
        from = until = now.start;
      taken = order;
      publish();
      return true;
    }

    void sampleStream::publish() {
      readable.store(from, std::memory_order_release);
      filled.store((static_cast<std::uint64_t>(taken) << PLACE_BITS) |
                       (static_cast<std::uint64_t>(until) & PLACE_MASK),
                   std::memory_order_release);
    }

    double sampleStream::urgency() {
      const std::int64_t at = played.load(std::memory_order_acquire);
      const double rate = std::max(1.0, speed.load(std::memory_order_relaxed));
      if (until == now.leaveAt && until < now.resumeAt) {
        // The voice has the frames up to resumeAt in memory. While it still needs
        // some of the loop, there has to be room for what comes after them.
        const std::int64_t reach = sampleStreamer::WINDOW - sampleStreamer::CHUNK;
        if (at < until && now.resumeAt - at > reach) return -1.0;
        if (at >= until) from = now.resumeAt;
        until = now.resumeAt;
        publish();
      }
      const std::int64_t left = now.end - until;
      if (left <= 0) return -1.0;
      if (until <= at) return 0.0; // it is silent
      const std::int64_t ahead = until - at;
      if (from == until) { // nothing yet
        const double lead = std::max(LEAD * rate, static_cast<double>(sampleStreamer::CHUNK));
        if (static_cast<double>(ahead) > lead) return -1.0;
      }
      const std::int64_t room = std::max(at, from) + sampleStreamer::WINDOW - until;
      if (room < std::min(sampleStreamer::CHUNK, left)) return -1.0;
      return static_cast<double>(ahead) / rate;
    }

    std::uint8_t* sampleStream::slot(std::int64_t place) {
      return window.data() + static_cast<std::size_t>(place % sampleStreamer::WINDOW) * frameSize;
    }

    bool sampleStream::open() {
      const streamedFile& f = *file.load(std::memory_order_relaxed);
      source = std::make_unique<sampleFile>(f.path.c_str(), true);
      SndfileHandle& handle = source->handle;
      if (!handle || handle.frames() != f.frames || std::min(2, handle.channels()) != f.channels ||
          static_cast<Flt>(handle.samplerate()) != f.rate || formatOf(handle.format()) != f.format)
        return false;
      sourceAt = 0;
      frameSize = frameBytes(f.format, f.channels);
      const std::size_t size = static_cast<std::size_t>(sampleStreamer::WINDOW) * frameSize;
      if (window.size() < size) {
        window = std::vector<std::uint8_t>(); // not both at once
        window.resize(size);
      }
      return true;
    }

    void sampleStream::fill(frameDecoder& decoder, double lastRead) {
      try {
        if (source != nullptr || open())
          readChunk(decoder, lastRead);
        else
          failed.store(true, std::memory_order_release);
      } catch (...) { // no memory, for one
        failed.store(true, std::memory_order_release);
      }
    }

    void sampleStream::readChunk(frameDecoder& decoder, double lastRead) {
      const streamedFile& f = *file.load(std::memory_order_relaxed);
      const std::int64_t at = played.load(std::memory_order_acquire);
      if (until <= at) {
        // The voice went on without these frames, so they are of no use any more.
        // It gets some further while this read lasts.
        from = at;
        if (!complete.load(std::memory_order_acquire))
          from += static_cast<std::int64_t>(SKIP * lastRead *
                                            std::max(1.0, speed.load(std::memory_order_relaxed)));
        if (from >= now.leaveAt && from < now.resumeAt) from = now.resumeAt;
        until = from;
        publish();
      }

      std::int64_t count = std::min({sampleStreamer::CHUNK, now.end - until,
                                     std::max(at, from) + sampleStreamer::WINDOW - until});
      while (count > 0) {
        std::int64_t n = std::min(count, sampleStreamer::WINDOW - until % sampleStreamer::WINDOW);
        if (now.inLoop(until))
          n = std::min(n, now.leaveAt - until);
        else if (until == now.leaveAt && until < now.resumeAt)
          break;
        const std::int64_t copied = copyTurn(until, n);
        if (copied > 0) {
          until += copied;
          count -= copied;
          continue;
        }
        const std::int64_t frame = now.frameAt(until);
        if (now.inLoop(until)) n = std::min(n, now.loopEnd + 1 - frame);
        if (sourceAt != frame && source->handle.seek(frame, SF_SEEK_SET) != frame) {
          failed.store(true, std::memory_order_release);
          break;
        }
        const long got =
            decoder.decode(source->handle, f.format, f.channels, static_cast<long>(n), slot(until));
        sourceAt = frame + got;
        until += got;
        count -= got;
        if (got < n) {
          failed.store(true, std::memory_order_release);
          break;
        }
      }
      publish();
    }

    std::int64_t sampleStream::copyTurn(std::int64_t place, std::int64_t count) {
      if (!now.inLoop(place) || place <= now.loopEnd) return 0;
      const std::int64_t oldest =
          std::max({from, now.loopStart, place - (sampleStreamer::WINDOW - COPY_MARGIN)});
      const std::int64_t turns = (place - oldest) / now.loopFrames();
      if (turns < 1) return 0;
      const std::int64_t back = turns * now.loopFrames();
      const std::int64_t same = place - back;
      const std::int64_t n = std::min({count, back, sampleStreamer::WINDOW - back,
                                       sampleStreamer::WINDOW - same % sampleStreamer::WINDOW});
      std::memcpy(slot(place), slot(same), static_cast<std::size_t>(n) * frameSize);
      return n;
    }

    // ---- sampleStreamer, the audio side -----------------------------------

    sampleStreamer& sampleStreamer::get() {
      // Never destroyed: an instrument that a host keeps in a static of its own can
      // go after every static of the engine.
      static auto* const only = new sampleStreamer(); // NOLINT(cppcoreguidelines-owning-memory)
      return *only;
    }

    sampleStream* sampleStreamer::claim(const streamedFile& file, bool offline) {
      sampleStream* stream = nullptr;
      if (unused.try_pop(stream)) {
        stream->state.store(sampleStream::CLAIMED, std::memory_order_relaxed);
      } else {
        if (!offline) return nullptr;
        for (stream = extra.load(std::memory_order_acquire); stream != nullptr;
             stream = stream->next) {
          int expected = sampleStream::FREE;
          if (stream->state.compare_exchange_strong(expected, sampleStream::CLAIMED,
                                                    std::memory_order_acquire))
            break;
        }
        if (stream == nullptr) {
          stream = new sampleStream(); // NOLINT(cppcoreguidelines-owning-memory): see stop()
          stream->pooled = false;
          stream->state.store(sampleStream::CLAIMED, std::memory_order_relaxed);
          stream->next = extra.load(std::memory_order_relaxed);
          while (!extra.compare_exchange_weak(stream->next, stream, std::memory_order_release,
                                              std::memory_order_relaxed)) {}
        }
      }
      stream->file.store(&file, std::memory_order_relaxed);
      used.fetch_add(1, std::memory_order_relaxed);
      return stream;
    }

    void sampleStreamer::droppedOut(const streamedFile& file, trouble reason) {
      dropoutCount.fetch_add(1, std::memory_order_relaxed);
      troubles[reason].store(&file, std::memory_order_release);
    }

    void sampleStreamer::awaitRead(std::uint32_t seen) {
      std::unique_lock<std::mutex> lock(guard);
      if (readsDone.load(std::memory_order_relaxed) != seen) return;
      wake.notify_all();
      done.wait_for(lock, std::chrono::milliseconds(5));
    }

    unsigned int sampleStreamer::dropouts() {
      return dropoutCount.load(std::memory_order_relaxed);
    }

    void sampleStreamer::resetDropouts() {
      dropoutCount.store(0, std::memory_order_relaxed);
    }

    sampleStreamer::offlineRender::offlineRender() {
      offlineRenders.fetch_add(1, std::memory_order_relaxed);
    }

    sampleStreamer::offlineRender::~offlineRender() {
      offlineRenders.fetch_sub(1, std::memory_order_relaxed);
    }

    bool sampleStreamer::rendersOffline() {
      return offlineRenders.load(std::memory_order_relaxed) > 0;
    }

    // ---- sampleStreamer, files and threads --------------------------------

    sampleStreamer::sampleStreamer() : streams(new sampleStream[STREAMS]), unused(STREAMS) {
      for (std::size_t i = 0; i < STREAMS; ++i)
        unused.try_push(&streams[i]);
    }

    void sampleStreamer::add() {
      const std::lock_guard<std::mutex> lock(files);
      if (fileCount == 0) {
        try {
          while (loaders.size() < LOADERS)
            loaders.emplace_back([this] { work(); });
        } catch (...) {
          if (loaders.empty()) throw; // one is enough to play
        }
      }
      ++fileCount;
    }

    void sampleStreamer::remove(const streamedFile& file) {
      const std::lock_guard<std::mutex> lock(files);
      {
        // Its voices are gone, so they have given their streams back.
        std::unique_lock<std::mutex> hold(guard);
        each([&](sampleStream& stream) {
          if (stream.file.load(std::memory_order_acquire) != &file) return;
          done.wait(hold, [&] { return !stream.busy; });
          if (stream.file.load(std::memory_order_acquire) == &file) release(stream);
        });
        for (auto& trouble : troubles) {
          const streamedFile* expected = &file;
          trouble.compare_exchange_strong(expected, nullptr, std::memory_order_relaxed);
        }
      }
      if (--fileCount == 0) stop();
    }

    void sampleStreamer::stop() {
      {
        const std::lock_guard<std::mutex> lock(guard);
        quit = true;
      }
      wake.notify_all();
      for (std::thread& loader : loaders)
        loader.join();
      loaders.clear();

      const std::lock_guard<std::mutex> lock(guard);
      quit = false;
      spare = {};
      sampleStream* stream = extra.exchange(nullptr, std::memory_order_acquire);
      while (stream != nullptr) {
        sampleStream* const following = stream->next;
        delete stream; // NOLINT(cppcoreguidelines-owning-memory): made in claim()
        stream = following;
      }
    }

    template <typename Function> void sampleStreamer::each(const Function& function) {
      for (std::size_t i = 0; i < STREAMS; ++i)
        function(streams[i]);
      for (sampleStream* stream = extra.load(std::memory_order_acquire); stream != nullptr;
           stream = stream->next)
        function(*stream);
    }

    void sampleStreamer::release(sampleStream& stream) {
      stream.source.reset();
      if (!stream.window.empty()) spare.push_back(std::move(stream.window));
      stream.window = {};
      stream.from = stream.until = 0;
      stream.failed.store(false, std::memory_order_relaxed);
      stream.complete.store(false, std::memory_order_relaxed);
      stream.file.store(nullptr, std::memory_order_relaxed);
      used.fetch_sub(1, std::memory_order_relaxed);
      stream.state.store(sampleStream::FREE, std::memory_order_release);
      if (stream.pooled) unused.try_push(&stream);
    }

    sampleStream* sampleStreamer::choose() {
      if (used.load(std::memory_order_relaxed) == 0) return nullptr;
      sampleStream* best = nullptr;
      double least = 0.0;
      each([&](sampleStream& stream) {
        if (stream.busy) return;
        const int state = stream.state.load(std::memory_order_acquire);
        if (state == sampleStream::GIVEN_BACK) release(stream);
        if (state != sampleStream::PLAYING || held) return;
        if (!stream.update() || stream.failed.load(std::memory_order_relaxed)) return;
        const double left = stream.urgency();
        if (left < 0.0 || (best != nullptr && left >= least)) return;
        best = &stream;
        least = left;
      });
      if (best == nullptr) return nullptr;
      best->busy = true;
      if (best->window.empty() && !spare.empty()) {
        const auto largest =
            std::max_element(spare.begin(), spare.end(), [](const auto& one, const auto& other) {
              return one.size() < other.size();
            });
        best->window = std::move(*largest);
        spare.erase(largest);
      }
      return best;
    }

    void sampleStreamer::work() {
      using clock = std::chrono::steady_clock;
      INTERNAL::setCurrentThreadName("YSE sampler");
      frameDecoder decoder;
      std::unique_lock<std::mutex> lock(guard);
      while (!quit) {
        logTrouble(lock);
        sampleStream* const stream = choose();
        if (stream == nullptr) {
          const bool playing = used.load(std::memory_order_relaxed) > 0;
          wake.wait_for(lock, playing ? BUSY_REST : IDLE_REST);
          continue;
        }
        ++reading;
        const double last = lastRead;
        lock.unlock();
        const clock::time_point began = clock::now();
        stream->fill(decoder, last);
        const std::chrono::duration<double> took = clock::now() - began;
        lock.lock();
        lastRead = took.count();
        stream->busy = false;
        --reading;
        readsDone.fetch_add(1, std::memory_order_release);
        done.notify_all();
      }
    }

    void sampleStreamer::logTrouble(std::unique_lock<std::mutex>& lock) {
      for (int reason = 0; reason < 3; ++reason) {
        if (troubles[reason].load(std::memory_order_relaxed) == nullptr) continue;
        const auto now = std::chrono::steady_clock::now();
        if (now < nextLine) return;
        // The file is there as long as this holds the lock: see remove().
        const streamedFile* file = troubles[reason].exchange(nullptr, std::memory_order_acquire);
        if (file == nullptr) continue;
        nextLine = now + std::chrono::seconds(1);
        std::string line;
        try {
          line = "A sample dropped out (" + std::to_string(dropouts()) + " so far), " + file->path +
                 ": " + explain(reason);
        } catch (...) {
          return; // no memory for it
        }
        lock.unlock();
        INTERNAL::EmitNoThrow(E_WARNING, line.c_str());
        lock.lock();
        return;
      }
    }

    // ---- for tests ---------------------------------------------------------

    void sampleStreamer::hold(bool on) {
      std::unique_lock<std::mutex> lock(guard);
      held = on;
      if (on) done.wait(lock, [this] { return reading == 0; });
    }

    std::size_t sampleStreamer::inUse() const {
      return used.load(std::memory_order_relaxed);
    }

    std::size_t sampleStreamer::windowBytes() {
      std::unique_lock<std::mutex> lock(guard);
      done.wait(lock, [this] { return reading == 0; });
      std::size_t bytes = 0;
      each([&](const sampleStream& stream) { bytes += stream.window.size(); });
      for (const auto& window : spare)
        bytes += window.size();
      return bytes;
    }

    std::size_t sampleStreamer::windowCount() {
      std::unique_lock<std::mutex> lock(guard);
      done.wait(lock, [this] { return reading == 0; });
      std::size_t count = spare.size();
      each([&](const sampleStream& stream) { count += stream.window.empty() ? 0 : 1; });
      return count;
    }

  } // namespace SYNTH
} // namespace YSE
