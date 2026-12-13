#include "include/AudioProcessing.hpp"
#include "include/RingBuffer.hpp"
#include "include/constants.hpp"
#include "include/dr_wav.h"
#include "include/processAudio.hpp"
#include "modules/audio_processing/include/audio_processing.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using namespace webrtc;

namespace {

// A ring plus a count of the samples that did not fit.
struct SampleQueue {
  RingBuffer<int16_t, 16384> ring;
  std::atomic<uint64_t> dropped{0};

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
  size_t size() { return ring.size(); }
  uint64_t droppedCount() const {
    return dropped.load(std::memory_order_relaxed);
  }
};

} // namespace

class AudioBridge::Impl {

public:
  Impl(rtc::scoped_refptr<AudioProcessing> apm) : apm(apm) {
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

  ~Impl() { stop(); }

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

  void processingLoop() {
    while (running.load(std::memory_order_acquire)) {
      if (processAvailableFrames() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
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
  return impl->nearEndBuffer.push(sample, sampleCount);
}

int AudioBridge::pushFarEnd(const int16_t *sample, int sampleCount) {
  return impl->farEndBuffer.push(sample, sampleCount);
}

int AudioBridge::pushPlayback(const int16_t *sample, int sampleCount) {
  return impl->pbackBuffer.push(sample, sampleCount);
}

bool AudioBridge::popOutput(int16_t &out) {
  return impl->outputBuffer.pop(out);
}

bool AudioBridge::popPlayback(int16_t &out) {
  return impl->pbackBuffer.pop(out);
}

void AudioBridge::stop() { impl->stop(); }
void AudioBridge::start() { impl->start(); }
