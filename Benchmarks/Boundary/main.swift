// Benchmarks/Boundary/main.swift
//
// How much does calling the C++ core from Swift cost?
//
// Run from the repo root (release only; debug timings are meaningless):
//   swift run -c release BoundaryBenchmarks
//
// Only a few places in the app cross from Swift into C++. Everything else
// (processing, sending, receiving) runs in C++ on C++ threads, so it is
// measured in Benchmarks/Core instead. The crossings in WalkieSession.swift:
//
//   mic and speaker-tap callbacks   pushNearEnd / pushFarEnd, 1 call per buffer
//   playback timer, every 10 ms     popPlayback, 1 call per sample (160 calls)
//
// The first two rows below have the same names as two rows in
// Benchmarks/Core, and do the same work. Subtract the C++ time from the Swift
// time to get the cost of crossing from Swift.

import AudioProcessingCpp

let frameSize = Int(kSamplesPerFrame)
let input: [Int16] = (0..<frameSize).map { Int16($0) }

printHeader("Boundary benchmarks: the same calls, made from Swift")
printSection("AudioBridge (compare with the same rows in Benchmarks/Core)")

do {
    // The playback queue is used because it has both push and pop. pushNearEnd
    // and pushFarEnd run the same C++ code as pushPlayback.
    var bridge = AudioBridge()
    var output = [Int16](repeating: 0, count: frameSize)

    benchmark("AudioBridge: push one frame (1 call)") { sw in
        sw.start()
        let pushed = input.withUnsafeBufferPointer { ptr in
            bridge.pushPlayback(ptr.baseAddress, Int32(frameSize))
        }
        sw.stop()

        require(Int(pushed) == frameSize, "every sample fitted")
        for i in 0..<frameSize {
            require(bridge.popPlayback(&output[i]), "cleanup pop")
        }
        require(output == input, "samples came back unchanged")
    }

    // Written like WalkieSession.makePlaybackBuffer: one call per sample.
    benchmark("AudioBridge: pop one frame (160 calls)") { sw in
        let pushed = input.withUnsafeBufferPointer { ptr in
            bridge.pushPlayback(ptr.baseAddress, Int32(frameSize))
        }
        require(Int(pushed) == frameSize, "setup push")
        var popped = 0

        sw.start()
        for i in 0..<frameSize {
            var sample: Int16 = 0
            if bridge.popPlayback(&sample) {
                output[i] = sample
                popped += 1
            }
        }
        sw.stop()

        require(popped == frameSize, "every pop succeeded")
        require(bridge.queuedPlayback() == 0, "queue is empty again")
        require(output == input, "samples came back unchanged")
    }

    // WalkieSession's mic callback copies the bridge before every push
    // (`var bridge = audioBridge`), because a C++ method that changes the
    // object needs a `var` in Swift. Copying an AudioBridge copies a
    // shared_ptr, which costs a little. Compare this row with the
    // "push one frame (1 call)" row above to see how much.
    benchmark("AudioBridge: copy, then push one frame") { sw in
        sw.start()
        var copy = bridge
        let pushed = input.withUnsafeBufferPointer { ptr in
            copy.pushPlayback(ptr.baseAddress, Int32(frameSize))
        }
        sw.stop()

        require(Int(pushed) == frameSize, "every sample fitted")
        for i in 0..<frameSize {
            require(bridge.popPlayback(&output[i]), "cleanup pop")
        }
        require(output == input, "samples came back unchanged")
    }
}
