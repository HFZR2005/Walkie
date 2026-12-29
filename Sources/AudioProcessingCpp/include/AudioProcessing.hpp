#pragma once
#include <array>
#include <cstdint>
#include <memory>

using std::array;
using std::shared_ptr;

// Copies share the same queues and worker. The last copy destroyed stops the
// worker. Call start() and stop() from one controlling thread.
class AudioBridge {
public:
  AudioBridge();
  ~AudioBridge();
  int processFrame();
  // Process every complete near+far pair currently queued. Returns frames
  // written.
  int processAvailableFrames();
  // Skip WebRTC so queue/copy bugs can be tested without AEC/AGC changing
  // samples.
  void setPassthrough(bool enabled);
  // Each push returns how many samples fitted. If the queue fills up, the rest
  // of that call is dropped and added to the matching dropped count below.
  int pushNearEnd(const int16_t *sample, int sampleCount);
  int pushFarEnd(const int16_t *sample, int sampleCount);
  int pushPlayback(const int16_t *sample, int sampleCount);
  bool popOutput(int16_t &out);
  bool popPlayback(int16_t &out);
  // Keeps playback delay from building up. Call it from the playback side,
  // just before taking a frame to play. If more than maxSamples are waiting,
  // the oldest are thrown away so the newest maxSamples remain ("head drop").
  // Returns how many were thrown away. Only call it from the thread that calls
  // popPlayback: the queue has no locks, and only that side may remove audio.
  int trimPlayback(int maxSamples);
  // Total samples thrown away by trimPlayback.
  uint64_t skippedPlayback() const;
  int queuedNearEnd();
  int queuedFarEnd();
  int queuedOutput();
  int queuedPlayback();
  // Total samples dropped because a queue was full.
  uint64_t droppedNearEnd() const;
  uint64_t droppedFarEnd() const;
  uint64_t droppedOutput() const;
  uint64_t droppedPlayback() const;
  // start() runs a worker thread that processes frames as soon as both a mic
  // frame and an echo-reference frame are queued. It's real-time
  // (Realtime.hpp) and event-driven: pushNearEnd and pushFarEnd wake it.
  // stop() wakes it and waits for it to finish. Tests can skip the worker and
  // call processAvailableFrames() directly.
  void start();
  void stop();

private:
  class Impl;
  shared_ptr<Impl> impl;
};
