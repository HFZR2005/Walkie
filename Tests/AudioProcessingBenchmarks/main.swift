// Tests/AudioProcessingBenchmarks/main.swift
//
// Run from the repo root (release only; debug timings are meaningless):
//   swift run -c release AudioProcessingBenchmarks
//
// How to add a benchmark
//
// 1. Add a `benchmark("your name") { state in ... }` block below.
// 2. Put only the work you want timed between state.start() and state.end().
//    Do setup before start(), and checks and cleanup after end().
// 3. Leave every queue as you found it. A queue that fills up makes push fail,
//    and a queue that is already empty makes pop fail. Either way you end up
//    timing the failure path. Use requireCount to catch this.
//
// The bridges' worker threads are never started: everything here runs on one
// thread, so these numbers do not include cross-thread contention. Queue
// timings include the Swift -> C++ calls (one per sample for pop).

import AudioProcessingCpp
import Benchmark

let frameSize = Int(kSamplesPerFrame)

func ramp(_ count: Int, start: Int16 = 0) -> [Int16] {
    (0..<count).map { start + Int16($0) }
}

// precondition, not assert: assert is compiled out in release builds.
func requireCount(_ actual: Int, _ expected: Int, _ what: String) {
    precondition(actual == expected, "\(what): expected \(expected), got \(actual)")
}

let nearSamples = ramp(frameSize)
let farSamples = ramp(frameSize, start: 500)

// Playback is a lone ring with both push and pop exposed, so it can be measured
// without the processing step.
func addPlaybackBenchmark() {
    var bridge = AudioBridge()
    var popped = [Int16](repeating: 0, count: frameSize)

    benchmark("playback ring, push + pop one frame") { (state: inout BenchmarkState) in
        requireCount(Int(bridge.queuedPlayback()), 0, "playback before")
        var count = 0

        state.start()
        nearSamples.withUnsafeBufferPointer { ptr in
            _ = bridge.pushPlayback(ptr.baseAddress, Int32(frameSize))
        }
        while count < frameSize, bridge.popPlayback(&popped[count]) {
            count += 1
        }
        try state.end()

        requireCount(count, frameSize, "samples popped")
        requireCount(Int(bridge.queuedPlayback()), 0, "playback after")
        precondition(popped == nearSamples, "playback samples changed")
    }
}

// Times push near + push far + process. Draining the output is not timed, but
// must happen on every iteration or the output ring fills and drops samples.
func addProcessBenchmark(_ name: String, passthrough: Bool) {
    var bridge = AudioBridge()
    bridge.setPassthrough(passthrough)
    var output = [Int16](repeating: 0, count: frameSize)

    benchmark(name) { (state: inout BenchmarkState) in
        requireCount(Int(bridge.queuedNearEnd()), 0, "near before")
        requireCount(Int(bridge.queuedFarEnd()), 0, "far before")
        requireCount(Int(bridge.queuedOutput()), 0, "output before")

        state.start()
        nearSamples.withUnsafeBufferPointer { nearPtr in
            farSamples.withUnsafeBufferPointer { farPtr in
                _ = bridge.pushNearEnd(nearPtr.baseAddress, Int32(frameSize))
                _ = bridge.pushFarEnd(farPtr.baseAddress, Int32(frameSize))
            }
        }
        let frames = bridge.processAvailableFrames()
        try state.end()

        requireCount(Int(frames), 1, "frames processed")
        requireCount(Int(bridge.queuedOutput()), frameSize, "output queued")
        var count = 0
        while count < frameSize, bridge.popOutput(&output[count]) {
            count += 1
        }
        requireCount(count, frameSize, "output drained")
        if passthrough {
            precondition(output == nearSamples, "passthrough samples changed")
        }
    }
}

addPlaybackBenchmark()
addProcessBenchmark("push + process one frame, passthrough", passthrough: true)
addProcessBenchmark("push + process one frame, full APM", passthrough: false)

Benchmark.main()
