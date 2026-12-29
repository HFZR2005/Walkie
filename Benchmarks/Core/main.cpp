// Benchmarks/Core/main.cpp
//
// How fast is our C++ code, with no Swift involved?
//
// Run from the repo root (release only; debug timings are meaningless):
//   swift run -c release CoreBenchmarks
//
// Use this one when you are trying to make the C++ core faster. Each section
// measures one layer, from the bottom up, so you can see what each layer adds:
//
//   RingBuffer   the raw queue (RingBuffer.hpp)
//   AudioBridge  the same queue behind the AudioBridge API, which adds the
//                dropped-sample counter and a pointer hop through `impl`
//   Processing   taking one frame out of the queues and running it through
//                WebRTC, with WebRTC off and then on. The difference between
//                the two rows is roughly what WebRTC itself costs.
//
// Every benchmark follows the same rules. See Benchmarks/README.md for why.
//   - Time only the work you care about, between start() and stop().
//   - Leave every queue as you found it, so each run does the same work.
//   - Check the work really happened (counts and sample values), after stop().

#include "AudioProcessing.hpp"
#include "Harness.hpp"
#include "RingBuffer.hpp"
#include "constants.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

using Frame = std::array<int16_t, kSamplesPerFrame>;

namespace {

Frame rampFrame(int16_t start = 0) {
  Frame frame{};
  for (size_t i = 0; i < frame.size(); ++i) {
    frame[i] = static_cast<int16_t>(start + static_cast<int16_t>(i));
  }
  return frame;
}

// Test audio for the processing benchmarks.
//
// The old benchmark fed WebRTC the same 160-sample ramp every time. Real echo
// cancellation does different work on changing audio, so that could make it
// look faster or slower than it really is. This builds something closer to a
// call: the far end (the other person, coming out of our speaker) is noise in
// short bursts, a bit like syllables. The near end (our mic) hears a quieter
// copy of it 50 ms later, which is the echo, plus a little room noise. Nobody
// is talking on our side, so WebRTC should remove most of the mic signal.
//
// It isn't real speech, but it changes every frame and has a real echo in it.
// The random numbers come from a fixed seed, so every run gets the same audio.
struct EchoScenario {
  std::vector<int16_t> nearEnd;
  std::vector<int16_t> farEnd;
  size_t frames() const { return nearEnd.size() / kSamplesPerFrame; }
};

EchoScenario makeEchoScenario(int seconds) {
  uint32_t state = 12345;
  auto noise = [&state] { // xorshift: a tiny, repeatable random generator
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<float>(state) / 2147483648.0f - 1.0f; // -1 .. 1
  };
  auto toInt16 = [](float x) {
    return static_cast<int16_t>(std::clamp(x, -1.0f, 1.0f) * 32767.0f);
  };

  const size_t count = static_cast<size_t>(seconds) * kSampleRate;
  const size_t echoDelay = kSampleRate * 50 / 1000; // 50 ms in samples
  std::vector<float> far(count);
  EchoScenario scenario{std::vector<int16_t>(count),
                        std::vector<int16_t>(count)};

  for (size_t i = 0; i < count; ++i) {
    const float t = static_cast<float>(i) / kSampleRate;
    const float bursts = std::pow(std::sin(3.14159265f * 3.0f * t), 2.0f);
    far[i] = 0.3f * bursts * noise();
    const float echo = i >= echoDelay ? 0.5f * far[i - echoDelay] : 0.0f;
    scenario.farEnd[i] = toInt16(far[i]);
    scenario.nearEnd[i] = toInt16(echo + 0.01f * noise());
  }
  return scenario;
}

// -- RingBuffer: the raw queue ------------------------------------------------

void ringBufferBenchmarks() {
  // 16384 matches the queues inside AudioBridge. It's heap-allocated because
  // it's 32 KB plus padding, which is a lot to put on the stack.
  auto ring = std::make_unique<RingBuffer<int16_t, 16384>>();
  const Frame input = rampFrame();
  Frame output{};

  bench::run("RingBuffer: push one frame", [&](bench::Stopwatch &sw) {
    int pushed = 0;
    sw.start();
    for (int16_t sample : input) {
      pushed += ring->push(sample);
    }
    sw.stop();

    bench::require(pushed == kSamplesPerFrame, "every push succeeded");
    for (auto &sample : output) { // cleanup: empty the queue again
      bench::require(ring->pop(sample), "cleanup pop");
    }
    bench::require(output == input, "samples came back unchanged");
  });

  bench::run("RingBuffer: pop one frame", [&](bench::Stopwatch &sw) {
    for (int16_t sample : input) { // setup: one frame to pop
      bench::require(ring->push(sample), "setup push");
    }
    int popped = 0;
    sw.start();
    for (auto &sample : output) {
      popped += ring->pop(sample);
    }
    sw.stop();

    bench::require(popped == kSamplesPerFrame, "every pop succeeded");
    bench::require(ring->size() == 0, "queue is empty again");
    bench::require(output == input, "samples came back unchanged");
  });
}

// -- AudioBridge: the queue as the app uses it --------------------------------
//
// These use the playback queue because it is the only one with both push and
// pop on the API. pushNearEnd and pushFarEnd run the same code as pushPlayback.
//
// Benchmarks/Boundary runs these same two from Swift, with the same names.
// Their difference is the cost of calling from Swift.

void audioBridgeBenchmarks() {
  AudioBridge bridge;
  const Frame input = rampFrame();
  Frame output{};

  bench::run("AudioBridge: push one frame (1 call)", [&](bench::Stopwatch &sw) {
    sw.start();
    const int pushed = bridge.pushPlayback(input.data(), kSamplesPerFrame);
    sw.stop();

    bench::require(pushed == kSamplesPerFrame, "every sample fitted");
    for (auto &sample : output) {
      bench::require(bridge.popPlayback(sample), "cleanup pop");
    }
    bench::require(output == input, "samples came back unchanged");
  });

  // The app's playback timer pops one sample per call, so this makes 160
  // calls, like the app does.
  bench::run("AudioBridge: pop one frame (160 calls)",
             [&](bench::Stopwatch &sw) {
               bench::require(bridge.pushPlayback(input.data(),
                                                  kSamplesPerFrame) ==
                                  kSamplesPerFrame,
                              "setup push");
               int popped = 0;
               sw.start();
               for (auto &sample : output) {
                 popped += bridge.popPlayback(sample);
               }
               sw.stop();

               bench::require(popped == kSamplesPerFrame,
                              "every pop succeeded");
               bench::require(bridge.queuedPlayback() == 0,
                              "queue is empty again");
               bench::require(output == input, "samples came back unchanged");
             });
}

// -- Processing: one frame through the pipeline -------------------------------
//
// Times processAvailableFrames() only. Pushing the input and draining the
// output happen outside the timer. (The old Swift benchmark timed the pushes
// and the processing together, so you couldn't tell them apart.)
//
// It takes one frame from the near and far queues, runs WebRTC on it unless
// passthrough is on, and pushes the result to the output queue.

void processingBenchmark(const char *name, bool passthrough,
                         const EchoScenario &audio, bench::Options options) {
  AudioBridge bridge;
  bridge.setPassthrough(passthrough);
  Frame output{};
  size_t frame = 0;

  bench::run(
      name,
      [&](bench::Stopwatch &sw) {
        // Feed the frames in order, so WebRTC sees a continuous signal.
        const int16_t *nearEnd = audio.nearEnd.data() + frame * kSamplesPerFrame;
        const int16_t *farEnd = audio.farEnd.data() + frame * kSamplesPerFrame;
        frame = (frame + 1) % audio.frames();

        bench::require(bridge.pushNearEnd(nearEnd, kSamplesPerFrame) ==
                           kSamplesPerFrame,
                       "setup near push");
        bench::require(bridge.pushFarEnd(farEnd, kSamplesPerFrame) ==
                           kSamplesPerFrame,
                       "setup far push");

        sw.start();
        const int processed = bridge.processAvailableFrames();
        sw.stop();

        bench::require(processed == 1, "exactly one frame processed");
        for (auto &sample : output) {
          bench::require(bridge.popOutput(sample), "cleanup pop");
        }
        bench::require(bridge.queuedNearEnd() == 0 &&
                           bridge.queuedFarEnd() == 0 &&
                           bridge.queuedOutput() == 0,
                       "all queues are empty again");
        if (passthrough) {
          bench::require(std::equal(output.begin(), output.end(), nearEnd),
                         "passthrough output equals the mic input");
        }
      },
      options);
}

} // namespace

int main() {
  bench::printHeader("Core benchmarks: C++ only, one thread");

  bench::printSection("RingBuffer (one frame = 160 samples)");
  ringBufferBenchmarks();

  bench::printSection("AudioBridge (compare with Benchmarks/Boundary)");
  audioBridgeBenchmarks();

  // 500 warm-up frames is 5 s of audio, enough for the echo canceller to
  // settle. 6,000 timed frames is 60 s of audio.
  const EchoScenario audio = makeEchoScenario(20);
  const bench::Options processing{500, 6'000};
  bench::printSection("Processing (WebRTC cost is roughly on minus off)");
  processingBenchmark("processAvailableFrames, WebRTC off", true, audio,
                      processing);
  processingBenchmark("processAvailableFrames, WebRTC on", false, audio,
                      processing);
  return 0;
}
