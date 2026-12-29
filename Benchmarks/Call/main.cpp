// Benchmarks/Call/main.cpp
//
// A simulated call between two sides, A and B, on this Mac.
//
// Run from the repo root:
//   swift run -c release CallSimulator                    # perfect network
//   swift run -c release CallSimulator --jitter 30        # a wobbly network
//   swift run -c release CallSimulator --help             # all the options
//
// What's real: everything in C++. Each side has a real AudioBridge (queues,
// WebRTC, worker thread) and a real Network (UDP sender and receiver thread),
// sending real packets over localhost.
//
// What's faked:
//   - The sound card. Every 10 ms, this program puts one frame into each
//     side's mic queue and takes one frame out of each side's speaker queue,
//     the way the hardware would. What a side plays also goes into its
//     far-end queue, like the mixer tap in the app.
//   - The network. Packets go through a LossyLink, which can lose, delay and
//     reorder them on purpose (see LossyLink.hpp).
//   - The people. A's mic plays a test signal with a marker every second
//     (see Markers.hpp). B's mic is quiet noise.
//
// Not included: the Swift layer (WalkieSession's timers and player buffers),
// the audio hardware, and real Wi-Fi. Their delay comes on top of this.
//
// Each run writes its results to call-results/<date-time>/ :
//   summary.txt   the report printed at the end, plus the settings
//   markers.csv   when each marker was sent and how late it arrived
//   ticks.csv     every queue's size, every 10 ms
//   a_mic.wav     what went into A's mic
//   b_speaker.wav what came out of B's speaker. Listen to compare.

#include "AudioProcessing.hpp"
#include "Endpoint.hpp"
#include "LossyLink.hpp"
#include "Markers.hpp"
#include "Network.hpp"
#include "Realtime.hpp"
#include "constants.hpp"
#include "processAudio.hpp" // writeWav

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/sysctl.h>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
using Frame = std::array<int16_t, kSamplesPerFrame>;

namespace {

// -- Settings ----------------------------------------------------------------

struct Settings {
  int seconds = 60;
  LinkSettings link;
  bool webrtc = true;
  int playbackMaxMs = -1; // -1: never skip audio (how the app works today)
  int port = 47000; // uses this port and the next three
  std::string out;
};

void printHelp() {
  std::printf(
      "usage: CallSimulator [options]\n\n"
      "  --seconds N    length of the call (default 60)\n"
      "  --loss P       percent of packets lost on the way (default 0)\n"
      "  --delay MS     network delay added to every packet (default 0)\n"
      "  --jitter MS    plus a random extra delay of 0 to MS (default 0)\n"
      "  --seed N       which 'random' network to use (default 1)\n"
      "  --webrtc off   skip WebRTC processing (default on)\n"
      "  --playback-max MS  before each speaker frame, skip the oldest audio\n"
      "                 so at most MS ms is waiting (head drop). Must be at\n"
      "                 least 10, one frame. Default: never skip.\n"
      "  --port N       first of four free UDP ports (default 47000)\n"
      "  --out DIR      where to save results (default call-results/<time>)\n");
}

Settings parseArguments(int argc, char **argv) {
  Settings settings;
  for (int i = 1; i < argc; ++i) {
    const std::string name = argv[i];
    if (name == "--help" || name == "-h") {
      printHelp();
      std::exit(0);
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "%s needs a value\n\n", name.c_str());
      printHelp();
      std::exit(1);
    }
    const std::string value = argv[++i];
    if (name == "--seconds") settings.seconds = std::stoi(value);
    else if (name == "--loss") settings.link.lossPercent = std::stod(value);
    else if (name == "--delay") settings.link.delayMs = std::stod(value);
    else if (name == "--jitter") settings.link.jitterMs = std::stod(value);
    else if (name == "--seed") settings.link.seed = static_cast<uint32_t>(std::stoul(value));
    else if (name == "--webrtc") settings.webrtc = value != "off";
    else if (name == "--playback-max") settings.playbackMaxMs = std::stoi(value);
    else if (name == "--port") settings.port = std::stoi(value);
    else if (name == "--out") settings.out = value;
    else {
      std::fprintf(stderr, "unknown option %s\n\n", name.c_str());
      printHelp();
      std::exit(1);
    }
  }
  if (settings.playbackMaxMs != -1 && settings.playbackMaxMs < 10) {
    std::fprintf(stderr, "--playback-max must be at least 10 (one frame)\n");
    std::exit(1);
  }
  if (settings.seconds < 5) {
    std::fprintf(stderr, "--seconds must be at least 5\n");
    std::exit(1);
  }
  return settings;
}

// -- Small helpers ------------------------------------------------------------

std::string commandOutput(const char *command) {
  std::string result;
  if (FILE *pipe = popen(command, "r")) {
    char buffer[256];
    while (std::fgets(buffer, sizeof(buffer), pipe)) {
      result += buffer;
    }
    pclose(pipe);
  }
  while (!result.empty() && (result.back() == '\n' || result.back() == ' ')) {
    result.pop_back();
  }
  return result;
}

// Which code was measured. "+changes" means there were uncommitted edits, so
// the commit alone doesn't fully describe the code.
std::string gitVersion() {
  std::string commit = commandOutput("git rev-parse --short HEAD 2>/dev/null");
  if (commit.empty()) {
    return "unknown";
  }
  if (!commandOutput("git status --porcelain 2>/dev/null").empty()) {
    commit += " +changes";
  }
  return commit;
}

std::string cpuName() {
  char name[256] = {};
  size_t size = sizeof(name);
  sysctlbyname("machdep.cpu.brand_string", name, &size, nullptr, 0);
  return name[0] ? name : "unknown CPU";
}

std::string timestamp(const char *format) {
  const std::time_t now = std::time(nullptr);
  char text[64];
  std::strftime(text, sizeof(text), format, std::localtime(&now));
  return text;
}

template <typename T> T percentile(std::vector<T> values, double fraction) {
  if (values.empty()) {
    return T{};
  }
  std::sort(values.begin(), values.end());
  size_t rank = static_cast<size_t>(fraction * values.size() + 0.999999);
  rank = std::clamp<size_t>(rank, 1, values.size());
  return values[rank - 1];
}

template <typename T> T largest(const std::vector<T> &values) {
  return values.empty() ? T{} : *std::max_element(values.begin(), values.end());
}

double samplesToMs(double samples) { return 1000.0 * samples / kSampleRate; }


// -- One side of the call -----------------------------------------------------

struct Side {
  AudioBridge bridge;
  Network network;
  int playbackMaxSamples; // -1: never skip
  int skips = 0;          // how many times trimming skipped audio

  Side(bool webrtc, int playbackMaxMs, int listenPort, int sendToPort)
      : network(bridge, std::to_string(listenPort).c_str(),
                Endpoint("127.0.0.1", std::to_string(sendToPort).c_str())),
        playbackMaxSamples(playbackMaxMs < 0 ? -1
                                             : playbackMaxMs * kSampleRate / 1000) {
    bridge.setPassthrough(!webrtc);
  }

  // The "speaker": take one frame from the playback queue, the way the app's
  // playback timer does (one sample at a time). If the queue runs out, play
  // silence for the rest. Returns how many real samples were played.
  int play(Frame &frame) {
    // Head drop: if too much audio is waiting, skip the oldest so delay can't
    // build up. The skipped audio is never heard.
    if (playbackMaxSamples >= 0 && bridge.trimPlayback(playbackMaxSamples) > 0) {
      skips++;
    }
    int got = 0;
    while (got < kSamplesPerFrame && bridge.popPlayback(frame[got])) {
      got++;
    }
    std::fill(frame.begin() + got, frame.end(), 0);
    // What we played is the echo reference, like the app's mixer tap.
    bridge.pushFarEnd(frame.data(), kSamplesPerFrame);
    return got;
  }
};

// What we record every 10 ms.
struct Tick {
  double lateMs;         // how late the simulator itself woke up
  int bPlayed;           // real samples B's speaker got (160 = a full frame)
  // Queue sizes in samples, read so that 0 is healthy and anything more is
  // audio stuck waiting. A's queues are read just before this tick adds new
  // audio. B's playback queue is read just after B's speaker takes its frame
  // (reading it before would count the frame that has just arrived and is
  // about to be played, which isn't stuck).
  int aNear, aFar, aOutput, bPlayback;
};

} // namespace

int main(int argc, char **argv) {
  const Settings settings = parseArguments(argc, argv);
  const std::string outDir =
      settings.out.empty() ? "call-results/" + timestamp("%Y%m%d-%H%M%S")
                           : settings.out;
  std::filesystem::create_directories(outDir);

  // Ports: A listens on port, B on port+1. Each direction has its own link.
  const int portA = settings.port, portB = settings.port + 1;
  const int linkAtoB = settings.port + 2, linkBtoA = settings.port + 3;

  const std::string playbackMax =
      settings.playbackMaxMs < 0 ? "off" : std::to_string(settings.playbackMaxMs) + " ms";
  std::printf("Simulated call: %d s, loss %.1f%%, delay %.0f ms, jitter %.0f ms, "
              "seed %u, WebRTC %s, playback max %s\n",
              settings.seconds, settings.link.lossPercent, settings.link.delayMs,
              settings.link.jitterMs, settings.link.seed,
              settings.webrtc ? "on" : "off", playbackMax.c_str());
#ifndef __OPTIMIZE__
  std::printf("WARNING: debug build. Use: swift run -c release CallSimulator\n");
#endif

  const MarkedSignal aMic = makeMarkedSignal(settings.seconds, 7);
  // B's mic hears only quiet noise. If it had markers too, they would travel
  // back to A as "echo" at the same moments as A's own markers, and A's echo
  // canceller could start removing them.
  const MarkedSignal bMic =
      makeMarkedSignal(settings.seconds, 11, /*withMarkers=*/false);

  // The return path gets a different seed, so the two directions don't lose
  // the same packets.
  LinkSettings returnLink = settings.link;
  returnLink.seed = settings.link.seed + 1000;
  LossyLink aToB(linkAtoB, portB, settings.link);
  LossyLink bToA(linkBtoA, portA, returnLink);
  Side a(settings.webrtc, settings.playbackMaxMs, portA, linkAtoB);
  Side b(settings.webrtc, settings.playbackMaxMs, portB, linkBtoA);

  if (!aToB.start() || !bToA.start() || a.network.start() != NetworkStatus::ok ||
      b.network.start() != NetworkStatus::ok) {
    std::fprintf(stderr, "Couldn't open UDP ports %d-%d. Try --port with "
                         "another number.\n", settings.port, settings.port + 3);
    return 1;
  }
  a.bridge.start(); // processing worker threads, as in the app
  b.bridge.start();

  // The app calls network.send() from a 1 ms timer. Do the same here.
  std::atomic<bool> sending{true};
  std::thread sender([&] {
    while (sending.load()) {
      a.network.send();
      b.network.send();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  // The fake sound card. Wake at fixed times, 10 ms apart. Waiting until a
  // fixed time, rather than sleeping 10 ms each round, stops small delays
  // from adding up.
  const int ticks = settings.seconds * 100;
  std::vector<Tick> record;
  record.reserve(static_cast<size_t>(ticks));
  std::vector<int16_t> bSpeaker;
  bSpeaker.reserve(aMic.samples.size());
  Frame aPlayed{}, bPlayed{};

  // The fake sound card runs as a real-time thread, like a real one: every
  // 10 ms, needing up to 1 ms, done within 2 ms.
  const bool realtime = makeThisThreadRealtime(10, 1, 2);
  std::printf("Running for %d s...\n", settings.seconds);
  std::fflush(stdout);
  const auto begin = Clock::now() + std::chrono::milliseconds(50);
  // The same moment on the fake network's clock, so packet times can be
  // compared with the ticks. Both clocks are the Mac's raw hardware clock.
  const uint64_t beginNs = LossyLink::nowNs() + 50'000'000;
  for (int t = 0; t < ticks; ++t) {
    const auto due = begin + std::chrono::milliseconds(10) * t;
    std::this_thread::sleep_until(due);
    const double lateMs =
        std::chrono::duration<double, std::milli>(Clock::now() - due).count();

    Tick tick{lateMs, 0, a.bridge.queuedNearEnd(), a.bridge.queuedFarEnd(),
              a.bridge.queuedOutput(), 0};

    const size_t offset = static_cast<size_t>(t) * kSamplesPerFrame;
    a.bridge.pushNearEnd(aMic.samples.data() + offset, kSamplesPerFrame);
    b.bridge.pushNearEnd(bMic.samples.data() + offset, kSamplesPerFrame);
    a.play(aPlayed);
    tick.bPlayed = b.play(bPlayed);
    tick.bPlayback = b.bridge.queuedPlayback();
    bSpeaker.insert(bSpeaker.end(), bPlayed.begin(), bPlayed.end());
    record.push_back(tick);
  }

  sending.store(false);
  sender.join();
  a.network.stop();
  b.network.stop();
  a.bridge.stop();
  b.bridge.stop();
  aToB.stop();
  bToA.stop();

  // -- Work out the results ----------------------------------------------------

  const std::vector<MarkerResult> markers = findMarkers(aMic, bSpeaker);
  std::vector<double> delays;
  for (const auto &m : markers) {
    if (m.found) delays.push_back(m.delayMs);
  }
  // Start and end of the call: the median of the first and last 5 markers. If
  // the end is higher, delay built up during the call and never went away.
  const size_t edge = std::min<size_t>(5, delays.size());
  const double startDelay = percentile(
      std::vector<double>(delays.begin(), delays.begin() + edge), 0.5);
  const double endDelay =
      percentile(std::vector<double>(delays.end() - edge, delays.end()), 0.5);
  // How much of the call had more delay than at the start.
  int raised = 0;
  for (double d : delays) {
    raised += d > startDelay + 1.0;
  }
  const double raisedPercent = delays.empty() ? 0 : 100.0 * raised / delays.size();

  // Packet timing, A -> B. Packet n carries the audio A's mic got at tick n,
  // so tick n's time is when it could first have been sent. How long after
  // that it left A shows how quickly A's own threads (processing, then
  // sending) got to it. How long until it reached B adds the network.
  auto msAfterTick = [&](uint32_t sequence, uint64_t ns) {
    const uint64_t tickNs = beginNs + uint64_t{sequence} * 10'000'000;
    return (static_cast<double>(ns) - static_cast<double>(tickNs)) / 1e6;
  };
  std::vector<double> leftA, reachedB;
  for (const PacketTiming &p : aToB.timings()) {
    leftA.push_back(msAfterTick(p.sequence, p.arrivedNs));
    if (p.forwardedNs != 0) {
      const double reached = msAfterTick(p.sequence, p.forwardedNs);
      reachedB.push_back(reached);
    }
  }

  std::vector<double> late;
  std::vector<int> bQueue, aNear, aFar, aOutput;
  int glitchFrames = 0;
  // Skip the first second: B can't play anything until A's audio arrives.
  for (size_t i = 0; i < record.size(); ++i) {
    late.push_back(record[i].lateMs);
    aNear.push_back(record[i].aNear);
    aFar.push_back(record[i].aFar);
    aOutput.push_back(record[i].aOutput);
    if (i >= 100) {
      bQueue.push_back(record[i].bPlayback);
      glitchFrames += record[i].bPlayed < kSamplesPerFrame;
    }
  }
  const double minutes = (settings.seconds - 1) / 60.0;
  const LinkStats ab = aToB.stats(), ba = bToA.stats();

  // -- Report ------------------------------------------------------------------

  std::ostringstream r;
  char line[256];
  auto add = [&](const char *format, auto... values) {
    std::snprintf(line, sizeof(line), format, values...);
    r << line << "\n";
  };

  add("Simulated call, A -> B");
  add("  code: %s | %s | %s", gitVersion().c_str(), cpuName().c_str(),
      timestamp("%Y-%m-%d %H:%M").c_str());
  add("  settings: %d s, loss %.1f%%, delay %.0f ms, jitter %.0f ms, seed %u, "
      "WebRTC %s, playback max %s",
      settings.seconds, settings.link.lossPercent, settings.link.delayMs,
      settings.link.jitterMs, settings.link.seed, settings.webrtc ? "on" : "off",
      playbackMax.c_str());
  add("");
  add("Delay, A's mic to B's speaker (no audio hardware or Swift layer)");
  add("  markers found      %zu of %zu", delays.size(), markers.size());
  add("  typical (p50)      %6.1f ms", percentile(delays, 0.5));
  add("  worst (max)        %6.1f ms", largest(delays));
  add("  at start / at end  %6.1f ms / %.1f ms%s", startDelay, endDelay,
      endDelay > startDelay + 5 ? "   <- delay built up and stayed" : "");
  add("  delay above its starting level for %.0f%% of the call", raisedPercent);
  add("");
  add("Packet timing, A -> B: every packet, in ms after the tick that made its audio");
  add("  (WebRTC's 20 ms is inside the audio, so it doesn't show here)");
  add("                     p50      p99      max");
  add("  left A          %6.2f   %6.2f   %6.2f   <- A's processing and sending threads",
      percentile(leftA, 0.5), percentile(leftA, 0.99), largest(leftA));
  add("  reached B       %6.2f   %6.2f   %6.2f   <- plus the network",
      percentile(reachedB, 0.5), percentile(reachedB, 0.99), largest(reachedB));
  // If B played each frame N ms after its tick, the packets that had arrived
  // by then could be played; the rest would be glitches. A jitter buffer
  // chooses N: bigger means fewer glitches but more delay.
  auto shareWithin = [&](double ms) {
    if (reachedB.empty()) return 0.0;
    const auto inTime = std::count_if(reachedB.begin(), reachedB.end(),
                                      [ms](double r) { return r <= ms; });
    return 100.0 * static_cast<double>(inTime) / static_cast<double>(reachedB.size());
  };
  add("  share that had reached B within  10 ms: %5.1f%%   20 ms: %5.1f%%   "
      "30 ms: %5.1f%%   40 ms: %5.1f%%",
      shareWithin(10), shareWithin(20), shareWithin(30), shareWithin(40));
  add("  (if B played each frame that long after its tick, the rest would be glitches)");
  add("");
  add("Glitches at B's speaker (after the first second)");
  add("  frames with missing audio  %d (%.1f per minute)", glitchFrames,
      glitchFrames / minutes);
  add("  audio skipped to catch up  %.0f ms, in %d skips%s",
      samplesToMs(static_cast<double>(b.bridge.skippedPlayback())), b.skips,
      settings.playbackMaxMs < 0 ? " (skipping is off)" : "");
  add("");
  add("Queues (audio stuck waiting, in ms. 0 is healthy; each 10 adds 10 ms of delay)");
  add("  B playback   typical %5.1f   max %5.1f",
      samplesToMs(percentile(bQueue, 0.5)), samplesToMs(largest(bQueue)));
  add("  A mic        typical %5.1f   max %5.1f",
      samplesToMs(percentile(aNear, 0.5)), samplesToMs(largest(aNear)));
  add("  A far-end    typical %5.1f   max %5.1f",
      samplesToMs(percentile(aFar, 0.5)), samplesToMs(largest(aFar)));
  add("  A output     typical %5.1f   max %5.1f",
      samplesToMs(percentile(aOutput, 0.5)), samplesToMs(largest(aOutput)));
  add("  samples thrown away because a queue was full: A %llu, B %llu",
      static_cast<unsigned long long>(a.bridge.droppedNearEnd() + a.bridge.droppedFarEnd() +
                                      a.bridge.droppedOutput() + a.bridge.droppedPlayback()),
      static_cast<unsigned long long>(b.bridge.droppedNearEnd() + b.bridge.droppedFarEnd() +
                                      b.bridge.droppedOutput() + b.bridge.droppedPlayback()));
  add("");
  add("Network (fake)");
  add("  A -> B  packets %llu, lost %llu, arrived out of order %llu",
      (unsigned long long)ab.received, (unsigned long long)ab.dropped,
      (unsigned long long)ab.reordered);
  add("  B -> A  packets %llu, lost %llu, arrived out of order %llu",
      (unsigned long long)ba.received, (unsigned long long)ba.dropped,
      (unsigned long long)ba.reordered);
  add("");
  add("Simulator health (how late the fake sound card woke up)");
  add("  real-time thread: %s", realtime ? "yes" : "NO (macOS refused)");
  add("  typical %.2f ms, p99 %.2f ms, max %.2f ms", percentile(late, 0.5),
      percentile(late, 0.99), largest(late));
  if (percentile(late, 0.99) > 2.0) {
    add("  WARNING: the simulator often woke up late, so these results are less");
    add("  reliable. Close other apps, plug in the power, and run again.");
  }

  std::printf("\n%s", r.str().c_str());

  // -- Save everything ---------------------------------------------------------

  std::ofstream(outDir + "/summary.txt") << r.str();

  std::ofstream markersCsv(outDir + "/markers.csv");
  markersCsv << "sent_at_s,found,delay_ms,match_score\n";
  for (const auto &m : markers) {
    markersCsv << m.sentAtSeconds << "," << m.found << "," << m.delayMs << ","
               << m.score << "\n";
  }

  std::ofstream packetsCsv(outDir + "/packets.csv");
  packetsCsv << "sequence,left_a_ms,reached_b_ms\n";
  for (const PacketTiming &p : aToB.timings()) {
    packetsCsv << p.sequence << "," << msAfterTick(p.sequence, p.arrivedNs) << ",";
    if (p.forwardedNs != 0) {
      packetsCsv << msAfterTick(p.sequence, p.forwardedNs); // empty: lost
    }
    packetsCsv << "\n";
  }

  std::ofstream ticksCsv(outDir + "/ticks.csv");
  ticksCsv << "time_s,late_ms,b_samples_played,a_mic_queue,a_far_queue,"
              "a_output_queue,b_playback_queue_after_play\n";
  for (size_t i = 0; i < record.size(); ++i) {
    const Tick &k = record[i];
    ticksCsv << i / 100.0 << "," << k.lateMs << "," << k.bPlayed << "," << k.aNear
             << "," << k.aFar << "," << k.aOutput << "," << k.bPlayback << "\n";
  }

  writeWav((outDir + "/a_mic.wav").c_str(), aMic.samples);
  writeWav((outDir + "/b_speaker.wav").c_str(), bSpeaker);

  std::printf("\nSaved to %s/\n", outDir.c_str());
  return 0;
}
