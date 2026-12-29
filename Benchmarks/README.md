# Benchmarks

A benchmark runs a small piece of code many times and measures how long it takes. This folder has two benchmarks and a simulated call:

| Program | Question it answers | Use it when |
|---|---|---|
| `Call/` (C++) | In a whole call, how late does audio arrive, and how often does it glitch? | Start here. It shows where the real problems are. |
| `Core/` (C++) | How fast is our C++ code on its own? | You're trying to make the core faster. |
| `Boundary/` (Swift) | How much extra does calling that code from Swift cost? | You're changing how Swift talks to C++. |

Run them from the repo root. **Always use `-c release`.** Debug builds skip the compiler's optimisations, so their timings say nothing about the real app.

```bash
swift run -c release CallSimulator     # about a minute; see "The simulated call" below
swift run -c release CoreBenchmarks
swift run -c release BoundaryBenchmarks
```

The two benchmarks take a few seconds each.

## The simulated call

`CallSimulator` runs a whole call between two sides, A and B, inside one program on this Mac. It measures what a listener would notice: **how late audio arrives** and **how often it glitches**.

**What's real:** all the C++. Each side has a real `AudioBridge` (queues, WebRTC, worker thread) and a real `Network` (UDP sender and receiver thread), sending real packets over localhost.

**What's faked, so every run is the same:**

- **The sound card.** Every 10 ms, the program puts one frame into each side's mic queue and takes one frame out of each side's speaker queue. It runs as a "real-time" thread, like a real sound card's, so it keeps accurate time.
- **The network.** Packets go through a relay (`LossyLink.hpp`) that loses, delays and reorders them on purpose. Its "random" choices come from a seed, so the same seed gives the same bad network every time.
- **The people.** A's mic plays quiet noise with a **marker** once a second. The marker is a short rising tone. The program finds each marker in B's speaker output to measure the delay, so no timing code is needed inside the app (`Markers.hpp` explains how). B's mic is quiet noise.

**Not included:** the Swift layer (`WalkieSession`'s timers and player buffers), the audio hardware, and real Wi-Fi. Their delay comes on top of what this measures.

### Running it

```bash
swift run -c release CallSimulator                          # perfect network, 60 s
swift run -c release CallSimulator --jitter 20 --loss 1     # a wobbly network
swift run -c release CallSimulator --webrtc off             # skip WebRTC processing
swift run -c release CallSimulator --playback-max 20        # head drop: never let more than 20 ms wait to be played
swift run -c release CallSimulator --help                   # all the options
```

Each run saves its results to `call-results/<date-time>/` (git ignores this folder):

| File | What's in it |
|---|---|
| `summary.txt` | The report, plus the git commit, machine and settings |
| `markers.csv` | Each marker: when it was sent and how late it arrived |
| `packets.csv` | Every packet A sent: when it left A and when it reached B (empty if lost) |
| `ticks.csv` | Every 10 ms: each queue's size, and whether B's speaker got a full frame |
| `a_mic.wav`, `b_speaker.wav` | What went in and what came out. Listen to them side by side. |

### Reading the report

- **Delay**: the time from A's mic to B's speaker. "At start / at end" compares the first and last few markers. If the end is higher, delay built up during the call and never went away.
- **Delay above its starting level**: the share of the call where delay was higher than at the start. Build-up shows here even when it happens late in the call.
- **Packet timing**: measured for every packet, about 6,000 a minute, so p99 means something here. Each time is in ms after the tick that made that packet's audio.
  - *left A* is how long A's own threads (processing, then sending) took to get it out. If its p99 or max is high, the app's threads are waking up late.
  - *reached B* adds the network.
  - *share within 10 / 20 / 30 / 40 ms*: if B played each frame that long after its tick, this share would be there in time and the rest would be glitches. This is the question a jitter buffer answers when choosing how long to wait.
- **Glitches**: 10 ms frames where B's speaker ran out of audio and played silence instead.
- **Audio skipped to catch up**: only with `--playback-max`. How much old audio was thrown away so delay couldn't build up. Skipped audio is never heard, so it's a glitch of a different kind: a small jump instead of a gap.
- **Queues**: audio stuck waiting in each queue. **0 is healthy.** Each 10 ms here is 10 ms of extra delay. (B's queue is read just after its speaker takes a frame, so the frame that's about to play doesn't count.)
- **Network**: what the fake network did: packets lost, and packets that arrived after a later one.
- **Simulator health**: how late the fake sound card woke up. If this warns you, the run isn't trustworthy.

### Making it repeatable

- **Run it at least three times.** Thread timing differs a little between runs, so one run can be unlucky. In early runs, one call in three had no delay build-up and two did. Treat the result as a spread, not one number.
- **Change one thing at a time** and compare against the runs from before the change.
- **Use the same settings and seed** when comparing. Use `--seed` to try a different bad network.
- **The commit is saved with every result.** "+changes" means there were uncommitted edits, so the commit alone doesn't fully describe the code that ran.

## Reading the benchmark output

```
benchmark                                            p50       p99     p99.9       max   budget
processAvailableFrames, WebRTC on                 82.833   130.333   138.458   160.416   1.303%
```

Each benchmark is run thousands of times, and each run is timed on its own. The times are then sorted.

- **p50**: the typical run. Half the runs were faster than this.
- **p99**: 99 runs in 100 were this fast or faster. In other words, 1 in 100 was slower.
- **p99.9**: 1 run in 1,000 was slower than this.
- **max**: the single slowest run. This is often the operating system pausing the program to do something else, so a single high max isn't necessarily a problem in your code. A p99 or p99.9 that goes up is.
- **budget**: p99 as a share of the 10 ms we have per frame. A new 10 ms frame of audio arrives every 10 ms, so each one must be dealt with in less than that.

Times are in **microseconds (µs)**. 1 µs is 1,000 nanoseconds (ns), and 10 ms is 10,000 µs.

**Why not just the average?** In audio, one late frame is a click or gap you can hear. An average of 80 µs could hide a few frames that took 5 ms. The high percentiles show those.

**The clock step.** The header shows the smallest time the Mac's clock can measure, about 41 ns on an M3. Anything shorter than that is invisible. Results of a few steps, like the 0.292 µs (7 steps) for the queues, are only roughly accurate. That's why each queue benchmark times a whole frame of 160 samples, not one.

**Results vary a little between runs.** Run a benchmark three times before believing a change. If two versions differ by less than the runs of one version differ from each other, you haven't shown a difference.

## What to measure when optimising the core

`CoreBenchmarks` measures each layer of the pipeline separately, from the bottom up:

1. **RingBuffer**: the raw queue on its own.
2. **AudioBridge push/pop**: the same queue behind the `AudioBridge` API. Comparing this with step 1 shows what the API layer adds.
3. **processAvailableFrames, WebRTC off**: takes a frame out of the mic and speaker queues, copies it, and puts it in the output queue.
4. **processAvailableFrames, WebRTC on**: the same, plus the actual echo cancellation and cleanup. Subtract step 3 from this to get roughly what WebRTC itself costs.

At the time of writing, on an M3, step 4 takes about 80 µs (p50) and steps 1 to 3 take under 1 µs. So:

- **WebRTC is over 99% of the processing time.** Making our own queue code twice as fast would save less than half a microsecond per frame.
- **The whole thing uses about 1% of the time budget.** The core is not currently too slow.

That's a useful thing to know before optimising. The more likely problems in a real call are audio **waiting** in queues (delay) and audio arriving late or being dropped (glitches). These benchmarks can't see either of those. See "What these benchmarks don't measure" below.

## The Swift to C++ boundary

Only two kinds of call cross from Swift into C++ while the app runs. Everything else runs in C++ on C++ threads:

| Where (WalkieSession.swift) | Call | How often |
|---|---|---|
| Mic and speaker-tap callbacks | `pushNearEnd` / `pushFarEnd` | Once per buffer of audio |
| Playback timer | `popPlayback` | Once per **sample**: 160 calls every 10 ms |

`BoundaryBenchmarks` makes these calls from Swift. Its first two rows have the same names as two rows in `CoreBenchmarks` and do the same work. **Swift time minus C++ time is the cost of the crossing.**

At the time of writing, the difference is about 0.04 to 0.08 µs per frame. That's one or two clock steps, so it's barely measurable. Swift's C++ interop calls the C++ function directly; it doesn't convert or copy anything on the way. So for optimising, **ignore the boundary and measure the core in C++.** Check the boundary again if you add a Swift call that runs per sample or that passes Swift arrays or strings.

## Rules every benchmark here follows

These rules prevent the most common benchmarking mistakes. Each one has bitten this project or projects like it.

1. **Time only what you mean to time.** Put the work between `start()` and `stop()`. Setup, checks and cleanup go outside. The harness stops the program if a benchmark calls them in the wrong order.
2. **Check that the work really happened.** After `stop()`, check the counts and the sample values. The old benchmark gave believable numbers while it was mostly timing *failed* pushes into a full queue (DISCOVERIES.md, entry 1). Checks also stop the compiler from deciding the result is unused and deleting the work.
3. **Leave things as you found them.** Every run must start with the queues in the same state. Otherwise run 5,000 does different work from run 1.
4. **Use checks that survive release builds.** `assert()` is deleted in release builds, and benchmarks only run in release. Use `bench::require` (C++) or `require` (Swift).
5. **Warm up first.** The first runs are slow because memory isn't in the CPU's cache yet and the CPU hasn't reached full speed. The harness throws away at least 0.2 s of runs first. Before this was added, the first benchmark in each program looked up to 3× slower than it really was.
6. **Use realistic input.** The processing benchmark feeds WebRTC changing audio with an echo in it. The old benchmark fed it the same 160-sample ramp every time. Measured with the same harness, the ramp gave a p50 of 55 µs and a p99 of 64 µs. Audio like this gives about 78 µs and 130 µs, so the ramp hid half the cost of the slow frames.

## Adding a benchmark

In `Core/main.cpp`:

```cpp
bench::run("what you're timing, in plain words", [&](bench::Stopwatch &sw) {
  // setup (not timed)
  sw.start();
  // the work
  sw.stop();
  // checks and cleanup (not timed)
});
```

`Boundary/main.swift` works the same way with `benchmark("name") { sw in ... }`. Put a new benchmark in the section for the layer it measures. If it has a Swift twin, give the two the same name.

The harness itself is `Core/Harness.hpp` (about 100 lines) and its Swift copy `Boundary/Harness.swift`. They're short so you can read them and see exactly what the numbers mean.

## What the benchmarks don't measure

- **Delay, glitches, several threads and real timing.** The benchmarks run frames back to back on one thread. The simulated call covers all of these.
- **Audio quality.** That's `tools/eval/`.

## Why a hand-written harness?

Most C++ projects use **Google Benchmark**. It's excellent at "how long does this take on average". To get a precise average it times batches of runs together, so it can't show how slow the slowest single frame was. For audio, that is the number that matters most. The harness here is short enough to read in one go, and the C++ and Swift versions work identically, so their results can be compared directly.

The previous Swift benchmarks used Google's `swift-benchmark`, which was archived in 2022 and is no longer maintained.
