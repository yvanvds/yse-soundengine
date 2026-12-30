#include "oboeImplementation.h"

#if YSE_ANDROID

#include <chrono>
#include <cmath>
#include "../implementations/logImplementation.h"
#include "../internalHeaders.h"
#include "../internal/denormalGuard.h"
#include "../internal/threadName.h"

namespace {
  // See portaudioDeviceManager.cpp for the rationale on the time constant.
  constexpr double kCpuLoadTau = 1.0;
} // namespace

OboeImplementation::OboeImplementation() : bufferPos(YSE::STANDARD_BUFFERSIZE) {}

OboeImplementation::~OboeImplementation() {
  Stop();
  delete[] sourceChannels;
}

bool OboeImplementation::Setup() {
  YSE::INTERNAL::LogImpl().emit(YSE::E_DEBUG, "Oboe: Setup");
  return true;
}

bool OboeImplementation::openStream(int channels) {
  numChannels = channels;

  oboe::AudioStreamBuilder builder;
  builder.setDirection(oboe::Direction::Output)
      ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
      ->setSharingMode(oboe::SharingMode::Exclusive)
      ->setFormat(oboe::AudioFormat::Float)
      ->setChannelCount(channels)
      ->setDataCallback(this)
      ->setErrorCallback(this);

  // Application-requested rate (issue #646): only before the session lock —
  // reconnect / resume reopens (which run locked) must come back at the
  // already-negotiated rate, so they keep Oboe's default negotiation.
  const bool applyRequest =
      requestedSampleRate > 0 && !YSE::INTERNAL::Global().isSampleRateLocked();
  if (applyRequest) {
    builder.setSampleRate(requestedSampleRate);
  }

  oboe::Result result = builder.openStream(mStream);
  if (result != oboe::Result::OK && applyRequest) {
    // A refused request is a log line plus the negotiated fallback, not an
    // error (issue #646): retry without the rate request.
    YSE::INTERNAL::LogImpl().emit(
        YSE::E_WARNING, "Oboe: requested sample rate " + std::to_string(requestedSampleRate) +
                            " Hz refused; falling back to the device rate");
    builder.setSampleRate(oboe::kUnspecified);
    result = builder.openStream(mStream);
  }
  if (result != oboe::Result::OK) {
    YSE::INTERNAL::LogImpl().emit(YSE::E_ERROR, "Oboe: openStream failed");
    mStream.reset();
    return false;
  }

  negotiatedSampleRate = mStream->getSampleRate();
  if (applyRequest && negotiatedSampleRate != requestedSampleRate) {
    // Oboe granted the open but negotiated a different rate — the negotiated
    // result stays authoritative (issue #646).
    YSE::INTERNAL::LogImpl().emit(YSE::E_WARNING, "Oboe: requested sample rate " +
                                                      std::to_string(requestedSampleRate) +
                                                      " Hz not granted; device negotiated " +
                                                      std::to_string(negotiatedSampleRate) + " Hz");
  }
  // Session-locked: once the lock is set at the end of system::initShared(),
  // SAMPLERATE can only be re-written to its current value (e.g. by the
  // pause()/resume() reopen path, or onErrorAfterClose rebuild on the same
  // device). A debug assert catches genuine mid-session rate-change attempts
  // (e.g. headphone-disconnect landing on a different rate); the write is
  // skipped so SAMPLERATE-derived caches stay coherent.
  {
    const UInt newRate = (UInt)negotiatedSampleRate;
    assert(!YSE::INTERNAL::Global().isSampleRateLocked() || newRate == YSE::SAMPLERATE);
    if (!YSE::INTERNAL::Global().isSampleRateLocked()) {
      YSE::SAMPLERATE = newRate;
    }
  }

  delete[] sourceChannels;
  sourceChannels = new float*[numChannels];
  bufferPos = YSE::STANDARD_BUFFERSIZE;

  // SAMPLERATE is settled, and no callback runs yet (issue #1648).
  YSE::REVERB::Manager().prepareSampleRate();

  result = mStream->requestStart();
  if (result != oboe::Result::OK) {
    YSE::INTERNAL::LogImpl().emit(YSE::E_ERROR, "Oboe: requestStart failed");
    mStream->close();
    mStream.reset();
    return false;
  }

  return true;
}

bool OboeImplementation::Start(int channels, int32_t requestedRate) {
  YSE::INTERNAL::LogImpl().emit(YSE::E_DEBUG, "Oboe: Start");
  requestedSampleRate = requestedRate;
  if (mStream) Stop();
  return openStream(channels);
}

void OboeImplementation::Stop() {
  if (!mStream) return;
  YSE::INTERNAL::LogImpl().emit(YSE::E_DEBUG, "Oboe: Stop");
  mStream->stop();
  mStream->close();
  mStream.reset();
  cpuLoadEma.store(0.f, std::memory_order_relaxed);
}

void OboeImplementation::Suspend() {
  if (mStream) mStream->pause();
}

bool OboeImplementation::Resume() {
  if (!mStream) return false;
  return mStream->start() == oboe::Result::OK;
}

unsigned int OboeImplementation::GetCallbacksSinceLastUpdate() {
  return callbacksSinceLastUpdate.exchange(0);
}

int32_t OboeImplementation::getNegotiatedBufferSize() const {
  return mStream ? mStream->getFramesPerBurst() : 0;
}

int32_t OboeImplementation::getNegotiatedOutputLatencyMs() const {
  if (!mStream) return 0;
  auto result = mStream->calculateLatencyMillis();
  // result is a ResultWithValue<double>; only return the value when the
  // underlying calculation succeeded (some streams report ErrorUnimplemented
  // when the hardware can't sample timestamps).
  return result ? (int32_t)result.value() : 0;
}

oboe::DataCallbackResult OboeImplementation::onAudioReady(oboe::AudioStream* /*stream*/,
                                                          void* audioData, int32_t numFrames) {
  YSE::INTERNAL::enableFlushToZero();
  // Name Oboe's callback thread, once per thread (issue #1259), as paCallback does.
  YSE::INTERNAL::nameForeignThreadOnce(YSE::INTERNAL::AUDIO_THREAD_NAME);
  // Issue #82: our own callback wall-clock measurement, mirroring the
  // PortAudio path so system::cpuLoad() reports a consistent number
  // across backends.
  const auto cbStart = std::chrono::steady_clock::now();
  ++callbacksSinceLastUpdate;

  float* dest = static_cast<float*>(audioData);

  if (!YSE::DEVICE::Manager().doOnCallback(numFrames)) {
    std::memset(dest, 0, sizeof(float) * numFrames * numChannels);
    updateCpuLoadEma(cbStart, numFrames);
    return oboe::DataCallbackResult::Continue;
  }

  UInt pos = 0;
  const UInt totalFrames = (UInt)numFrames;
  auto& master = YSE::DEVICE::Manager().getMaster();
  auto& out = master.GetBuffers();
  // The stream was opened with the master's width at the time, and the layout
  // can change under it: system::openDevice() sets the requested layout on this
  // single-device backend without reopening (issue #1028). Read only the mix
  // channels that exist and write silence to the stream channels past them.
  const int mixChannels = (int)out.size();
  const int copyChannels = mixChannels < numChannels ? mixChannels : numChannels;
  const int silentChannels = numChannels - copyChannels;

  while (pos < totalFrames) {
    if (bufferPos == YSE::STANDARD_BUFFERSIZE) {
      YSE::DEVICE::Manager().renderOneBlock();
      bufferPos = 0;
    }

    UInt size = (totalFrames - pos) > (YSE::STANDARD_BUFFERSIZE - bufferPos)
                    ? (YSE::STANDARD_BUFFERSIZE - bufferPos)
                    : (totalFrames - pos);

    for (int i = 0; i < copyChannels; i++) {
      sourceChannels[i] = out[i].getPtr() + bufferPos;
    }

    UInt l = size;
    while (l--) {
      for (int i = 0; i < copyChannels; i++) {
        *dest++ = *sourceChannels[i]++;
      }
      for (int i = 0; i < silentChannels; i++) {
        *dest++ = 0.f;
      }
    }

    bufferPos += size;
    pos += size;
  }

  updateCpuLoadEma(cbStart, numFrames);
  return oboe::DataCallbackResult::Continue;
}

void OboeImplementation::updateCpuLoadEma(std::chrono::steady_clock::time_point cbStart,
                                          int32_t numFrames) {
  const auto cbEnd = std::chrono::steady_clock::now();
  const double elapsedSec = std::chrono::duration<double>(cbEnd - cbStart).count();
  const double bufferSec = double(numFrames) / double(YSE::SAMPLERATE);
  if (bufferSec <= 0.0) return;

  const float sample = float(elapsedSec / bufferSec);
  const float alpha = float(1.0 - std::exp(-bufferSec / kCpuLoadTau));
  const float prev = cpuLoadEma.load(std::memory_order_relaxed);
  cpuLoadEma.store(prev + alpha * (sample - prev), std::memory_order_relaxed);
}

void OboeImplementation::onErrorAfterClose(oboe::AudioStream* /*stream*/, oboe::Result error) {
  // Oboe has already closed the stream by the time this fires (vs. onErrorBeforeClose).
  // Headphone unplug / USB device removal trips Disconnected; transparently rebuild.
  //
  // This runs on Oboe's error thread. It must NOT touch mStream, allocate
  // (openStream does `new float*[]`), or write the plain members the audio
  // callback reads — doing so raced a concurrent close()/pause() from the main
  // thread (issue #200). Only flag the request; serviceReconnect() performs the
  // reopen from the main-thread update path.
  if (error == oboe::Result::ErrorDisconnected) {
    YSE::INTERNAL::LogImpl().emit(YSE::E_DEBUG, "Oboe: stream disconnected, reconnect requested");
    reconnectRequested = true;
  }
}

bool OboeImplementation::serviceReconnect() {
  // Runs on the main-thread update path (system::update via the device manager),
  // never the Oboe error thread. Because close()/pause()/resume() are also
  // driven from that thread, rebuilding here serialises the reopen with them —
  // closing the cross-thread race the error-thread reopen had (issue #200).
  if (!reconnectRequested.exchange(false)) return false;
  mStream.reset();
  return openStream(numChannels);
}

#endif
