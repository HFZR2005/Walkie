#include "AudioProcessing.hpp"
#include "Endpoint.hpp"
#include "Network.hpp"
#include "Realtime.hpp"
#include "Receiver.hpp"
#include "RingBuffer.hpp"
#include "Sender.hpp"
#include "SequenceFilter.hpp"
#include "constants.hpp"
#include "serialise.h"

#include <algorithm>
#include <atomic>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

// -----------------------------------------------------------------------------
// How to add a test
//
// 1. Add a void testYourName() { ... } function in this file (or a new .cpp
//    next to it, then declare it here and add it to the registry in main).
// 2. Use CHECK / CHECK_EQ. On failure they print file:line and fail the run.
// 3. Register it:  run("your_name", testYourName);
// 4. Run from the repo root:
//      swift run AudioProcessingTests
//
// Pick the right mode
//   • setPassthrough(true)  — WebRTC is off. Output must equal the near-end
//     samples. Use this for queue, copy, and lockstep bugs.
//   • passthrough off       — full APM. Only assert invariants (length, not
//     a constant, not random noise), not exact sample values.
//
// To test processing, use processAvailableFrames(), not start(). start() is a
// background thread and will flake. processAvailableFrames() is synchronous and
// returns how many 10 ms frames were consumed. Only the start/stop and network
// tests use threads; they wait for a result, with a time limit.
//
// Fixture that would have caught the original bugs
//   push a ramp {0,1,2,...,n-1} on near (and far if you need a pair)
//   processAvailableFrames()
//   pop everything
//   CHECK_EQ(output, that ramp)
// If someone writes push(*sample) again, output becomes {0,0,0,...}.
// If they process near without far, queued counts change and output appears
// too early.
// -----------------------------------------------------------------------------

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " << #cond   \
                << "\n";                                                       \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    const auto &_va = (a);                                                     \
    const auto &_vb = (b);                                                     \
    if (_va != _vb) {                                                          \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK_EQ failed: " << #a   \
                << " != " << #b << " (" << _va << " vs " << _vb << ")\n";      \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

std::vector<int16_t> ramp(size_t count, int16_t start = 0) {
  std::vector<int16_t> samples(count);
  for (size_t i = 0; i < count; ++i) {
    samples[i] = static_cast<int16_t>(start + static_cast<int16_t>(i));
  }
  return samples;
}

bool pushNear(AudioBridge &bridge, const std::vector<int16_t> &samples) {
  const int count = static_cast<int>(samples.size());
  return bridge.pushNearEnd(samples.data(), count) == count;
}

bool pushFar(AudioBridge &bridge, const std::vector<int16_t> &samples) {
  const int count = static_cast<int>(samples.size());
  return bridge.pushFarEnd(samples.data(), count) == count;
}

std::vector<int16_t> popAll(AudioBridge &bridge) {
  std::vector<int16_t> samples;
  int16_t sample = 0;
  while (bridge.popOutput(sample)) {
    samples.push_back(sample);
  }
  return samples;
}

void run(const char *name, void (*fn)()) {
  const int before = g_failures;
  fn();
  if (g_failures == before) {
    std::cout << "  pass  " << name << "\n";
  } else {
    std::cout << "  FAIL  " << name << "\n";
  }
}

// MARK: RingBuffer — ignored push/pop bools and FIFO order

void testRingBufferFifoAndEmptyPop() {
  RingBuffer<int16_t, 8> buffer;
  int16_t out = 123;

  CHECK(buffer.pop(out) == false);
  CHECK_EQ(out, 123); // empty pop must not write garbage or change out
  CHECK_EQ(buffer.size(), 0u);

  CHECK(buffer.push(1));
  CHECK(buffer.push(2));
  CHECK(buffer.push(3));
  CHECK_EQ(buffer.size(), 3u);

  CHECK(buffer.pop(out));
  CHECK_EQ(out, 1);
  CHECK(buffer.pop(out));
  CHECK_EQ(out, 2);
  CHECK(buffer.pop(out));
  CHECK_EQ(out, 3);
  CHECK(buffer.pop(out) == false);
  CHECK_EQ(out, 3);
}

void testRingBufferOverflowDoesNotCorrupt() {
  RingBuffer<int16_t, 8> buffer; // capacity is 7 (one slot reserved)
  for (int16_t i = 0; i < 7; ++i) {
    CHECK(buffer.push(i));
  }
  CHECK(buffer.push(99) == false);
  CHECK_EQ(buffer.size(), 7u);

  int16_t out = 0;
  CHECK(buffer.pop(out));
  CHECK_EQ(out, 0); // overflow must drop the new sample, not rotate the FIFO
}

// MARK: AudioBridge — the bugs that garbled output

void testPushNearEndPreservesRamp() {
  // Old bug: push(*sample) wrote sample[0] once per callback.
  AudioBridge bridge;
  bridge.setPassthrough(true);

  const auto near = ramp(kSamplesPerFrame);
  const auto far = std::vector<int16_t>(kSamplesPerFrame, 99);

  CHECK(pushNear(bridge, near));
  CHECK(pushFar(bridge, far));
  CHECK_EQ(bridge.processAvailableFrames(), 1);

  const auto output = popAll(bridge);
  CHECK(output == near);
}

void testPushFarEndPreservesRampInQueue() {
  // Leftover far samples after one frame must be the tail of the ramp,
  // not more copies of far[0].
  AudioBridge bridge;
  bridge.setPassthrough(true);

  const auto near = ramp(kSamplesPerFrame);
  const auto far = ramp(kSamplesPerFrame + 40, 500);

  CHECK(pushNear(bridge, near));
  CHECK(pushFar(bridge, far));
  CHECK_EQ(bridge.processAvailableFrames(), 1);
  CHECK_EQ(bridge.queuedFarEnd(), 40);
  CHECK(popAll(bridge) == near);

  CHECK(pushNear(bridge, ramp(kSamplesPerFrame, 2000)));
  CHECK(pushFar(bridge, std::vector<int16_t>(kSamplesPerFrame - 40, 0)));
  CHECK_EQ(bridge.processAvailableFrames(), 1);
  CHECK(popAll(bridge) == ramp(kSamplesPerFrame, 2000));
}

void testWaitsForBothQueuesBeforeProcessing() {
  // Old bug: waited on near-end only, then popped far-end (often empty).
  AudioBridge bridge;
  bridge.setPassthrough(true);

  const auto near = ramp(kSamplesPerFrame);
  CHECK(pushNear(bridge, near));
  CHECK_EQ(bridge.processAvailableFrames(), 0);
  CHECK_EQ(bridge.queuedNearEnd(), kSamplesPerFrame);
  CHECK_EQ(bridge.queuedOutput(), 0);
  CHECK(popAll(bridge).empty());

  CHECK(pushFar(bridge, ramp(kSamplesPerFrame / 2, 1000)));
  CHECK_EQ(bridge.processAvailableFrames(), 0);
  CHECK_EQ(bridge.queuedNearEnd(), kSamplesPerFrame);
  CHECK_EQ(bridge.queuedFarEnd(), kSamplesPerFrame / 2);
  CHECK(popAll(bridge).empty());

  CHECK(pushFar(bridge, ramp(kSamplesPerFrame / 2, 1080)));
  CHECK_EQ(bridge.processAvailableFrames(), 1);
  CHECK_EQ(bridge.queuedNearEnd(), 0);
  CHECK_EQ(bridge.queuedFarEnd(), 0);
  CHECK(popAll(bridge) == near);
}

void testTwoFramesStayInOrder() {
  AudioBridge bridge;
  bridge.setPassthrough(true);

  const auto near = ramp(kSamplesPerFrame * 2);
  const auto far = ramp(kSamplesPerFrame * 2, 3000);

  CHECK(pushNear(bridge, near));
  CHECK(pushFar(bridge, far));
  CHECK_EQ(bridge.processAvailableFrames(), 2);
  CHECK(popAll(bridge) == near);
}

void testPushPlaybackPreservesRamp() {
  // Recv -> pback must walk every sample, same as near/far pushes.
  AudioBridge bridge;
  const auto samples = ramp(kSamplesPerFrame);
  CHECK_EQ(bridge.pushPlayback(samples.data(), kSamplesPerFrame),
           kSamplesPerFrame);
  CHECK_EQ(bridge.queuedPlayback(), kSamplesPerFrame);

  std::vector<int16_t> output;
  int16_t sample = 0;
  while (bridge.popPlayback(sample)) {
    output.push_back(sample);
  }
  CHECK(output == samples);
  CHECK_EQ(bridge.queuedPlayback(), 0);
}

void testRejectsInvalidPushes() {
  AudioBridge bridge;
  bridge.setPassthrough(true);

  CHECK_EQ(bridge.pushNearEnd(nullptr, kSamplesPerFrame), 0);
  CHECK_EQ(bridge.pushFarEnd(nullptr, kSamplesPerFrame), 0);
  CHECK_EQ(bridge.pushNearEnd(ramp(1).data(), 0), 0);
  CHECK_EQ(bridge.pushFarEnd(ramp(1).data(), 0), 0);
  CHECK_EQ(bridge.queuedNearEnd(), 0);
  CHECK_EQ(bridge.queuedFarEnd(), 0);
}

void testProcessedOutputIsNotUninitializedGarbage() {
  // Old bug: ProcessStream could fail and leave dest untouched; dest was
  // an uninitialized array. Passthrough is off so this goes through APM.
  AudioBridge bridge;
  bridge.setPassthrough(false);

  std::vector<int16_t> near(kSamplesPerFrame);
  for (int i = 0; i < kSamplesPerFrame; ++i) {
    near[i] = static_cast<int16_t>(i * 200);
  }
  const auto far = std::vector<int16_t>(kSamplesPerFrame, 0);

  CHECK(pushNear(bridge, near));
  CHECK(pushFar(bridge, far));
  CHECK_EQ(bridge.processAvailableFrames(), 1);

  const auto output = popAll(bridge);
  CHECK_EQ(output.size(), static_cast<size_t>(kSamplesPerFrame));

  bool all_same = true;
  for (size_t i = 1; i < output.size(); ++i) {
    if (output[i] != output[0]) {
      all_same = false;
      break;
    }
  }
  CHECK(all_same == false);

  int64_t abs_sum = 0;
  for (int16_t sample : output) {
    abs_sum += std::abs(static_cast<int>(sample));
  }
  const int mean_abs =
      static_cast<int>(abs_sum / static_cast<int64_t>(output.size()));
  // Random int16 has typical |sample| around 16k. A speech-scale ramp
  // through APM should not look like that.
  CHECK(mean_abs < 8000);
}

// MARK: Full queues — dropped samples must be reported

void testFullQueuesReportDroppedSamples() {
  constexpr int kCapacity = 16383; // one of the 16384 slots is always empty
  constexpr int kExtra = 100;
  const std::vector<int16_t> samples(kCapacity + kExtra, 1);
  const int count = static_cast<int>(samples.size());

  AudioBridge bridge;
  CHECK_EQ(bridge.pushNearEnd(samples.data(), count), kCapacity);
  CHECK_EQ(bridge.pushFarEnd(samples.data(), count), kCapacity);
  CHECK_EQ(bridge.pushPlayback(samples.data(), count), kCapacity);
  CHECK_EQ(bridge.droppedNearEnd(), static_cast<uint64_t>(kExtra));
  CHECK_EQ(bridge.droppedFarEnd(), static_cast<uint64_t>(kExtra));
  CHECK_EQ(bridge.droppedPlayback(), static_cast<uint64_t>(kExtra));

  // Already full: nothing fits, and the count keeps going up.
  CHECK_EQ(bridge.pushPlayback(samples.data(), 1), 0);
  CHECK_EQ(bridge.droppedPlayback(), static_cast<uint64_t>(kExtra + 1));
}

void testFullOutputReportsDroppedSamples() {
  AudioBridge bridge;
  bridge.setPassthrough(true);
  const auto frame = ramp(kSamplesPerFrame);

  // 102 frames (16320 samples) fit. Only 63 samples of the next one do.
  for (int i = 0; i < 103; ++i) {
    CHECK(pushNear(bridge, frame));
    CHECK(pushFar(bridge, frame));
    CHECK_EQ(bridge.processAvailableFrames(), 1);
  }
  CHECK_EQ(bridge.queuedOutput(), 16383);
  CHECK_EQ(bridge.droppedOutput(), static_cast<uint64_t>(97));
}

// MARK: Starting and stopping

// Runs fn on another thread, so a hang fails the test instead of blocking it.
bool finishesInTime(void (*fn)()) {
  auto done = std::make_shared<std::promise<void>>();
  auto result = done->get_future();
  std::thread([fn, done] {
    fn();
    done->set_value();
  }).detach();
  return result.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
}

void testDestroyingRunningBridgeDoesNotHang() {
  CHECK(finishesInTime([] {
    AudioBridge bridge;
    bridge.start();
  }));
}

void testStartingBridgeTwiceIsSafe() {
  CHECK(finishesInTime([] {
    AudioBridge bridge;
    bridge.start();
    bridge.start(); // used to end the whole program
    bridge.stop();
    bridge.stop();
    bridge.start(); // restart
    bridge.stop();
  }));
}

// MARK: Sequence numbers

void testSequenceFilter() {
  SequenceFilter filter;
  CHECK(filter.accept(1, 10));
  CHECK(filter.accept(1, 10) == false); // duplicate
  CHECK(filter.accept(1, 9) == false);  // late
  CHECK(filter.accept(1, 15));          // packets were lost; keep going
  CHECK(filter.accept(1, 12) == false);

  CHECK(filter.accept(2, 0)); // sender restarted
  CHECK(filter.accept(2, 0) == false);

  filter.reset();
  CHECK(filter.accept(2, 0));
}

void testSequenceFilterWrapsAround() {
  SequenceFilter filter;
  CHECK(filter.accept(1, 0xFFFFFFFEu));
  CHECK(filter.accept(1, 0xFFFFFFFFu));
  CHECK(filter.accept(1, 0)); // newer, although the number is smaller
  CHECK(filter.accept(1, 1));
  CHECK(filter.accept(1, 0xFFFFFFFFu) == false);
}

// MARK: Network — real UDP packets sent to this machine

sockaddr_in localAddress(int port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}

// Asks the OS for an unused UDP port, then releases it for the test to use.
std::string freePort() {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in address = localAddress(0);
  socklen_t length = sizeof(address);
  CHECK(bind(fd, reinterpret_cast<sockaddr *>(&address), length) == 0);
  CHECK(getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
  close(fd);
  return std::to_string(ntohs(address.sin_port));
}

// Sends a packet of `size` bytes. Every sample is set to `value`.
void sendPacket(const std::string &port, uint32_t session, uint32_t sequence,
                int16_t value, size_t size = sizeof(AudioPacket)) {
  AudioPacket packet{};
  packet.session_id = session;
  packet.sequence_number = sequence;
  packet.payload.fill(value);

  std::vector<char> bytes(std::max(size, sizeof(packet)));
  std::memcpy(bytes.data(), &packet, sizeof(packet));

  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  const sockaddr_in address = localAddress(std::stoi(port));
  const ssize_t sent =
      sendto(fd, bytes.data(), size, 0,
             reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  CHECK_EQ(sent, static_cast<ssize_t>(size));
  close(fd);
}

bool waitForPlayback(AudioBridge &bridge, int samples) {
  for (int i = 0; i < 200; ++i) {
    if (bridge.queuedPlayback() >= samples) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

// The first sample of each queued frame.
std::vector<int16_t> popFrameValues(AudioBridge &bridge) {
  std::vector<int16_t> values;
  int16_t sample = 0;
  for (int i = 0; bridge.popPlayback(sample); ++i) {
    if (i % kSamplesPerFrame == 0) {
      values.push_back(sample);
    }
  }
  return values;
}

void testReceiverRejectsBadPackets() {
  AudioBridge bridge;
  const std::string port = freePort();
  Receiver receiver(port.c_str(), bridge);
  CHECK(receiver.start() == NetworkStatus::ok);

  sendPacket(port, 1, 10, 100);
  sendPacket(port, 1, 10, 101);                           // duplicate
  sendPacket(port, 1, 5, 102);                            // late
  sendPacket(port, 1, 11, 103, sizeof(AudioPacket) - 1);  // too short
  sendPacket(port, 1, 11, 104, sizeof(AudioPacket) + 1);  // too long
  sendPacket(port, 1, 11, 105, 1000);                     // much too long
  sendPacket(port, 1, 11, 106);
  sendPacket(port, 2, 0, 107); // sender restarted

  CHECK(waitForPlayback(bridge, 3 * kSamplesPerFrame));
  // Stopping joins the worker, so nothing else can arrive after this.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  receiver.stop();
  CHECK(popFrameValues(bridge) == (std::vector<int16_t>{100, 106, 107}));
}

void testReceiverCanRestart() {
  AudioBridge bridge;
  const std::string port = freePort();
  Receiver receiver(port.c_str(), bridge);

  CHECK(receiver.start() == NetworkStatus::ok);
  CHECK(receiver.start() == NetworkStatus::ok); // already running
  receiver.stop();
  CHECK(receiver.start() == NetworkStatus::ok);

  sendPacket(port, 1, 0, 100);
  CHECK(waitForPlayback(bridge, kSamplesPerFrame));
  receiver.stop();
}

void testSetupErrorsAreReturned() {
  AudioBridge bridge;
  const std::string port = freePort();

  // These used to end the whole program.
  Network badRemote(bridge, port.c_str(), Endpoint("not a host", "5000"));
  CHECK(badRemote.open() == NetworkStatus::remoteUnavailable);
  CHECK(badRemote.start() == NetworkStatus::remoteUnavailable);

  const Endpoint remote("127.0.0.1", "5000");
  Network first(bridge, port.c_str(), remote);
  CHECK(first.open() == NetworkStatus::ok);
  {
    Network second(bridge, port.c_str(), remote);
    CHECK(second.start() == NetworkStatus::listenUnavailable);
    first.stop(); // frees the port, so trying again works
    CHECK(second.start() == NetworkStatus::ok);
    second.stop();
  }
}

void testNetworkKeepsBridgeAlive() {
  auto original = std::make_unique<AudioBridge>();
  AudioBridge copy = *original;
  const std::string port = freePort();
  Network network(*original, port.c_str(), Endpoint("127.0.0.1", port.c_str()));
  original.reset(); // Network used to keep a reference to this object

  CHECK(network.start() == NetworkStatus::ok);

  // Goes through the output queue, Sender, UDP, Receiver and playback queue.
  copy.setPassthrough(true);
  const auto frame = ramp(kSamplesPerFrame, 7);
  CHECK(pushNear(copy, frame));
  CHECK(pushFar(copy, frame));
  CHECK_EQ(copy.processAvailableFrames(), 1);
  network.send();

  CHECK(waitForPlayback(copy, kSamplesPerFrame));
  network.stop();
  std::vector<int16_t> received;
  int16_t sample = 0;
  while (copy.popPlayback(sample)) {
    received.push_back(sample);
  }
  CHECK(received == frame);
}

// MARK: Head drop: throwing away the oldest audio

void testRingBufferDiscardOldestKeepsNewest() {
  RingBuffer<int16_t, 16> buffer;
  for (int16_t i = 0; i < 10; ++i) {
    CHECK(buffer.push(i));
  }
  CHECK_EQ(buffer.discardOldest(6), 6u);
  CHECK_EQ(buffer.size(), 4u);

  int16_t out = -1;
  for (int16_t expected = 6; expected < 10; ++expected) {
    CHECK(buffer.pop(out));
    CHECK_EQ(out, expected); // the newest four, still in order
  }
  // Asking for more than is there throws away only what's there.
  CHECK(buffer.push(42));
  CHECK_EQ(buffer.discardOldest(100), 1u);
  CHECK_EQ(buffer.size(), 0u);
  CHECK(buffer.pop(out) == false);
}

void testRingBufferDiscardOldestAcrossWrap() {
  // Move the indices near the end of the array first, so the discard has to
  // wrap around to the start.
  RingBuffer<int16_t, 8> buffer;
  int16_t out = 0;
  for (int16_t i = 0; i < 6; ++i) {
    CHECK(buffer.push(i));
    CHECK(buffer.pop(out));
  }
  for (int16_t i = 0; i < 6; ++i) {
    CHECK(buffer.push(static_cast<int16_t>(100 + i)));
  }
  CHECK_EQ(buffer.discardOldest(4), 4u);
  CHECK(buffer.pop(out));
  CHECK_EQ(out, 104);
  CHECK(buffer.pop(out));
  CHECK_EQ(out, 105);
  CHECK(buffer.pop(out) == false);
}

void testTrimPlaybackKeepsNewestAndCounts() {
  AudioBridge bridge;
  const auto samples = ramp(3 * kSamplesPerFrame);
  CHECK_EQ(bridge.pushPlayback(samples.data(), static_cast<int>(samples.size())),
           3 * kSamplesPerFrame);

  // Under the limit: nothing happens.
  CHECK_EQ(bridge.trimPlayback(4 * kSamplesPerFrame), 0);
  CHECK_EQ(bridge.skippedPlayback(), 0u);

  // Over it: the two oldest frames go, the newest frame stays.
  CHECK_EQ(bridge.trimPlayback(kSamplesPerFrame), 2 * kSamplesPerFrame);
  CHECK_EQ(bridge.queuedPlayback(), kSamplesPerFrame);
  CHECK_EQ(bridge.skippedPlayback(), static_cast<uint64_t>(2 * kSamplesPerFrame));
  CHECK_EQ(bridge.droppedPlayback(), 0u); // skipping isn't "queue was full"

  int16_t sample = 0;
  for (int i = 0; i < kSamplesPerFrame; ++i) {
    CHECK(bridge.popPlayback(sample));
    CHECK_EQ(sample, samples[static_cast<size_t>(2 * kSamplesPerFrame + i)]);
  }
}

void testTrimPlaybackWhileReceiving() {
  // The real situation: one thread keeps pushing (the receiver) while another
  // trims and pops (the speaker). Every sample popped must be one that was
  // pushed, and they must come out in order, with gaps only where trimming
  // skipped ahead. Run it under ThreadSanitizer to check for races too.
  AudioBridge bridge;
  constexpr int kFrames = 20000;
  std::atomic<bool> done{false};

  std::thread receiver([&] {
    std::vector<int16_t> frame(kSamplesPerFrame);
    int16_t next = 0;
    for (int f = 0; f < kFrames; ++f) {
      for (auto &s : frame) {
        s = next++; // counts up and wraps; order is checked modulo 2^16
      }
      while (bridge.pushPlayback(frame.data(), kSamplesPerFrame) == 0) {
        std::this_thread::yield();
      }
    }
    done.store(true);
  });

  bool inOrder = true;
  bool popped = false;
  uint16_t last = 0;
  while (!done.load() || bridge.queuedPlayback() > 0) {
    bridge.trimPlayback(2 * kSamplesPerFrame);
    int16_t sample = 0;
    if (bridge.popPlayback(sample)) {
      const uint16_t value = static_cast<uint16_t>(sample);
      if (popped && static_cast<uint16_t>(value - last) == 0) {
        inOrder = false; // a repeat means the queue gave back old data
      }
      if (popped && static_cast<uint16_t>(value - last) >= 0x8000u) {
        inOrder = false; // went backwards
      }
      last = value;
      popped = true;
    }
  }
  receiver.join();
  CHECK(inOrder);
  CHECK(popped);
  CHECK_EQ(bridge.queuedPlayback(), 0);
}

// MARK: Worker wakes when audio arrives

void testWorkerWakesWhenAudioArrives() {
  // The worker sleeps until a push rings its doorbell, with a 20 ms safety
  // net. If pushes stopped ringing, frames would still be processed, but only
  // when the safety net fired. So check the typical time is well under that.
  // (The median, not the worst, so a busy machine doesn't make it flaky.)
  AudioBridge bridge;
  bridge.setPassthrough(true);
  bridge.start();
  const auto frame = ramp(kSamplesPerFrame);
  std::vector<double> waitedMs;

  for (int trial = 0; trial < 21; ++trial) {
    // Let the worker go back to sleep first.
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    const auto pushedAt = std::chrono::steady_clock::now();
    CHECK(pushNear(bridge, frame));
    CHECK(pushFar(bridge, frame));
    while (bridge.queuedOutput() < kSamplesPerFrame &&
           std::chrono::steady_clock::now() - pushedAt < std::chrono::milliseconds(100)) {
      std::this_thread::yield();
    }
    waitedMs.push_back(std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - pushedAt)
                           .count());
    CHECK(popAll(bridge) == frame);
  }
  bridge.stop();

  std::sort(waitedMs.begin(), waitedMs.end());
  const double median = waitedMs[waitedMs.size() / 2];
  if (median >= 5.0) {
    std::cerr << "  median wait " << median << " ms\n";
  }
  CHECK(median < 5.0);
}

// MARK: Real-time threads

void testThreadBecomesRealtime() {
  // Ask for real-time on a fresh thread, then ask the system what it gave us.
  // A thread that isn't real-time reports `get_default` = true.
  bool granted = false;
  bool isDefault = true;
  uint32_t periodNs = 0;

  std::thread worker([&] {
    granted = makeThisThreadRealtime(10, 1, 5);
    thread_time_constraint_policy_data_t policy{};
    mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t getDefault = FALSE;
    thread_policy_get(pthread_mach_thread_np(pthread_self()),
                      THREAD_TIME_CONSTRAINT_POLICY,
                      reinterpret_cast<thread_policy_t>(&policy), &count,
                      &getDefault);
    isDefault = getDefault;
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    periodNs = static_cast<uint32_t>(uint64_t{policy.period} * timebase.numer /
                                     timebase.denom);
  });
  worker.join();

  CHECK(granted);
  CHECK(!isDefault);
  // 10 ms, allowing for rounding when converting to clock ticks and back.
  CHECK(periodNs > 9'990'000 && periodNs < 10'010'000);
}

} // namespace

int main() {
  std::cout << "AudioProcessingTests\n";

  run("ring_buffer_fifo_and_empty_pop", testRingBufferFifoAndEmptyPop);
  run("ring_buffer_overflow_does_not_corrupt",
      testRingBufferOverflowDoesNotCorrupt);
  run("push_near_end_preserves_ramp", testPushNearEndPreservesRamp);
  run("push_far_end_preserves_ramp_in_queue", testPushFarEndPreservesRampInQueue);
  run("waits_for_both_queues_before_processing",
      testWaitsForBothQueuesBeforeProcessing);
  run("two_frames_stay_in_order", testTwoFramesStayInOrder);
  run("push_playback_preserves_ramp", testPushPlaybackPreservesRamp);
  run("rejects_invalid_pushes", testRejectsInvalidPushes);
  run("processed_output_is_not_uninitialized_garbage",
      testProcessedOutputIsNotUninitializedGarbage);
  run("full_queues_report_dropped_samples", testFullQueuesReportDroppedSamples);
  run("full_output_reports_dropped_samples",
      testFullOutputReportsDroppedSamples);
  run("destroying_running_bridge_does_not_hang",
      testDestroyingRunningBridgeDoesNotHang);
  run("starting_bridge_twice_is_safe", testStartingBridgeTwiceIsSafe);
  run("sequence_filter", testSequenceFilter);
  run("sequence_filter_wraps_around", testSequenceFilterWrapsAround);
  run("receiver_rejects_bad_packets", testReceiverRejectsBadPackets);
  run("receiver_can_restart", testReceiverCanRestart);
  run("setup_errors_are_returned", testSetupErrorsAreReturned);
  run("network_keeps_bridge_alive", testNetworkKeepsBridgeAlive);
  run("ring_buffer_discard_oldest_keeps_newest",
      testRingBufferDiscardOldestKeepsNewest);
  run("ring_buffer_discard_oldest_across_wrap",
      testRingBufferDiscardOldestAcrossWrap);
  run("trim_playback_keeps_newest_and_counts",
      testTrimPlaybackKeepsNewestAndCounts);
  run("trim_playback_while_receiving", testTrimPlaybackWhileReceiving);
  run("worker_wakes_when_audio_arrives", testWorkerWakesWhenAudioArrives);
  run("thread_becomes_realtime", testThreadBecomesRealtime);

  if (g_failures == 0) {
    std::cout << "All tests passed.\n";
    return 0;
  }
  std::cout << g_failures << " check(s) failed.\n";
  return 1;
}
