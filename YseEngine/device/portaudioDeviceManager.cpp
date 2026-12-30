/*
  ==============================================================================

    portaudioDeviceManager.cpp
    Created: 27 Jul 2016 5:20:20pm
    Author:  yvan

  ==============================================================================
*/

#if PORTAUDIO_BACKEND

#include "portaudioDeviceManager.h"
#include "internalHeaders.h"
#include "internal/denormalGuard.h"
#include "internal/threadName.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#ifdef __WINDOWS__
#include "pa_asio.h"
#endif

namespace {
  // Time constant for the cpuLoad EMA, in seconds. ~1 s means the reading
  // settles within a few seconds and isn't dominated by per-callback jitter.
  constexpr double kCpuLoadTau = 1.0;
} // namespace

UInt YSE::SAMPLERATE = 48000;

YSE::DEVICE::managerObject& YSE::DEVICE::Manager() {
  static managerObject d;
  return d;
}

YSE::DEVICE::managerObject::managerObject()
  : stream(nullptr),
    bufferPos(STANDARD_BUFFERSIZE),
    initDone(false),
    open(false),
    started(false),
    callbacksSinceLastUpdate(0) {}

YSE::DEVICE::managerObject::~managerObject() {
  close();
  terminate();
}

int YSE::DEVICE::managerObject::paCallback(const void* /*input*/
                                           ,
                                           void* output, unsigned long numSamples,
                                           const PaStreamCallbackTimeInfo* /*timeInfo*/
                                           ,
                                           PaStreamCallbackFlags /*statusFlags*/
                                           ,
                                           void* userData) {
  YSE::INTERNAL::enableFlushToZero();
  // Name PortAudio's callback thread for the host's per-thread CPU view (issue
  // #1259). Once per thread; a TLS load and a branch on every later callback.
  YSE::INTERNAL::nameForeignThreadOnce(YSE::INTERNAL::AUDIO_THREAD_NAME);
  // cpuLoad() reports a wall-clock ratio (time in callback / buffer period),
  // EMA-smoothed. We time it ourselves with steady_clock rather than reading
  // Pa_GetStreamCpuLoad so the Oboe path can report a comparable number
  // (PortAudio's number doesn't exist on the Android backend).
  const auto cbStart = std::chrono::steady_clock::now();
  YSE::DEVICE::managerObject* manager = (YSE::DEVICE::managerObject*)userData;
  manager->callbacksSinceLastUpdate++;

  // PortAudio is opened with paFramesPerBufferUnspecified — capture whatever
  // framesPerBuffer the backend negotiated on the first callback so the live
  // getter can report it. Relaxed: any callback after the first will overwrite
  // with the same value when the device is stable.
  if (manager->activeBufferSize.load(std::memory_order_relaxed) == 0) {
    manager->activeBufferSize.store((int)numSamples, std::memory_order_release);
  }

  // `output` holds one plane per stream channel, and the mixer layout need not
  // match it (issue #1028): openDevice() changes the layout only after the new
  // stream has started, and init() opens every output of the default device
  // under a stereo layout. Copy the channels both have and silence the rest of
  // the stream; never index past its array. Both counts are stable for the
  // whole callback — the master is only resized in doOnCallback() below.
  const UInt streamChannels = (UInt)manager->streamChannels.load(std::memory_order_acquire);

  if (!manager->doOnCallback(numSamples)) {
    // Nothing to render, but the callback still owns the whole output buffer:
    // PortAudio does not guarantee it arrives silent (issue #1029). The Oboe
    // backend zeroes it on the same path.
    for (UInt i = 0; i < streamChannels; i++) {
      std::fill_n(((Flt**)output)[i], numSamples, 0.f);
    }
    manager->updateCpuLoadEma(cbStart, numSamples);
    return 0;
  }

  const UInt mixChannels = (UInt)manager->master->out.size();
  const UInt copyChannels = mixChannels < streamChannels ? mixChannels : streamChannels;

  UInt pos = 0;
  while (pos < static_cast<UInt>(numSamples)) {
    if (manager->bufferPos == STANDARD_BUFFERSIZE) {
      manager->renderOneBlock();
      manager->bufferPos = 0;
    }

    UInt size = (numSamples - pos) > (STANDARD_BUFFERSIZE - manager->bufferPos)
                    ? (STANDARD_BUFFERSIZE - manager->bufferPos)
                    : ((UInt)numSamples - pos);

    for (UInt i = copyChannels; i < streamChannels; i++) {
      std::fill_n(((Flt**)output)[i] + pos, size, 0.f);
    }

    for (UInt i = 0; i < copyChannels; i++) {
      UInt l = size;
      Flt* ptr1 = ((Flt**)output)[i] + pos;
      Flt* ptr2 = manager->master->out[i].getPtr() + manager->bufferPos;

      for (; l > 7; l -= 8, ptr1 += 8, ptr2 += 8) {
        ptr1[0] = ptr2[0] < -1.f ? -1.f : ptr2[0] > 1.f ? 1.f : ptr2[0];
        ptr1[1] = ptr2[1] < -1.f ? -1.f : ptr2[1] > 1.f ? 1.f : ptr2[1];
        ptr1[2] = ptr2[2] < -1.f ? -1.f : ptr2[2] > 1.f ? 1.f : ptr2[2];
        ptr1[3] = ptr2[3] < -1.f ? -1.f : ptr2[3] > 1.f ? 1.f : ptr2[3];
        ptr1[4] = ptr2[4] < -1.f ? -1.f : ptr2[4] > 1.f ? 1.f : ptr2[4];
        ptr1[5] = ptr2[5] < -1.f ? -1.f : ptr2[5] > 1.f ? 1.f : ptr2[5];
        ptr1[6] = ptr2[6] < -1.f ? -1.f : ptr2[6] > 1.f ? 1.f : ptr2[6];
        ptr1[7] = ptr2[7] < -1.f ? -1.f : ptr2[7] > 1.f ? 1.f : ptr2[7];
      }
      while (l--) {
        *ptr1++ = *ptr2 < -1.f ? -1.f : *ptr2 > 1.f ? 1.f : *ptr2;
        ptr2++;
      }
    }
    manager->bufferPos += size;
    pos += size;
  }

  manager->updateCpuLoadEma(cbStart, numSamples);
  return 0;
}

void YSE::DEVICE::managerObject::updateCpuLoadEma(std::chrono::steady_clock::time_point cbStart,
                                                  unsigned long numSamples) {
  const auto cbEnd = std::chrono::steady_clock::now();
  const double elapsedSec = std::chrono::duration<double>(cbEnd - cbStart).count();
  const double bufferSec = double(numSamples) / double(SAMPLERATE);
  if (bufferSec <= 0.0) return;

  const float sample = float(elapsedSec / bufferSec);
  // First-order EMA with tau ≈ kCpuLoadTau. alpha = 1 - exp(-dt/tau) keeps
  // the smoothing time constant stable regardless of buffer size.
  const float alpha = float(1.0 - std::exp(-bufferSec / kCpuLoadTau));
  const float prev = cpuLoadEma.load(std::memory_order_relaxed);
  cpuLoadEma.store(prev + alpha * (sample - prev), std::memory_order_relaxed);
}

Bool YSE::DEVICE::managerObject::init(bool openDevice) {
  // Offline init skips Pa_Initialize entirely.  On Linux runners without
  // audio hardware (bare GHA Ubuntu), Pa_Initialize probes ALSA/JACK and
  // either hangs or leaves the runner in a state that takes the VM down
  // ~20 s later — even though no PortAudio stream is ever opened.
  // Skipping it is safe: openDevice / addCallback / openStream are the
  // only callers of PortAudio APIs downstream, and they're all gated on
  // openDevice as well.
  if (!openDevice) {
    return deviceManager::init(false);
  }

  if (!initDone) {
    err = Pa_Initialize();
    if (err != paNoError) {
      audioDeviceError(err);
      return false;
    }
    initDone = true;
  }

  deviceManager::init(true);
  return true;
}

Bool YSE::DEVICE::managerObject::addCallback() {
  // Every failure below reports false and leaves no stream open (issue #973).
  // system::init() used to ignore this path's outcome entirely, so a host with
  // no output device — or one held exclusively by another application — got a
  // successful init() and silence.
  //
  // setup with default device
  PaStreamParameters params;
  params.device = Pa_GetDefaultOutputDevice();
  if (params.device == paNoDevice) {
    INTERNAL::LogImpl().emit(E_WARNING, "No default audio output device found.");
    return false;
  }
  const PaDeviceInfo* info = Pa_GetDeviceInfo(params.device);
  // Not every output the device advertises (issue #1214): on a PipeWire
  // desktop the default device is ALSA's `default` PCM, which reports 128.
  // The stream takes what CT_AUTO would use of the device — all of a 5.1 or
  // 7.1 default, so a host that sets that layout later still reaches every
  // speaker — or the current layout's outputs when that is wider (a
  // CT_CUSTOM layout on resume(), the layout a reconnect falls back from),
  // never more than the device has. A layout wider than the device is
  // narrowed to it below (issue #1028).
  const Int deviceOutputs = info->maxOutputChannels;
  const Int layoutOutputs = (Int)CHANNEL::Manager().getNumberOfOutputs();
  params.channelCount = std::max(CHANNEL::managerObject::outputsForLayout(CT_AUTO, deviceOutputs),
                                 std::min(layoutOutputs, deviceOutputs));
  params.sampleFormat = paFloat32 | paNonInterleaved;
  params.suggestedLatency = info->defaultHighOutputLatency;
#if defined(PA_USE_ASIO)
  if (Pa_GetHostApiInfo(info->hostApi)->type == paASIO) {
    long min, max, pref;
    PaAsio_GetAvailableLatencyValues(params.device, &min, &max, &pref, NULL);
    params.suggestedLatency = pref;
  }
#endif
  params.hostApiSpecificStreamInfo = nullptr;
  // Session-locked: once the lock is set at the end of system::initShared(),
  // SAMPLERATE cannot change (pause()/resume() cycles reopen the stream at
  // the already-negotiated rate below). The write is skipped while locked so
  // SAMPLERATE-derived caches (LFO tables, reverb tunings, ADSR breakpoints)
  // stay coherent. Before the lock, an application-requested rate (issue
  // #646) takes precedence over the device default; the negotiated result
  // stays authoritative via the refusal fallback after Pa_OpenStream.
  const UInt deviceDefault = (UInt)info->defaultSampleRate;
  if (!INTERNAL::Global().isSampleRateLocked()) {
    const UInt requested = getRequestedSampleRate();
    SAMPLERATE = requested != 0 ? requested : deviceDefault;
  }

  err = Pa_OpenStream(&stream, NULL, &params, SAMPLERATE, paFramesPerBufferUnspecified, paNoFlag,
                      paCallback, this);

  // A refused requested rate is a log line plus the negotiated fallback, not
  // an error (issue #646). Only before the session lock: a locked SAMPLERATE
  // must not change, so a resume()-time failure falls through to the error
  // path below as before.
  if (err != paNoError && !INTERNAL::Global().isSampleRateLocked() && SAMPLERATE != deviceDefault) {
    INTERNAL::LogImpl().emit(E_WARNING, "Requested sample rate " + std::to_string(SAMPLERATE) +
                                            " Hz refused by the audio device; falling back to " +
                                            std::to_string(deviceDefault) + " Hz");
    SAMPLERATE = deviceDefault;
    err = Pa_OpenStream(&stream, NULL, &params, SAMPLERATE, paFramesPerBufferUnspecified, paNoFlag,
                        paCallback, this);
  }

  if (err != paNoError) {
    audioDeviceError(err);
    return false;
  } else
    open = true;

  // Cache the negotiated output latency in samples for the live API.
  if (const PaStreamInfo* sinfo = Pa_GetStreamInfo(stream)) {
    activeOutputLatencySamples.store((int)(sinfo->outputLatency * (double)SAMPLERATE),
                                     std::memory_order_release);
  }

  // The stream is no wider than the layout (issue #1214). Bring a wider layout
  // down to it — a mono default under init()'s stereo layout, or the default
  // device a reconnect falls back to (issue #1027) — so the mix is rendered
  // for the outputs that exist (issue #1028).
  fitLayoutToOutputs(params.channelCount);
  setStreamChannels(params.channelCount);

  // SAMPLERATE is settled, and no callback runs yet (issue #1648).
  REVERB::Manager().prepareSampleRate();

  err = Pa_StartStream(stream);
  if (err != paNoError) {
    audioDeviceError(err);
    // Opened but never started: no callback will ever run, so do not leave
    // the live getters reporting a rate and latency for it. close() releases
    // the stream and zeroes them.
    close();
    return false;
  } else
    started = true;

  // The stream is running but has not delivered a callback yet — that takes
  // another 15-70 ms on Windows (issue #681). Tell the watchdog in
  // system::update() a new stream came up so it does not read the start-up
  // window as a stalled device.
  notifyStreamStarted();

  {
    std::string hostName = Pa_GetHostApiInfo(Pa_GetDeviceInfo(params.device)->hostApi)->name;
    activeDeviceName = info->name;
    activeDeviceHost = hostName;
    INTERNAL::LogImpl().emit(E_DEBUG,
                             "Audio device: " + hostName + " @ " + std::to_string(SAMPLERATE) +
                                 " Hz" + ", suggested latency " +
                                 std::to_string((int)(params.suggestedLatency * 1000)) + " ms");
  }
  return true;
}

void YSE::DEVICE::managerObject::close() {
  if (started) {
    err = Pa_StopStream(stream);
    if (err != paNoError) {
      audioDeviceError(err);
    }
    started = false;
  }

  if (open) {
    err = Pa_CloseStream(stream);
    if (err != paNoError) {
      audioDeviceError(err);
    }
    open = false;
  }

  // No active device — the live getters report 0 until the next open.
  activeBufferSize.store(0, std::memory_order_release);
  activeOutputLatencySamples.store(0, std::memory_order_release);
  cpuLoadEma.store(0.f, std::memory_order_relaxed);
  activeDeviceName.clear();
  activeDeviceHost.clear();

  // The stream is very unlikely to have stopped on a block boundary, so
  // bufferPos is left pointing part-way into the last block paCallback
  // rendered. It is process-global manager state and survives close(), and the
  // next stream's first callback resumes from it: it copies the tail of that
  // stale block — up to STANDARD_BUFFERSIZE-1 samples of pre-close audio —
  // before rendering anything for the new session. Resetting it to
  // STANDARD_BUFFERSIZE makes the first callback after every open render a
  // fresh block, which is what the Oboe backend already does explicitly
  // (oboeImplementation.cpp's openStream) and what the constructor's initial
  // value means. Part of the same "no active device" reset as the atomics
  // above; it was simply missed (issue #717).
  //
  // Safe to write here: close() runs on the control thread and only after
  // Pa_StopStream/Pa_CloseStream have returned, so no callback can be in
  // flight — the same reason the stores above are unsynchronised with it.
  bufferPos = STANDARD_BUFFERSIZE;
}

void YSE::DEVICE::managerObject::terminate() {
  if (initDone) {
    err = Pa_Terminate();
    if (err != paNoError) {
      audioDeviceError(err);
    }
    initDone = false;
  }
}

void YSE::DEVICE::managerObject::pause() {
  close();
}

void YSE::DEVICE::managerObject::resume() {
  (void)reopenDevice(false);
}

void YSE::DEVICE::managerObject::rememberOpenedDevice(const std::string& name,
                                                      const std::string& host, int id, int channels,
                                                      int bufferSize) {
  hasOpenedDevice = true;
  openedName = name;
  openedHost = host;
  openedID = id;
  openedChannels = channels;
  openedBufferSize = bufferSize;
}

void YSE::DEVICE::managerObject::forgetOpenedDevice() {
  hasOpenedDevice = false;
  openedName.clear();
  openedHost.clear();
  openedID = paNoDevice;
  openedChannels = 0;
  openedBufferSize = 0;
}

PaDeviceIndex YSE::DEVICE::managerObject::findOpenedDevice() const {
  // By name and host, not by index alone: a refreshDevices() restarts the
  // backend and an index can then name a different device (issue #1026). The
  // remembered index is tried first only because it is usually still right.
  const auto matches = [this](PaDeviceIndex i) {
    const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
    if (info == nullptr || info->maxOutputChannels <= 0) return false;
    const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(info->hostApi);
    return hostInfo != nullptr && openedName == info->name && openedHost == hostInfo->name;
  };
  if (matches(openedID)) return openedID;
  // Negative while the backend is not running, which skips the loop.
  const PaDeviceIndex count = Pa_GetDeviceCount();
  for (PaDeviceIndex i = 0; i < count; ++i) {
    if (matches(i)) return i;
  }
  return paNoDevice;
}

void YSE::DEVICE::managerObject::fitLayoutToOutputs(int outputs) {
  // Only ever narrows: a layout narrower than the device is the host's choice
  // (stereo on an 8-output interface), and paCallback() silences the outputs
  // it leaves unused.
  if (outputs > 0 && CHANNEL::Manager().getNumberOfOutputs() > (UInt)outputs) {
    CHANNEL::Manager().setChannelConf(CT_AUTO, outputs);
  }
}

YSE::DEVICE::deviceManager::reopenOutcome
YSE::DEVICE::managerObject::reopenDevice(bool fallbackToDefault) {
  // A session that never chose a device runs on the default one, so reopening
  // the default is reopening its own device.
  if (!hasOpenedDevice) return addCallback() ? reopenOutcome::opened : reopenOutcome::failed;

  // The device the host opened, with the channel count and buffer size it
  // asked for (issue #1027). This used to go straight to addCallback(), so a
  // dropout moved a session on an external interface onto the default device.
  // The rate is the locked session rate, so no request is passed.
  const PaDeviceIndex id = findOpenedDevice();
  if (id != paNoDevice && openStream(id, openedChannels, openedBufferSize, 0)) {
    openedID = id;
    return reopenOutcome::opened;
  }

  const std::string which = "\"" + openedName + "\" (" + openedHost + ")";
  if (!fallbackToDefault) {
    INTERNAL::LogImpl().emit(E_WARNING, "Could not reopen audio device " + which +
                                            "; not falling back to the default device.");
    return reopenOutcome::failed;
  }
  INTERNAL::LogImpl().emit(E_WARNING, "Could not reopen audio device " + which +
                                          "; falling back to the default output device.");

  // The mixer still has the layout of the device that is gone. addCallback()
  // narrows it to the default device's outputs when it is wider (issue #1028).
  return addCallback() ? reopenOutcome::fellBack : reopenOutcome::failed;
}

unsigned int YSE::DEVICE::managerObject::GetCallbacksSinceLastUpdate() {
  // Atomically read-and-reset so a callback increment landing between the read
  // and the store isn't erased (issue #198). A lost increment could otherwise
  // make this return 0 and feed a spurious "device stalled" reading into
  // system::update(). Matches the Oboe path's exchange(0).
  return callbacksSinceLastUpdate.exchange(0);
}

int YSE::DEVICE::managerObject::latencyToSamples(int channels, double seconds, double sampleRate) {
  // A direction without channels: the host API's figure is no latency of
  // anything (issue #1397).
  if (channels <= 0) return 0;
  // The negated comparisons also reject NaN.
  if (!(seconds > 0.0) || !(sampleRate > 0.0)) return 0;
  const double samples = std::round(seconds * sampleRate);
  if (!(samples < (double)std::numeric_limits<int>::max())) return 0;
  return (int)samples;
}

void YSE::DEVICE::managerObject::updateDeviceList() {
  devices.clear();
  // The defaults belong to the enumeration they came from. A re-scan that
  // finds no default output (the device was unplugged since, issue #1026) or
  // fails outright must not keep reporting the previous one.
  defaultTypeName.clear();
  defaultDeviceName.clear();

  Int count = Pa_GetDeviceCount();
  if (count < 0) {
    audioDeviceError(count);
    return;
  }

  for (Int i = 0; i < count; i++) {
    const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
    const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(info->hostApi);
    YSE::device d;

    d.setID(i);
    d.setName(info->name);
    d.setTypeName(hostInfo->name);

    for (Int j = 0; j < info->maxInputChannels; j++) {
      d.addInputChannelName(std::string("in ") + std::to_string(j + 1));
    }

    for (Int j = 0; j < info->maxOutputChannels; j++) {
      d.addOutputChannelName(std::string("out ") + std::to_string(j + 1));
    }

    // Seconds from PortAudio, samples on the descriptor (issue #1215). A bare
    // (Int) cast truncated every real latency to 0 and let ALSA's -1 "no
    // channels in this direction" sentinel through as a latency. A direction
    // without channels reads 0 on every host API, not only ALSA: MME and
    // DirectSound report a positive default there (issue #1397).
    d.setInputLatency(latencyToSamples(info->maxInputChannels, info->defaultLowInputLatency,
                                       info->defaultSampleRate));
    d.setOutputLatency(latencyToSamples(info->maxOutputChannels, info->defaultLowOutputLatency,
                                        info->defaultSampleRate));
    d.addAvailableSampleRate((Int)info->defaultSampleRate);

    devices.push_back(d);
  }

  const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(Pa_GetDefaultHostApi());
  if (hostInfo != nullptr) defaultTypeName = hostInfo->name;

  const PaDeviceInfo* deviceInfo = Pa_GetDeviceInfo(Pa_GetDefaultOutputDevice());
  if (deviceInfo != nullptr) {
    defaultDeviceName = deviceInfo->name;
  }
}

Bool YSE::DEVICE::managerObject::refreshDevices() {
  // Enumerate without opening a stream (issue #1026). Until this existed the
  // list was only filled by init(), so a host that wanted to resolve a stored
  // device before opening anything had to open the default device first.
  //
  // PortAudio enumerates once, in Pa_Initialize, and Pa_GetDeviceCount() keeps
  // answering from that snapshot. So with the backend running and no stream
  // open, it is restarted: that is the only way it sees a device plugged in or
  // removed since it started. Safe because nothing holds a PortAudio object
  // here — `open` covers a stream that was opened but never started, too — and
  // addCallback() / openDevice() resolve their device afresh on every open.
  //
  // With a stream open the backend is left alone, since a restart would close
  // it. The list is re-read from the snapshot, which is all PortAudio offers
  // without closing the stream.
  if (initDone && !open) terminate();

  if (!initDone) {
    // Not gated on the session kind: unlike init(false), this is an explicit
    // request to reach the hardware, so it is allowed to start the backend an
    // offline session deliberately left down. That also makes openDevice()
    // work on an offline session in a process that never ran init() (#972).
    err = Pa_Initialize();
    if (err != paNoError) {
      audioDeviceError(err);
      devices.clear();
      defaultTypeName.clear();
      defaultDeviceName.clear();
      return false;
    }
    initDone = true;
  }

  updateDeviceList();
  return true;
}

Bool YSE::DEVICE::managerObject::openDevice(const YSE::deviceSetup& object, Int outputs) {
  // Every early return below reports false: nothing was opened, so the caller
  // must not reconfigure the mixer for this setup (issue #665).
  //
  // Fail closed on a setup that names no output device (issue #661).
  // deviceSetup's constructor leaves `out` null and nothing forces setOutput(),
  // so a host that only sets a sample rate and a buffer size reaches here with
  // nothing to open — getOutputChannels(), which system::openDevice() sized
  // `outputs` from, already guards the same pointer. Checked ahead of the initDone gate because a
  // malformed request is a caller error whatever state the backend is in, and ahead of close()
  // because refusing a request must not tear down a stream that is currently running fine.
  if (object.out == nullptr) {
    INTERNAL::LogImpl().emit(E_WARNING,
                             "Cannot open a device: the device setup has no output device.");
    return false;
  }

  // Nothing to open on the offline engine either — init(false) skips
  // Pa_Initialize on purpose, so there is no stream and no layout to follow.
  // The backend is deliberately not brought up on demand here (issue #972):
  // the device a caller names comes from a device list, and only init() or
  // refreshDevices() enumerate one — both of which start the backend (issue
  // #1026). initOffline() stays free of Pa_Initialize, which hangs bare
  // headless runners. Say so rather than failing silently.
  if (!initDone) {
    INTERNAL::LogImpl().emit(E_WARNING,
                             "Cannot open a device: the audio backend is not running. Call "
                             "System().refreshDevices() to start it and enumerate the devices "
                             "before opening one on an initOffline() session.");
    return false;
  }

  // Pa_GetDeviceInfo() returns NULL for any index outside
  // [0, Pa_GetDeviceCount()) — paNoDevice (-1) included, and equally an ID from
  // a device list that has been re-enumerated since (a device unplugged between
  // updateDeviceList() and here). addCallback() already refuses the same way on
  // Pa_GetDefaultOutputDevice() == paNoDevice; this is the same convention.
  // Queried before close() so a refusal leaves the running stream alone.
  const int deviceID = object.out->getID();
  const PaDeviceInfo* info = Pa_GetDeviceInfo(deviceID);
  if (info == nullptr) {
    INTERNAL::LogImpl().emit(E_AUDIODEVICE, "no device with index " + std::to_string(deviceID) +
                                                " on this system, no stream opened.");
    return false;
  }

  const UInt requested = object.sampleRate > 0.0 ? (UInt)std::lround(object.sampleRate) : 0u;
  // `outputs`, not every output the device has: a PCM such as ALSA's
  // `default` on PipeWire advertises 128, and a stereo layout opened all of
  // them (issue #1214).
  if (!openStream(deviceID, outputs, object.bufferSize, requested)) return false;

  // Remembered by what the backend calls the device rather than by what the
  // descriptor says, which a host may have built by hand: reopenDevice() looks
  // it up again by these names (issue #1027).
  const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(info->hostApi);
  rememberOpenedDevice(info->name, hostInfo != nullptr ? hostInfo->name : "", deviceID, outputs,
                       object.bufferSize);
  return true;
}

Bool YSE::DEVICE::managerObject::openStream(int deviceID, int channels, int bufferSize,
                                            UInt requested) {
  const PaDeviceInfo* info = Pa_GetDeviceInfo(deviceID);
  if (info == nullptr) return false;

  close();

  PaStreamParameters params;
  params.device = deviceID;
  params.channelCount = channels;
  params.sampleFormat = paFloat32 | paNonInterleaved;
  params.suggestedLatency = info->defaultHighOutputLatency;
#if defined(PA_USE_ASIO)
  if (Pa_GetHostApiInfo(info->hostApi)->type == paASIO) {
    long min, max, pref;
    PaAsio_GetAvailableLatencyValues(params.device, &min, &max, &pref, NULL);
    params.suggestedLatency = pref;
  }
#endif
  params.hostApiSpecificStreamInfo = nullptr;
  // See note at the addCallback() writer above.
  //
  // The rate the setup asks for (deviceSetup::setSampleRate, 0 = no request)
  // used to be dropped on the floor here (issue #971). It follows the same
  // session-lock rules as requestSampleRate() (#646): a running session keeps
  // its rate, so a differing request is refused with a log line and the stream
  // opens at the session rate; with no session rate locked, the request takes
  // precedence over the device default, and a device that refuses it falls
  // back to its default rate, as in addCallback().
  //
  // The locked session rate need not be the device's default rate (issue
  // #972): an initOffline() session runs at the requested rate or 48 kHz, and
  // a device session at whatever the first device agreed to. The stream is
  // asked for the session rate; a device that refuses it is reported below
  // and nothing opens. This used to be a debug assert that the two matched.
  const UInt deviceDefault = (UInt)info->defaultSampleRate;
  if (INTERNAL::Global().isSampleRateLocked()) {
    if (requested != 0 && requested != SAMPLERATE) {
      INTERNAL::LogImpl().emit(
          E_WARNING, "Requested device sample rate " + std::to_string(requested) +
                         " Hz ignored: the session runs at " + std::to_string(SAMPLERATE) +
                         " Hz. Call System().requestSampleRate() before init() "
                         "to change it.");
    }
  } else {
    SAMPLERATE = requested != 0 ? requested : deviceDefault;
  }

  const unsigned long framesPerBuffer =
      bufferSize == 0 ? paFramesPerBufferUnspecified : static_cast<unsigned long>(bufferSize);
  err = Pa_OpenStream(&stream, NULL, &params, SAMPLERATE, framesPerBuffer, paNoFlag, paCallback,
                      this);

  if (err != paNoError && !INTERNAL::Global().isSampleRateLocked() && SAMPLERATE != deviceDefault) {
    INTERNAL::LogImpl().emit(E_WARNING, "Requested sample rate " + std::to_string(SAMPLERATE) +
                                            " Hz refused by the audio device; falling back to " +
                                            std::to_string(deviceDefault) + " Hz");
    SAMPLERATE = deviceDefault;
    err = Pa_OpenStream(&stream, NULL, &params, SAMPLERATE, framesPerBuffer, paNoFlag, paCallback,
                        this);
  }

  if (err != paNoError && INTERNAL::Global().isSampleRateLocked() && SAMPLERATE != deviceDefault) {
    INTERNAL::LogImpl().emit(E_WARNING, "The audio device refused the session sample rate of " +
                                            std::to_string(SAMPLERATE) + " Hz (its default is " +
                                            std::to_string(deviceDefault) +
                                            " Hz). Call System().requestSampleRate() before "
                                            "init() or initOffline() to run the session at a "
                                            "rate the device accepts.");
  }

  if (err != paNoError) {
    audioDeviceError(err);
    return false;
  } else
    open = true;

  // Cache live device state. When the caller pinned a non-zero bufferSize we
  // can populate it immediately; otherwise the first paCallback captures it.
  if (bufferSize != 0) {
    activeBufferSize.store(bufferSize, std::memory_order_release);
  }
  if (const PaStreamInfo* sinfo = Pa_GetStreamInfo(stream)) {
    activeOutputLatencySamples.store((int)(sinfo->outputLatency * (double)SAMPLERATE),
                                     std::memory_order_release);
  }

  // system::openDevice() applies the requested layout only once this returns,
  // so the first callbacks still see the previous device's layout; paCallback()
  // clamps to this count (issue #1028). The layout is not narrowed here: after
  // openDevice() the caller sets it, and a reopen returns to the channel count
  // that layout was set for.
  setStreamChannels(channels);

  // As in addCallback() (issue #1648).
  REVERB::Manager().prepareSampleRate();

  err = Pa_StartStream(stream);
  if (err != paNoError) {
    audioDeviceError(err);
    // The stream exists but never started, so no callback will consume the
    // requested layout: report failure like any other refusal. Release it as
    // addCallback() does, so a reopen that falls back next does not open a
    // second stream over this one (issue #1027).
    close();
    return false;
  } else
    started = true;

  // Same start-up window as in addCallback() (issue #681).
  notifyStreamStarted();

  const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(info->hostApi);
  activeDeviceName = info->name;
  activeDeviceHost = hostInfo != nullptr ? hostInfo->name : "";
  return true;
}

void YSE::DEVICE::managerObject::audioDeviceError(PaError error) const {
  // Report the code that was passed in, not the `err` member. Every caller but
  // one passes `err` anyway, so this is a no-op for them; updateDeviceList()
  // passes Pa_GetDeviceCount()'s negative return, which used to be reported as
  // whatever `err` happened to hold at the time (issue #418).
  INTERNAL::LogImpl().emit(E_AUDIODEVICE, Pa_GetErrorText(error));
}

Flt YSE::DEVICE::managerObject::cpuLoad() {
  return cpuLoadEma.load(std::memory_order_relaxed);
}

double YSE::DEVICE::managerObject::getActiveSampleRate() const {
  // SAMPLERATE retains its last value across close(); gate on the open flag so
  // consumers see a clean "no device" → 0 transition.
  return open ? (double)SAMPLERATE : 0.0;
}

int YSE::DEVICE::managerObject::getActiveBufferSize() const {
  return activeBufferSize.load(std::memory_order_acquire);
}

int YSE::DEVICE::managerObject::getActiveOutputLatency() const {
  return activeOutputLatencySamples.load(std::memory_order_acquire);
}

#endif // PORTAUDIO_BACKEND
