// Benchmarks/Core/Harness.hpp
//
// A small timing harness. It is about 100 lines on purpose, so you can read
// all of it and know exactly what the numbers mean.
//
// The Swift harness in Benchmarks/Boundary/Harness.swift does the same steps
// with the same clock and prints the same columns, so the two programs'
// results can be compared row by row.
//
// What one benchmark run does:
//   1. Warm up: run your code at least `warmup` times, and for at least
//      kMinWarmupNs, and throw those timings away. The first runs are slower
//      for reasons that have nothing to do with your code: memory isn't in
//      the CPU cache yet, and the CPU may still be at a low clock speed.
//      WebRTC also needs a few seconds of audio to settle.
//   2. Run it `iterations` more times, timing each run on its own.
//   3. Sort the times and print the typical one (p50) and the slow ones (p99,
//      p99.9, max). For audio, the slow ones matter most: one late frame is a
//      glitch you can hear, even if the average is fine.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/sysctl.h>
#include <time.h>
#include <vector>

namespace bench {

// The time budget for one frame: a new 10 ms frame arrives every 10 ms.
constexpr double kFrameBudgetNs = 10'000'000.0;

// Warm up for at least this long, however fast the code is. With a count
// alone, 1,000 runs of a 0.5 us benchmark take 0.5 ms, which is too short for
// the CPU to reach full speed. The first benchmark in the program then looked
// slower than the others, for no reason to do with its code.
constexpr uint64_t kMinWarmupNs = 200'000'000; // 0.2 s

// Nanoseconds since boot. CLOCK_UPTIME_RAW is the Mac's raw hardware clock.
// The Swift harness reads the same clock.
inline uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// Stops the program if a check fails. Unlike assert(), it is not removed in
// release builds, and benchmarks only make sense in release builds.
inline void require(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "\nCHECK FAILED: %s\n", what);
    std::exit(1);
  }
}

// Your benchmark gets one of these. Call start() just before the work you
// want timed and stop() just after it. Everything outside start()..stop()
// (setup, checks, cleanup) is not counted.
class Stopwatch {
public:
  void start() {
    require(!running_, "start() called twice without stop()");
    running_ = true;
    begin_ = nowNs();
  }
  void stop() {
    const uint64_t end = nowNs(); // read the clock first, then do bookkeeping
    require(running_, "stop() called without start()");
    running_ = false;
    elapsed_ = end - begin_;
    laps_++;
  }
  uint64_t elapsedNs() const { return elapsed_; }
  int laps() const { return laps_; }

private:
  uint64_t begin_ = 0;
  uint64_t elapsed_ = 0;
  int laps_ = 0;
  bool running_ = false;
};

struct Options {
  int warmup = 1'000;
  int iterations = 10'000;
};

// The smallest step the clock can measure. Any time shorter than this shows
// up as 0 or as one step, so results close to it are rough.
inline uint64_t clockResolutionNs() {
  uint64_t best = UINT64_MAX;
  for (int i = 0; i < 1'000; ++i) {
    const uint64_t a = nowNs();
    uint64_t b = nowNs();
    while (b == a) {
      b = nowNs();
    }
    best = std::min(best, b - a);
  }
  return best;
}

inline std::string cpuName() {
  char name[256] = {};
  size_t size = sizeof(name);
  if (sysctlbyname("machdep.cpu.brand_string", name, &size, nullptr, 0) != 0) {
    return "unknown CPU";
  }
  return name;
}

// Nearest-rank percentile: the value that `fraction` of the runs were at or
// below. `sorted` must already be sorted.
inline uint64_t percentile(const std::vector<uint64_t> &sorted,
                           double fraction) {
  size_t rank = static_cast<size_t>(fraction * sorted.size() + 0.999999);
  rank = std::clamp<size_t>(rank, 1, sorted.size());
  return sorted[rank - 1];
}

inline void printHeader(const char *title) {
#ifdef __OPTIMIZE__
  const char *build = "release (optimised)";
#else
  const char *build = "DEBUG - timings are meaningless, use: swift run -c "
                      "release";
#endif
  std::printf("%s\n", title);
  std::printf("CPU: %s | build: %s | clock step: %llu ns\n", cpuName().c_str(),
              build, static_cast<unsigned long long>(clockResolutionNs()));
  std::printf("Times are per run, in microseconds (1 us = 1,000 ns). "
              "Budget = p99 as a share of the 10 ms per frame.\n\n");
  std::printf("%-46s %9s %9s %9s %9s %8s\n", "benchmark", "p50", "p99",
              "p99.9", "max", "budget");
}

inline void printSection(const char *name) { std::printf("\n-- %s\n", name); }

template <typename Body>
void run(const char *name, Body body, Options options = {}) {
  std::vector<uint64_t> times;
  times.reserve(static_cast<size_t>(options.iterations));

  auto runOnce = [&body] {
    Stopwatch stopwatch;
    body(stopwatch);
    require(stopwatch.laps() == 1,
            "a benchmark must call start() and stop() exactly once per run");
    return stopwatch.elapsedNs();
  };

  const uint64_t warmupStart = nowNs();
  for (int i = 0; i < options.warmup || nowNs() - warmupStart < kMinWarmupNs;
       ++i) {
    runOnce(); // timing thrown away
  }
  for (int i = 0; i < options.iterations; ++i) {
    times.push_back(runOnce());
  }

  std::sort(times.begin(), times.end());
  const auto us = [](uint64_t ns) { return ns / 1'000.0; };
  const uint64_t p99 = percentile(times, 0.99);
  std::printf("%-46s %9.3f %9.3f %9.3f %9.3f %7.3f%%\n", name,
              us(percentile(times, 0.50)), us(p99),
              us(percentile(times, 0.999)), us(times.back()),
              100.0 * p99 / kFrameBudgetNs);
  std::fflush(stdout);
}

} // namespace bench
