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

## What to try next

1. Repeat the WebRTC benchmark with the old and new layouts to investigate the slow frames.
2. Record the queue sizes and lost-sample counts during a call.
3. Copy a whole frame into the queue, then update the index once. Each side would update its index once per frame instead of 160 times. This may make the queue faster, but we haven't tested it. Queue operations already take little time, so it may not noticeably reduce the delay in a call.











Questions to ask
  about the AC
    What does trading simulator bot mean? Simulated market and we have a trading bot? 
    presentation on what
    are we allowed to use any languages












