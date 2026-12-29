# Discoveries

What we've learned about Walkie's performance and bugs, including ideas that didn't work.

Each entry says how sure we are:

- **Measured**: we ran a test and saw it.
- **Found in the code**: we can see the problem by reading the code, but haven't measured its effect.

All timings are from an Apple M3 Mac. They will differ on other machines, and a little between runs.

## Some background

**Frame:** 10 ms of audio, which is 160 samples at 16,000 samples per second. A new frame arrives every 10 ms, so on average we must process each one in less than 10 ms or we fall behind.

**Ring buffer:** a fixed-size queue that wraps around to the start when it reaches the end. We use four of them to pass audio between threads. In each one, only one thread adds samples and only one removes them, so we don't need locks. `head` is where the next sample is written, and `tail` is where the next one is read.

**p50, p99 and p99.9:** p50 is the middle result: half the runs were faster. 99% of runs were at or below p99, and 99.9% were at or below p99.9. We look at the high ones because an average can hide the rare slow frames that cause audio glitches.

## 1. Our old benchmark was timing the wrong thing

*30 November 2026. Measured. Fixed.*

The old "push" benchmark added samples to one queue but emptied a different one. The first queue could hold 16,383 samples, so it filled up, and pushes began to fail in iteration 103. With up to a million iterations, we were mostly timing **failed pushes**.

The "drain" benchmarks had the opposite problem. They emptied the queue once, then kept timing an empty queue. Their result was 42 ns, about one tick of the Mac's clock, so it told us almost nothing.

**The fix:** every iteration now starts and ends with empty queues. We also check that no samples were lost, and the benchmark stops if a check fails.

**What we learned:** a benchmark can give believable numbers while measuring the wrong thing. Check that the work really happened, as well as how long it took.

## 2. Processing uses only a small part of the 10 ms

*30 November 2026. Measured on one thread, using the fixed benchmark and the original ring buffer.*

| What we timed (one frame) | p50 | p99 | p99.9 |
|---|---:|---:|---:|
| Push and pop | 0.71 µs | 0.83 µs | 1.13 µs |
| Push and process, with WebRTC turned off | 1.33 µs | 1.63 µs | 3.92 µs |
| Push and process, with WebRTC turned on | 55.0 µs | 68.0 µs | 115 µs |

WebRTC does the echo cancellation, noise reduction and volume control. With it on, a typical frame takes 55 µs. The limit is 10,000 µs, so that's only about **0.55%** of the time we have.

This suggests we should look next at how long audio spends **waiting**, in queues or for a thread to wake up. We haven't measured that yet.

This is not the delay from one person's microphone to the other person's speaker. The benchmark doesn't include the audio hardware, the network, or threads working at the same time. It also uses the same artificial audio over and over, and runs frames back to back instead of every 10 ms. The push and pop time includes the cost of calling C++ from Swift, including one call for every sample popped.

**Still unexplained:** one later run with WebRTC on had a p99.9 of 3.12 ms, and its slowest frame took 28.9 ms. In a live call, 28.9 ms is almost three frames' worth of time. That run came after we changed the memory layout (see entry 3), but we don't know if the change caused it. Other activity on the Mac is another possibility. To find out, we need to switch between the old and new layouts and run each several times.

## 3. Spacing out the ring buffer's data didn't make it faster

*30 November 2026. Measured.*

**The idea:** CPUs move memory around in blocks called **cache lines**, which are 128 bytes on this Mac. Suppose two cores use different variables on the same cache line. When one core changes its variable, the other core may have to fetch the whole line again, even though its own variable didn't change. This is called **false sharing**, and it can slow a program down.

In our original ring buffer, `tail` and the start of the audio data were always on the same cache line. `head` could be on it too, depending on where the ring buffer was in memory. We tried to fix this in two steps:

| Version | `head` starts at byte | `tail` starts at byte | Audio data starts at byte |
|---|---:|---:|---:|
| Original | 0 | 64 | 72 |
| Step 1: align `head` and `tail` to 128 bytes | 0 | 128 | 136 |
| Step 2: align the audio data too | 0 | 128 | 256 |

Step 1 wasn't enough, because `tail` and the start of the audio data were still on the same line. Step 2 puts all three on separate lines.

**The first test:** after step 1, our normal benchmark showed no clear change. But it couldn't have shown false sharing anyway, because it uses one thread. False sharing needs at least two cores using the same cache line.

**A better test:** we had one thread push 20 million samples while another popped them. We did this 21 times for each version, and repeated the whole test three times. The table shows the median time per sample:

| Version | Test 1 | Test 2 | Test 3 |
|---|---:|---:|---:|
| Original, starting on a 128-byte boundary | 34.5 ns | 22.9 ns | 33.7 ns |
| Original, starting 64 bytes after a boundary | 37.5 ns | 35.3 ns | 37.3 ns |
| Step 1 | 37.2 ns | 35.1 ns | 37.6 ns |
| Step 2 | 37.1 ns | 35.4 ns | 37.7 ns |
| Step 2, plus saved indices (explained below) | 35.7 ns | 31.1 ns | 35.6 ns |

Neither step made it clearly faster. The original was the fastest version in all three tests when it started on a 128-byte boundary. That doesn't prove it's always best: results varied between tests, and macOS doesn't let us choose exactly which core runs each thread. The threads also ran as fast as they could, unlike in a real call.

**Why didn't it help?** We don't know for certain. One possible reason is **true sharing**, where both threads really do need the same data. To check whether the queue is full, `push` reads `tail`, which the other thread changes. To check whether it's empty, `pop` reads `head`, which the other thread also changes. Moving the variables apart doesn't remove the need to share them. To test this explanation, we would need to measure what the CPU caches are doing.

We also tried **saving a copy of the other thread's index**, and only reading the real one when the queue looked full or empty. This was about 4-12% faster than step 2 alone. It was only a test and isn't in the project.

**Where things stand:** step 2 is in the code for now, but we haven't seen a benefit from it.

**What we learned:** a good theory still needs testing, and the test must be able to show the problem. "It didn't help" is a useful result too.

## 4. Some audio delay may never go away

*30 November 2026, updated 1 December. The delay was found in the code, but hasn't been measured or fixed. Losing samples when a queue is full was measured. We now count them, but they are still lost.*

If audio is added to a queue as fast as it's removed, anything already waiting in the queue **stays there**. At our sample rate, every 16 waiting samples add 1 ms of delay. We found three ways this could happen:

- **When a call starts:** echo cancellation needs two inputs: the microphone, and the sound going to the speaker. We start recording the microphone first, so its audio can build up while it waits for the other input. After that, we remove the same amount from both queues, so the extra microphone audio stays there.
- **When audio arrives late:** if the playback queue is empty, we play silence. When the late audio arrives, we play that too, instead of skipping it to catch up. This can add delay each time it happens.
- **When two devices' clocks differ:** no two audio clocks run at exactly the same speed. If the sender's is slightly faster, the playback queue slowly fills up. If it's slightly slower, the queue runs out and we get gaps.

A full queue holds about one second of audio. When it's full, we throw away the **new** samples and keep the old ones, which is usually the wrong choice for a live call. The code also used to hide this. When we added 20,000 samples to the playback queue, it kept 16,383, lost the rest, and still returned `true`. Now each push returns how many samples fitted, and each queue counts the ones it lost. The app doesn't show these counts yet.

**How to check:** record how many samples are in each queue during a 10-minute call, and count any that are thrown away. If extra delay is there from the start and never goes away, startup is a likely cause. Sudden jumps that don't go back down could come from late audio. A slow, steady rise could come from clock differences.

## 5. Four bugs worth learning from

*1 December 2026. Bugs 1-3 were measured in small test programs, and bug 4 was found in the code. All are fixed.*

We fixed some simpler bugs too. These four are here because the same mistakes can happen in many other programs.

### A packet that was too long looked valid

Our packets were 324 bytes, so we made the receive buffer 324 bytes and checked that we had received exactly 324. But if a UDP packet doesn't fit in the buffer, the extra bytes are **thrown away**. With the call we use, a 1,000-byte packet also looked like 324 bytes, so it passed the check.

**The fix:** we made the buffer one byte bigger than a valid packet. A packet that's too long now fills that extra byte, so its size is wrong and we reject it.

**What we learned:** make sure a check can actually see the problem it's looking for. Our old benchmark (entry 1) had a similar problem.

### Checking packet order is harder than it looks

UDP packets can get lost, arrive twice, or arrive in the wrong order. Each packet has a **sequence number** that goes up by one, but we never checked it, so we played repeated and old packets as if they were new.

It seems easy to fix: only accept a packet if its number is higher than the last one. But that goes wrong in two cases:

- **The sender restarts.** Its numbers go back to 0. If the last number was 60,000, we would ignore its audio until it passed 60,000 again. At 100 packets per second, that's **10 minutes of silence**. Now each sender picks a random **session ID** when it's created and puts it in every packet. When the ID changes, we start checking the numbers from the beginning again.
- **The number gets too big.** A 32-bit number goes up to 4,294,967,295, then **wraps around** to 0. So 0 can be newer than 4,294,967,295. We now calculate `new - last` using unsigned numbers, which wrap around too. Here, `0 - 4,294,967,295` gives 1, so we know the new packet is one ahead. If the result is 0, it's a repeat. If it's 2,147,483,648 (half the range) or more, we treat the packet as old. This would take over a year to happen in a call, but it's easy to test by starting near the limit.

The session ID makes each packet 328 bytes, so **both devices need the new version**. The ID only helps us spot restarts. It doesn't prove who sent a packet, so it isn't a security feature.

We drop late packets instead of putting them back in order. To reorder them, we would need a **jitter buffer**, which holds packets for a short time before playing them. That would add some delay.

**What we learned:** think about what happens when a counter restarts or reaches its limit. Trading systems have to handle this too, because market data messages often have sequence numbers. But they usually can't just skip a lost update, because their view of the market could then be wrong. They need to get the missing data back.

### Waiting for a thread without telling it to stop

`AudioBridge` has a worker thread that runs until `running` becomes false. When an `AudioBridge` was deleted, it waited for the thread to finish but never set `running` to false. The thread kept running, so the wait never ended.

There was a similar problem when starting. Calling `start()` twice replaced a C++ `std::thread` object while its thread was still running. C++ ends the whole program if you do that.

**The fix:** deleting an `AudioBridge` now calls `stop()`, which tells the thread to stop and *then* waits for it. Calling `start()` again while it's running does nothing.

**What we learned:** whatever starts a thread should also be responsible for stopping it. Tell it to stop first, then wait. Rust's `JoinHandle` works differently: if you drop it without calling `join()`, the thread keeps running on its own. That avoids this crash, but you still have to tell the thread to stop.

### Keeping a reference for too long

Swift passed `&audioBridge` to `Network`, which kept a C++ reference to use later. But Swift only promises that the address is valid **during the call**. After that, the reference could point to the wrong memory. It may seem to work for a long time, then fail when something unrelated changes.

**The fix:** `Network` and `Receiver` each keep their own `AudioBridge`. This doesn't copy the audio. Each `AudioBridge` holds a `shared_ptr` to the same queues, and they stay in memory until the last one is gone.

**What we learned:** whenever code keeps a reference, ask what keeps the original object alive. In safe Rust, the compiler checks this. You would need to show that the object lives long enough, or share ownership, for example with `Arc`. But the compiler can't check what code in another language does.

### How we tested the fixes

We added 10 tests, making 19 in total. The new ones cover full queues, starting and stopping, setup errors, and real UDP packets sent within the Mac. They all pass, including with tools that look for memory errors (AddressSanitizer), undefined behaviour (UndefinedBehaviorSanitizer) and unsafe data sharing between threads (ThreadSanitizer). These tools only check code that the tests run, and we didn't use them on the Swift code or rebuild WebRTC with them.

Passing tests don't prove that the tests can catch bugs. So, in a separate copy of the code, we broke nine parts of the fixes, one at a time. **The tests caught all nine.** This is called **mutation testing**. We didn't do this for the reference bug, because using a bad reference doesn't always cause a visible error.

## 6. A new benchmark setup, and what it showed

*28 December 2026. Measured on one thread.*

The benchmarks moved to `Benchmarks/` (see its README). `CoreBenchmarks` times the C++ code with no Swift involved. `BoundaryBenchmarks` makes the same calls from Swift, so the difference between them is the cost of calling from Swift. Both use the same small harness and the same clock. Google's `swift-benchmark` was dropped because it was archived in 2022.

Writing it showed three things:

- **The first benchmark in a program looked slow for no reason.** Warm-up was 1,000 runs. For a 0.3 µs benchmark, that is 0.3 ms, too short for the CPU to reach full speed. The raw ring buffer looked slower than `AudioBridge`, which does the same work plus more. Warm-up now lasts at least 0.2 s, and the results agree between runs.
- **Fake audio made WebRTC look faster.** With the old repeated ramp, WebRTC took 55 µs (p50) and 64 µs (p99). With changing audio that has an echo in it, it took 78 µs and 130 µs, in the same harness, in two runs each. That's still only about 1.3% of the 10 ms budget.
- **Calling from Swift costs almost nothing.** The same push or pop of one frame took about 0.04 to 0.08 µs longer from Swift, which is one or two steps of the 41 ns clock. That includes `popPlayback`, which the app calls 160 times per frame. Swift calls the C++ functions directly.

**What we learned:** a benchmark's warm-up and its input can change the answer as much as the code can. When optimising, measure the C++ core directly. WebRTC is over 99% of its time.

## 7. The simulated call: where the delay comes from

*28 December 2026. Measured with `CallSimulator` (see Benchmarks/README.md). It covers the C++ only: no audio hardware, no Swift layer, and a fake network on localhost.*

**On a perfect network, A's mic to B's speaker took 30 ms.**

- **10 ms is the tick.** The fake sound card adds a frame, and B's speaker takes it out at the next tick, 10 ms later.
- **20 ms is inside WebRTC.** With `--webrtc off` the delay was 10 ms. Pushing frames straight through `AudioBridge` with no threads or network gave exactly 0 ms with WebRTC off and 20 ms with it on. So WebRTC, with our settings, holds audio back by 20 ms. We don't know yet which part does it. Turning parts off one at a time would tell us.

**One late frame adds 10 ms for the rest of the call.** This was predicted in entry 4, and now we've seen it. In two of three 60-second runs on a perfect network, one or two frames arrived late. B played silence, then played the late frame afterwards instead of skipping it. The delay went from 30 ms to 40 ms and stayed there. The network was perfect and the simulator's own clock was never more than 0.07 ms late. So the late frame came from our own threads: the processing worker and the sender each sleep 1 ms at a time, and the receiver is an ordinary thread.

**A wobbly network causes constant glitches.** With 0-20 ms of random network delay and 1% loss, B's speaker was missing audio in 810 of about 5,900 frames. Only 49 packets were lost. Another 775 arrived after a later packet, and the receiver throws those away. A **jitter buffer** (a short wait so packets can be put back in order) would trade a little delay for far fewer glitches.

**Not explained yet:** in that run, A's mic queue once held 90 ms of audio. That means A's processing thread didn't run for about 90 ms.

**A mistake worth remembering:** the first version gave B's mic markers too, at the same moments as A's. They would have travelled back to A as "echo", and A's echo canceller could have removed some of A's markers. Test signals going both ways should be different.

## 8. Head drop on the playback queue

*28 December 2026. Measured with `CallSimulator --playback-max`. The app doesn't use it yet.*

`AudioBridge::trimPlayback(max)` throws away the oldest waiting audio so that at most `max` samples are left. The speaker side calls it just before playing each frame. It has to be the speaker side: dropping the oldest means moving the queue's read position, which only the reading thread may do in a queue without locks.

The limit counts the frame that's about to be played. So 10 ms means "no slack", and 20 ms allows one extra frame (10 ms) to wait.

**Perfect network, three 60-second runs each:**

| Limit | Runs where delay built up | Delay at end | Audio skipped |
|---|---|---|---|
| none | 1 of 3 | 30 or 40 ms | 0 |
| 10 ms | 0 of 3 | always 30 ms | 0-30 ms per run |
| 20 ms | 2 of 3 | 30 or 40 ms | 0 |

A 10 ms limit stopped the build-up. A 20 ms limit allows exactly one frame of build-up, which is what happened.

**Network with 0-20 ms random delay, one 60-second run each:**

| Limit | Glitch frames | Audio skipped | Markers found |
|---|---|---|---|
| none | 742 | 0 | 52 of 58 |
| 10 ms | 1,917 | 11.75 s | 38 of 58 |
| 20 ms | 927 | 1.75 s | 51 of 58 |
| 30 ms | 760 | 0 | 54 of 58 |
| 40 ms | 752 | 0 | 55 of 58 |

On a wobbly network, a tight limit makes things much worse: it throws away audio that arrived a little early and then runs out. The ~750 glitches that remain with no limit aren't caused by build-up. They come from packets that arrive out of order, which the receiver throws away. Head drop can't fix those; a jitter buffer that puts packets back in order could.

**What we learned:** head drop fixes delay that builds up from the occasional late frame, but the right limit depends on how wobbly the network is. Too tight trades delay for lots of skipped audio. This is the trade-off a jitter buffer manages by changing its target as conditions change. The uniform 0-20 ms jitter used here is harsher than most home Wi-Fi, so real numbers should come from measuring a real network.

## 9. Our own threads sometimes take 26 ms to send a frame

*28 December 2026. Measured with the packet timing in `CallSimulator`, on a perfect network.*

The fake network now records when every packet arrives and leaves, so we can see how long after its tick each packet left A. On a perfect network, in two 30-second runs:

| | p50 | p99 | max |
|---|---|---|---|
| Run 1 | 1.86 ms | 3.14 ms | 9.87 ms |
| Run 2 | 1.93 ms | 6.40 ms | 26.06 ms |

Typically a frame leaves about 2 ms after its tick, which matches the processing worker and the sender each sleeping in 1 ms steps. But sometimes it takes over 10 ms, so the frame misses B's next tick. That is what causes the delay build-up in entries 7 and 8, with no network problem at all. In run 2, 0.5% of packets took longer than 10 ms.

**Next:** wake the processing and sending threads when there's work, instead of having them sleep 1 ms at a time and check. Then compare `left A` p99 and max before and after.

## 10. Waking the worker when audio arrives

*28 December 2026. Measured with `CallSimulator`, perfect network, three 60-second calls before and after.*

The processing worker used to poll: process anything ready, and if there was nothing, sleep 1 ms and check again. Now each `pushNearEnd` / `pushFarEnd` rings a "doorbell" (a `dispatch_semaphore`), and the worker sleeps until it's rung, with a 20 ms safety net. It's a semaphore, not a condition variable, because the mic callback runs on the sound card's real-time thread and must never wait for a lock. A semaphore counts its rings, so a ring that comes before the worker starts waiting isn't lost.

`left A`, in ms after the tick that made the frame:

| | p50 | p99 | max | Delay built up |
|---|---|---|---|---|
| Before (polling) | 1.83-1.86 | 3.07-3.31 | 12.8-25.3 | 3 of 3 runs (to 40, 40, 60 ms) |
| After (doorbell) | 1.16-1.18 | 2.01-2.11 | 12.4-15.9 | 3 of 3 runs (to 40 ms each) |

Typical and p99 times dropped by about 0.7 and 1.1 ms. The worst case got a bit better but is still over 10 ms, so a frame still misses its slot about once a minute.

**What this tells us:** polling wasn't the whole story. The remaining ~1.2 ms is mostly the simulator's 1 ms send loop, which still polls like the app's 1 ms `Timer`. The rare 12-16 ms delays are most likely the worker or the sender being woken late because they're ordinary-priority threads: a semaphore says *when* to wake, but macOS still decides how soon an ordinary thread actually runs. We can't yet tell which of the two it is.

A new test, `worker_wakes_when_audio_arrives`, checks the typical wake-up is under 5 ms. With the ringing removed it fails, at 21 ms, which is the safety net.

**Next:** make the worker a real-time thread, then send straight from the worker instead of from a 1 ms timer. Measure after each.

## 11. Making the worker a real-time thread

*29 December 2026. Measured with `CallSimulator`, perfect network, three 60-second calls, compared with entry 10.*

The worker now calls `makeThisThreadRealtime(10, 1, 5)` (in `Realtime.hpp`) when it starts: every 10 ms, about 1 ms of CPU, done within 5 ms. The simulator's fake sound card uses the same function.

| | `left A` p50 | p99 | max | Delay built up |
|---|---|---|---|---|
| Polling (entry 10) | 1.83-1.86 | 3.07-3.31 | 12.8-25.3 | 3 of 3 runs |
| Doorbell (entry 10) | 1.16-1.18 | 2.01-2.11 | 12.4-15.9 | 3 of 3 runs |
| Doorbell + real-time worker | 1.19-1.25 | 2.02-2.21 | 6.6-11.0 | 1 of 3 runs |

The worst case roughly halved, and only one run in three had a frame miss its slot. p50 and p99 didn't change. That's expected: the typical ~1.2 ms is the 1 ms send loop, not the worker.

**Where the remaining late frame waits.** Each tick records how much audio is waiting before processing (A mic queue) and after processing but before sending (A output queue):

| | A mic max | A output max |
|---|---|---|
| Polling | 10, 10, 20 ms | 10, 0, 0 ms |
| Doorbell | 0, 10, 0 ms | 0, 10, 10 ms |
| Doorbell + real-time worker | **0, 0, 0 ms** | 10, 0, 0 ms |

With the real-time worker, audio was never left waiting to be processed at a tick. The one late frame was processed but not yet sent. So the remaining delay is in the send loop, which is still an ordinary thread polling every 1 ms. In the app, that's a `Timer` on the main thread, which is likely worse. These are snapshots once per tick, so this is evidence rather than proof.

**Next:** send straight from the worker after processing, and remove the 1 ms send loop.

## What to try next

- **Move to C++20** (decided 28 December 2026 to do later). Then replace the worker's `dispatch_semaphore` (marked `TODO(C++20)` in `AudioProcessing.cpp`) with `std::counting_semaphore`, or `std::atomic::wait` / `notify`. To switch: in `Package.swift`, replace the `-std=c++17` flags with `cxxLanguageStandard: .cxx20`; in the iPhone Xcode project, set `CLANG_CXX_LANGUAGE_STANDARD` to C++20 (4 places). The prebuilt WebRTC library can stay C++17: its Abseil settings (`absl/base/options.h`) only switch `any`, `optional`, `string_view` and `variant`, which are the same in C++17 and C++20. Check by building, running the tests, the benchmarks and the simulated call, and building the iPhone app.

In order of priority (updated 29 December 2026). Measure each change with three `CallSimulator` runs before and after.

1. **Send straight from the worker** after processing, and remove the 1 ms send loop (the app's main-thread `Timer`). Entry 11 points to it as the remaining cause of late frames. Likely design: `Network` gives the worker a "frame ready" callback, rather than a second doorbell.
2. **Find which part of WebRTC holds the 20 ms** (entry 7). Make the processing settings in the `AudioBridge` constructor settable, add a `--disable` option to `CallSimulator`, turn parts off one at a time, then confirm with only that part on.
3. **Use head drop in the app** (entry 8). Rename the limit to "extra delay allowed" (0 ms = keep only the frame about to play), and call `trimPlayback` from `WalkieSession` before each playback frame. Start at 0 ms for a calm LAN.
4. **A jitter buffer that reorders packets** and sets its target from measured arrival jitter (entries 7 and 8). Most glitches on a wobbly network are out-of-order packets that the receiver drops, not lost ones.
5. **Measure the Swift layer** ("level 2"): let `WalkieSession` take a fake mic and speaker, so its 3 pre-queued silent frames and 10 ms playback `Timer` are measured too.
6. **Measure real calls** ("level 3"): log queue sizes and packet timing to CSV, and measure true mouth-to-ear delay with a third microphone.
7. **Save results and compare automatically** against a baseline, instead of by eye.
8. **Explain the 90 ms stall** seen once in A's mic queue (entry 7).
9. Repeat the WebRTC benchmark with the old and new ring-buffer layouts to investigate the slow frames in entry 2.
10. Copy a whole frame into a queue, then update the index once, instead of 160 times. Untested. Queue operations are already under 1% of processing time, so this is unlikely to change delay in a call.











Questions to ask
  about the AC
    What does trading simulator bot mean? Simulated market and we have a trading bot? 
    presentation on what
    are we allowed to use any languages












