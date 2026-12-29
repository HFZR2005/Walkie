// Benchmarks/Boundary/Harness.swift
//
// The Swift copy of Benchmarks/Core/Harness.hpp. It runs the same steps,
// reads the same clock and prints the same columns, so a row here can be
// compared directly with the C++ row of the same name. Read the C++ file for
// the full explanation; this one only notes where Swift differs.

import Foundation  // for String(format:); also brings in Darwin

let frameBudgetNs = 10_000_000.0
let minWarmupNs: UInt64 = 200_000_000  // 0.2 s; see Harness.hpp for why

func nowNs() -> UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }

// precondition() would also work, but this prints the same message as the C++
// version. (assert() is removed in release builds, so it can't be used.)
func require(_ ok: Bool, _ what: String) {
    if !ok {
        fputs("\nCHECK FAILED: \(what)\n", stderr)
        exit(1)
    }
}

struct Stopwatch {
    private var begin: UInt64 = 0
    private(set) var elapsedNs: UInt64 = 0
    private(set) var laps = 0
    private var running = false

    mutating func start() {
        require(!running, "start() called twice without stop()")
        running = true
        begin = nowNs()
    }

    mutating func stop() {
        let end = nowNs()
        require(running, "stop() called without start()")
        running = false
        elapsedNs = end - begin
        laps += 1
    }
}

func clockResolutionNs() -> UInt64 {
    var best = UInt64.max
    for _ in 0..<1_000 {
        let a = nowNs()
        var b = nowNs()
        while b == a { b = nowNs() }
        best = min(best, b - a)
    }
    return best
}

func cpuName() -> String {
    var size = 0
    sysctlbyname("machdep.cpu.brand_string", nil, &size, nil, 0)
    var name = [CChar](repeating: 0, count: max(size, 1))
    guard sysctlbyname("machdep.cpu.brand_string", &name, &size, nil, 0) == 0 else {
        return "unknown CPU"
    }
    return String(decoding: name.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
}

func percentile(_ sorted: [UInt64], _ fraction: Double) -> UInt64 {
    let rank = Int((fraction * Double(sorted.count)).rounded(.up))
    return sorted[min(max(rank, 1), sorted.count) - 1]
}

func pad(_ text: String, _ width: Int) -> String {
    text.count >= width ? text : text + String(repeating: " ", count: width - text.count)
}

func column(_ value: Double, decimals: Int = 3, width: Int = 9) -> String {
    let text = String(format: "%.\(decimals)f", value)
    return String(repeating: " ", count: max(0, width - text.count)) + text
}

func printHeader(_ title: String) {
    #if DEBUG
    let build = "DEBUG - timings are meaningless, use: swift run -c release"
    #else
    let build = "release (optimised)"
    #endif
    print(title)
    print("CPU: \(cpuName()) | build: \(build) | clock step: \(clockResolutionNs()) ns")
    print("Times are per run, in microseconds (1 us = 1,000 ns). "
        + "Budget = p99 as a share of the 10 ms per frame.\n")
    print(pad("benchmark", 46), "      p50", "      p99", "    p99.9", "      max", "  budget")
}

func printSection(_ name: String) { print("\n-- \(name)") }

func benchmark(
    _ name: String, warmup: Int = 1_000, iterations: Int = 10_000,
    _ body: (inout Stopwatch) -> Void
) {
    var times: [UInt64] = []
    times.reserveCapacity(iterations)

    func runOnce() -> UInt64 {
        var stopwatch = Stopwatch()
        body(&stopwatch)
        require(stopwatch.laps == 1,
                "a benchmark must call start() and stop() exactly once per run")
        return stopwatch.elapsedNs
    }

    let warmupStart = nowNs()
    var warmed = 0
    while warmed < warmup || nowNs() - warmupStart < minWarmupNs {
        _ = runOnce()  // timing thrown away
        warmed += 1
    }
    for _ in 0..<iterations {
        times.append(runOnce())
    }

    times.sort()
    let us = { (ns: UInt64) in Double(ns) / 1_000 }
    let p99 = percentile(times, 0.99)
    print(pad(name, 46),
          column(us(percentile(times, 0.50))), column(us(p99)),
          column(us(percentile(times, 0.999))), column(us(times.last!)),
          column(100 * Double(p99) / frameBudgetNs, width: 7) + "%")
}
