/*
  ==============================================================================

    abstractDeviceManager.cpp
    Created: 27 Jul 2016 1:46:50pm
    Author:  yvan

  ==============================================================================
*/

#include "../internalHeaders.h"
#include "../dsp/routing/signalBus.hpp"
#include "../internal/denormalGuard.h"
#include "../patcher/patcherImplementation.h"
#include "../patcher/time/TimerThread.h"
#include "../patcher/voiceSource.h"
#include "../synth/sampleStream.h"

YSE::DEVICE::deviceManager::deviceManager()
  : master(nullptr), currentInputChannels(0), currentOutputChannels(2) {}

YSE::DEVICE::deviceManager::~deviceManager() {
  close();
}

Bool YSE::DEVICE::deviceManager::init(bool openDevice) {
  if (openDevice) updateDeviceList();
  return true;
}

bool YSE::DEVICE::deviceManager::doOnCallback(int numSamples) {
  if (master == nullptr) return false;
  // The callback can be on another thread each time that a device starts, and an
  // offline render on any (issue #1696).
  const INTERNAL::renderScheduler::drivingThread driving;

  // First, so that the managers below add nothing to a mix of another width, and
  // also without a sound. setChannelConf() has made all it needs (issue #1634).
  if (CHANNEL::Manager().layoutIsNew()) CHANNEL::Manager().changeChannelConf(master);

  if (INTERNAL::Global().takeUpdate()) {
    // update global objects
    // An offline render goes faster or slower than real time, so there the time is
    // what it rendered. Else the velocities, and so the doppler shift, would depend
    // on the speed of the machine (issue #1681).
    if (SYNTH::sampleStreamer::rendersOffline())
      INTERNAL::Time().updateOffline();
    else
      INTERNAL::Time().update();
    INTERNAL::ListenerImpl().update();
    SOUND::Manager().update();
    SYNTH::Manager().update();
    CHANNEL::Manager().update();
    REVERB::Manager().update();
    MIDI::Manager().update();
    SCALE::Manager().update();
    MOTIF::Manager().update();
    // TODO: check if we still have to release sounds (see old code)
  }
  INTERNAL::Time().addSamples(numSamples);

  // player and synth managers update all the time, because midi messages might come in
  // between two buffer updates and should have the least latency possible
  INTERNAL::DeviceTime().update();
  PLAYER::Manager().update((Flt)numSamples / (Flt)SAMPLERATE);
  // MIDI file playback is advanced every block too (issue #155) so events reach
  // the connected synths block-accurately, before the synths render this block.
  MIDI::Manager().updatePlayback(numSamples);

  if (SOUND::Manager().empty()) {
    // Nothing renders this callback, so renderOneBlock() will not tick the
    // domain clocks. They derive from the sample clock and must keep moving
    // whether or not a sound is playing (issue #249), so advance them here by
    // the whole callback.
    advanceDomainClocks(numSamples);
    // No channel publishes a peak without a rendered block, so the meters
    // would hold the last block's level for good (issue #1349). Silence them.
    CHANNEL::Manager().clearMeters();
    // No host processed a patcher insert either: end their render runs
    // (issue #1415).
    PATCHER::patcherImplementation::EndIdleInsertRuns();
    // And no sound rendered a synth (issue #1502).
    SYNTH::Manager().endBlock();
    return false;
  }

  return true;
}

void YSE::DEVICE::deviceManager::advanceDomainClocks(int numSamples) {
  // Domain clocks (issue #249) first, then the clip transports (issue #250),
  // so each transport reads its bound clock's freshly-updated beat window and
  // fires the note events that fall inside it.
  CLOCK::Manager().update((Flt)numSamples / (Flt)SAMPLERATE);
  CLIP::Manager().update();
}

void YSE::DEVICE::deviceManager::renderOneBlock() {
  const INTERNAL::renderScheduler::drivingThread driving; // as in doOnCallback()
  // Domain clocks advance per rendered block, not per device callback
  // (issue #944). A callback larger than one block renders several blocks back
  // to back; ticking the clocks once per callback put every beat deadline in
  // that callback into its first block, up to one device buffer early. Ticking
  // here keeps a patcher's beat waits (which it checks at the top of each
  // block) and the clip transports accurate to one block at any buffer size,
  // exactly as renderOffline() always was.
  advanceDomainClocks(STANDARD_BUFFERSIZE);
  // The named signal buses' block clock (issue #1136), between blocks: a
  // receiver reads what a sender in another patcher wrote in the block before
  // this one, whichever render thread gets to either first.
  DSP::signalBus::advance();
  CHANNEL::Manager().render(*master);
  // Every render worker has left the block. A patcher insert no host
  // processed in it ends its render run, as a sound's dsp() ends its
  // patcher's on a block it does not render (issue #1415).
  PATCHER::patcherImplementation::EndIdleInsertRuns();
  // A synth whose sound is paused, stopped or virtual was not rendered: it
  // follows its keys and controllers here (issue #1502).
  SYNTH::Manager().endBlock();
}

void YSE::DEVICE::deviceManager::renderOffline(int blocks) {
  // Nothing waits for the sound, so a sampler can wait for the disk (issue #1477).
  const SYNTH::sampleStreamer::offlineRender render;
  INTERNAL::Global().renderer().continueOrder();
  for (int i = 0; i < blocks; ++i) {
    // And for what the background pool was asked before this block, so that the block
    // that has the result does not depend on the speed of the machine (issue #1684).
    // What a patch asks for in the block is waited for there.
    INTERNAL::Global().awaitSlowJobs();
    if (INTERNAL::Global().needsUpdate()) PATCHER::voiceSource::UpdateOffline();
    {
      // As a device callback and the render workers do. Else the output would depend
      // on which thread renders a tail that decays into denormals. The thread is the
      // host's, so its mode comes back after the block (issue #1744).
      const INTERNAL::flushToZeroScope flush;
      if (doOnCallback(STANDARD_BUFFERSIZE)) renderOneBlock();
    }
    // What a .metro does in the time of this block is heard in the next one, as on a
    // device, where another thread runs it meanwhile (issue #1685). The pool first
    // ends what it has: a patch that goes, for one, stops its timers there.
    const auto settle = [] { INTERNAL::Global().awaitSlowJobs(); };
    settle();
    PATCHER::TimerThread().AdvanceOffline(STANDARD_BUFFERSIZE, settle);
  }
}

void YSE::DEVICE::deviceManager::setMaster(CHANNEL::implementationObject* ptr) {
  master = ptr;
}

YSE::CHANNEL::implementationObject& YSE::DEVICE::deviceManager::getMaster() {
  return *master;
}

const std::vector<YSE::device>& YSE::DEVICE::deviceManager::getDeviceList() {
  return devices;
}

const std::string& YSE::DEVICE::deviceManager::getDefaultTypeName() {
  return defaultTypeName;
}

const std::string& YSE::DEVICE::deviceManager::getDefaultDeviceName() {
  return defaultDeviceName;
}
