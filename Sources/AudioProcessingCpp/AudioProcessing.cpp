#include "include/AudioProcessing.hpp"
#include "include/Realtime.hpp"
#include "include/RingBuffer.hpp"
#include "include/constants.hpp"
#include "include/dr_wav.h"
#include "include/processAudio.hpp"
#include "modules/audio_processing/include/audio_processing.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <dispatch/dispatch.h>
#include <memory>
#include <thread>

using namespace webrtc;

namespace {

// A ring plus a count of the samples that did not fit.
struct SampleQueue {
  RingBuffer<int16_t, 16384> ring;
  std::atomic<uint64_t> dropped{0}; // new samples lost: the queue was full
  std::atomic<uint64_t> skipped{0}; // old samples thrown away by trimTo

  int push(const int16_t *samples, int count) {
    if (!samples || count <= 0) {
      return 0;
    }
    int accepted = 0;
    // Stop at the first failure. If we kept trying, the consumer could free a
    // slot partway through and we would leave several gaps instead of one.
    while (accepted < count && ring.push(samples[accepted])) {
      accepted++;
    }
    if (accepted < count) {
      // Only a counter: it does not protect any other data.
      dropped.fetch_add(static_cast<uint64_t>(count - accepted),
                        std::memory_order_relaxed);
    }
    return accepted;
  }

  bool pop(int16_t &out) { return ring.pop(out); }

  // Consumer only. If more than `keep` samples are waiting, throw away the
  // oldest so that only the newest `keep` remain. Returns how many it threw
  // away.
  int trimTo(int keep) {
    const size_t waiting = ring.size();
    if (keep < 0 || waiting <= static_cast<size_t>(keep)) {
      return 0;
    }
    const size_t gone = ring.discardOldest(waiting - static_cast<size_t>(keep));
    skipped.fetch_add(gone, std::memory_order_relaxed);
    return static_cast<int>(gone);
  }
  uint64_t skippedCount() const {
    return skipped.load(std::memory_order_relaxed);
  }
  size_t size() { return ring.size(); }
  uint64_t droppedCount() const {
    return dropped.load(std::memory_order_relaxed);
  }
};

} // namespace

class AudioBridge::Impl {

public:
  Impl(rtc::scoped_refptr<AudioProcessing> apm)
      : apm(apm), workReady(dispatch_semaphore_create(0)) {
    streamConfig.set_num_channels(kNumChannels);
    streamConfig.set_sample_rate_hz(kSampleRate);
  }
  rtc::scoped_refptr<AudioProcessing> apm;

  StreamConfig streamConfig;

  SampleQueue nearEndBuffer; // Mic -> nearEnd -> AEC3
  SampleQueue farEndBuffer;  // Mixer tap -> farEnd -> AEC3
  SampleQueue outputBuffer;  // AEC3 -> output -> Sender
  SampleQueue pbackBuffer;   // Receiver -> pback -> speaker

  std::atomic<bool> running{false};
  std::atomic<bool> passthrough{false};
  std::thread worker;

  // The worker's "doorbell". Each push rings it (adds 1); the worker sleeps
  // until it has been rung. It's a semaphore, not a condition variable,
  // because the mic callback that rings it runs on the sound card's real-time
  // thread, which must never wait for a lock. Ringing a semaphore doesn't take
  // a lock, and a ring that comes before the worker starts waiting is counted,
  // not lost.
  // TODO(C++20): replace with std::counting_semaphore, see DISCOVERIES.md.
  dispatch_semaphore_t workReady;

  ~Impl() {
    stop();
    dispatch_release(workReady);
  }

  void ringDoorbell() { dispatch_semaphore_signal(workReady); }

  int processAvailableFrames() {
    int frames = 0;
    while (nearEndBuffer.size() >= kSamplesPerFrame &&
           farEndBuffer.size() >= kSamplesPerFrame) {
      array<int16_t, kSamplesPerFrame> nearEndArray{};
      array<int16_t, kSamplesPerFrame> farEndArray{};
      array<int16_t, kSamplesPerFrame> outputArray{};

      for (size_t i = 0; i < kSamplesPerFrame; i++) {
        nearEndBuffer.pop(nearEndArray[i]);
        farEndBuffer.pop(farEndArray[i]);
      }

      if (passthrough.load(std::memory_order_acquire)) {
        outputArray = nearEndArray;
      } else {
        process_audio(nearEndArray, farEndArray, outputArray, apm,
                      streamConfig);
      }

      outputBuffer.push(outputArray.data(), kSamplesPerFrame);
      frames++;
    }
    return frames;
  }

  // Event-driven: process whatever is ready, then sleep until a push rings
  // the doorbell. (It used to poll: check, sleep 1 ms, check again. macOS
  // sometimes woke it 10-25 ms late, so frames missed their slot.)
  void processingLoop() {
    // Run as a real-time thread, so the system wakes the worker on time
    // instead of whenever is convenient. A frame arrives every 10 ms and takes
    // about 0.1 ms to process; asking for 1 ms leaves room for catching up on
    // a few frames at once. It must be done within 5 ms, well before the next
    // frame is due.
    //
    // Real-time rules (see Realtime.hpp) hold in this loop: no locks, and the
    // frames are fixed-size arrays, so no memory is allocated per frame. One
    // exception: process_audio prints to std::cerr if WebRTC reports an error.
    // That only happens when something has already gone wrong.
    if (!makeThisThreadRealtime(10, 1, 5)) {
      std::fprintf(stderr, "AudioBridge: couldn't make the worker real-time; "
                           "it will run as an ordinary thread\n");
    }
    while (running.load(std::memory_order_acquire)) {
      processAvailableFrames();
      // The time limit is only a safety net, so a missed ring can't stall the
      // worker for good. Extra rings are harmless: the worker wakes, finds
      // nothing complete, and waits again.
      dispatch_semaphore_wait(
          workReady, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC));
    }
  }

  void start() {
    if (running.exchange(true, std::memory_order_acq_rel)) {
      return; // already running
    }
    worker = std::thread(&Impl::processingLoop, this);
  }
  void stop() {
    running.store(false, std::memory_order_release);
    ringDoorbell(); // wake the worker so it sees `running` is false
    if (worker.joinable()) {
      worker.join();
    }
  }
};

AudioBridge::AudioBridge() {
  // Set up apm
  AudioProcessing::Config config;
  config.gain_controller1.enabled = true;
  config.gain_controller1.mode =
      AudioProcessing::Config::GainController1::kAdaptiveDigital;
  config.gain_controller2.enabled = true;
  config.high_pass_filter.enabled = true;
  config.echo_canceller.enabled = true;
  config.noise_suppression.enabled = true;
  config.noise_suppression.level =
      AudioProcessing::Config::NoiseSuppression::kHigh;
  config.transient_suppression.enabled = true;

  rtc::scoped_refptr<AudioProcessing> apm(AudioProcessingBuilder().Create());
  apm->ApplyConfig(config);
  impl = std::make_shared<Impl>(apm);
}

AudioBridge::~AudioBridge() = default;

int AudioBridge::processFrame() {
  impl->processingLoop();
  return 0;
}

int AudioBridge::processAvailableFrames() {
  return impl->processAvailableFrames();
}

void AudioBridge::setPassthrough(bool enabled) {
  impl->passthrough.store(enabled, std::memory_order_release);
}

int AudioBridge::queuedNearEnd() {
  return static_cast<int>(impl->nearEndBuffer.size());
}

int AudioBridge::queuedFarEnd() {
  return static_cast<int>(impl->farEndBuffer.size());
}

int AudioBridge::queuedOutput() {
  return static_cast<int>(impl->outputBuffer.size());
}

int AudioBridge::queuedPlayback() {
  return static_cast<int>(impl->pbackBuffer.size());
}

uint64_t AudioBridge::droppedNearEnd() const {
  return impl->nearEndBuffer.droppedCount();
}

uint64_t AudioBridge::droppedFarEnd() const {
  return impl->farEndBuffer.droppedCount();
}

uint64_t AudioBridge::droppedOutput() const {
  return impl->outputBuffer.droppedCount();
}

uint64_t AudioBridge::droppedPlayback() const {
  return impl->pbackBuffer.droppedCount();
}

int AudioBridge::pushNearEnd(const int16_t *sample, int sampleCount) {
  const int pushed = impl->nearEndBuffer.push(sample, sampleCount);
  impl->ringDoorbell();
  return pushed;
}

int AudioBridge::pushFarEnd(const int16_t *sample, int sampleCount) {
  const int pushed = impl->farEndBuffer.push(sample, sampleCount);
  impl->ringDoorbell();
  return pushed;
}

int AudioBridge::pushPlayback(const int16_t *sample, int sampleCount) {
  return impl->pbackBuffer.push(sample, sampleCount);
}

bool AudioBridge::popOutput(int16_t &out) {
  return impl->outputBuffer.pop(out);
}

int AudioBridge::trimPlayback(int maxSamples) {
  return impl->pbackBuffer.trimTo(maxSamples);
}

uint64_t AudioBridge::skippedPlayback() const {
  return impl->pbackBuffer.skippedCount();
}

bool AudioBridge::popPlayback(int16_t &out) {
  return impl->pbackBuffer.pop(out);
}

void AudioBridge::stop() { impl->stop(); }
void AudioBridge::start() { impl->start(); }
