// Benchmarks/Call/LossyLink.hpp
//
// A fake network for the simulated call: a UDP relay on localhost that can
// lose, delay and reorder packets on purpose.
//
//   side A --UDP--> [LossyLink] --UDP--> side B
//
// Side A sends to the link's port instead of to B. The link decides what
// happens to each packet, then forwards the ones it keeps to B.
//
// Repeatable: the link's random choices come from a fixed seed, and it makes
// the same number of random draws for every packet, kept or not. So packet
// number 1234 meets the same fate in every run with the same seed. (Thread
// timing still varies a little between runs, so results won't be identical
// to the microsecond. That's why you run a few times and compare.)

#pragma once

#include "serialise.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <queue>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

struct LinkSettings {
  double lossPercent = 0; // chance that a packet disappears
  double delayMs = 0;     // every packet waits at least this long
  double jitterMs = 0;    // plus a random extra wait between 0 and this.
                          // Packets with different waits can overtake each
                          // other, so jitter also reorders packets.
  uint32_t seed = 1;
};

// When one packet passed through the link. Times are from nowNs().
struct PacketTiming {
  uint32_t sequence = 0;    // the sender's packet number: 0, 1, 2, ...
  uint64_t arrivedNs = 0;   // reached the link, i.e. just after it left the sender
  uint64_t forwardedNs = 0; // passed on to the receiver; 0 if the link lost it
};

struct LinkStats {
  uint64_t received = 0;  // packets that arrived at the link
  uint64_t dropped = 0;   // lost on purpose
  uint64_t forwarded = 0; // passed on
  uint64_t reordered = 0; // passed on after a packet that was sent later
};

class LossyLink {
public:
  LossyLink(uint16_t listenPort, uint16_t forwardPort, LinkSettings settings)
      : listenPort(listenPort), forwardPort(forwardPort), settings(settings) {}
  ~LossyLink() { stop(); }

  // Returns false if the port can't be used (often: already in use).
  bool start() {
    sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) {
      return false;
    }
    sockaddr_in local = loopback(listenPort);
    if (bind(sockfd, reinterpret_cast<sockaddr *>(&local), sizeof(local)) !=
        0) {
      close(sockfd);
      sockfd = -1;
      return false;
    }
    running.store(true);
    worker = std::thread(&LossyLink::loop, this);
    return true;
  }

  void stop() {
    running.store(false);
    if (worker.joinable()) {
      worker.join();
    }
    if (sockfd >= 0) {
      close(sockfd);
      sockfd = -1;
    }
  }

  // Read after stop(): the worker thread owns these while it runs.
  LinkStats stats() const { return counts; }
  const std::vector<PacketTiming> &timings() const { return packets; }

  // The clock the link uses for its timings. Use the same one to compare.
  static uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

private:
  struct Waiting {
    uint64_t releaseNs; // when to forward it
    uint64_t arrival;   // tie-breaker, and its index in `packets`
    std::vector<int8_t> bytes;
  };
  struct ReleasesLater {
    bool operator()(const Waiting &a, const Waiting &b) const {
      return a.releaseNs != b.releaseNs ? a.releaseNs > b.releaseNs
                                        : a.arrival > b.arrival;
    }
  };

  static sockaddr_in loopback(uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
  }

  void loop() {
    std::mt19937 random(settings.seed);
    std::uniform_real_distribution<double> zeroToOne(0.0, 1.0);
    std::priority_queue<Waiting, std::vector<Waiting>, ReleasesLater> waiting;
    const sockaddr_in destination = loopback(forwardPort);
    std::vector<int8_t> buffer(2048);
    bool forwardedAny = false;
    uint32_t highestSequence = 0;

    while (running.load()) {
      // 1. Forward every packet whose wait is over.
      while (!waiting.empty() && waiting.top().releaseNs <= nowNs()) {
        const Waiting &packet = waiting.top();
        sendto(sockfd, packet.bytes.data(), packet.bytes.size(), 0,
               reinterpret_cast<const sockaddr *>(&destination),
               sizeof(destination));
        counts.forwarded++;
        packets[packet.arrival].forwardedNs = nowNs();
        if (packet.bytes.size() == sizeof(AudioPacket)) {
          AudioPacket audio;
          std::memcpy(&audio, packet.bytes.data(), sizeof(audio));
          if (forwardedAny && audio.sequence_number < highestSequence) {
            counts.reordered++;
          }
          if (!forwardedAny || audio.sequence_number > highestSequence) {
            highestSequence = audio.sequence_number;
          }
          forwardedAny = true;
        }
        waiting.pop();
      }

      // 2. Wait for a new packet, but only until the next one is due out.
      //    poll() counts in whole milliseconds, so packets can leave up to
      //    about 1 ms late.
      int timeoutMs = 20;
      if (!waiting.empty()) {
        const uint64_t now = nowNs();
        const uint64_t due = waiting.top().releaseNs;
        timeoutMs = due <= now ? 0 : static_cast<int>((due - now + 999'999) / 1'000'000);
      }
      pollfd ready{sockfd, POLLIN, 0};
      if (poll(&ready, 1, timeoutMs) <= 0) {
        continue;
      }

      // 3. Take in everything that has arrived and decide its fate.
      while (true) {
        const ssize_t size =
            recv(sockfd, buffer.data(), buffer.size(), MSG_DONTWAIT);
        if (size < 0) {
          break;
        }
        counts.received++;
        PacketTiming timing;
        timing.arrivedNs = nowNs();
        if (size == static_cast<ssize_t>(sizeof(AudioPacket))) {
          AudioPacket audio;
          std::memcpy(&audio, buffer.data(), sizeof(audio));
          timing.sequence = audio.sequence_number;
        }
        packets.push_back(timing);
        // Always draw both numbers, so every packet uses up the same amount
        // of randomness whatever happens to it.
        const bool lose = zeroToOne(random) * 100.0 < settings.lossPercent;
        const double waitMs = settings.delayMs + zeroToOne(random) * settings.jitterMs;
        if (lose) {
          counts.dropped++;
          continue; // forwardedNs stays 0
        }
        waiting.push({timing.arrivedNs + static_cast<uint64_t>(waitMs * 1e6),
                      packets.size() - 1,
                      std::vector<int8_t>(buffer.begin(), buffer.begin() + size)});
      }
    }
  }

  uint16_t listenPort;
  uint16_t forwardPort;
  LinkSettings settings;
  LinkStats counts;
  std::vector<PacketTiming> packets; // one per packet, in arrival order
  int sockfd = -1;
  std::atomic<bool> running{false};
  std::thread worker;
};
