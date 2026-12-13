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
  int queuedNearEnd();
  int queuedFarEnd();
  int queuedOutput();
  int queuedPlayback();
  // Total samples dropped because a queue was full.
  uint64_t droppedNearEnd() const;
  uint64_t droppedFarEnd() const;
  uint64_t droppedOutput() const;
  uint64_t droppedPlayback() const;
  void start();
  void stop();

private:
  class Impl;
  shared_ptr<Impl> impl;
};
