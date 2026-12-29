// Benchmarks/Call/Markers.hpp
//
// How the simulated call measures delay without any timing code in the app.
//
// Side A's "mic" plays quiet background noise with a marker once a second.
// The marker is a 100 ms tone that rises from 300 Hz to 3,000 Hz (a "chirp").
// Afterwards we search side B's speaker output for each marker. If a marker
// went into A's mic at 5.000 s and comes out of B's speaker at 5.040 s, the
// delay was 40 ms.
//
// Why a chirp? It looks very different from noise, from speech and from a
// shifted copy of itself, so there is exactly one place where it lines up.
// It also survives WebRTC's processing. A single click doesn't: WebRTC's
// transient suppressor is designed to remove clicks.
//
// Finding it: slide the chirp along the output and, at each position, score
// how well they match, from -1 (opposite) to 1 (identical shape). This is
// called normalised cross-correlation. It ignores loudness, so it still works
// after WebRTC's volume control changes the level. The best-scoring position
// is where the marker is.

#pragma once

#include "constants.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

struct MarkedSignal {
  std::vector<int16_t> samples;      // the whole mic input
  std::vector<size_t> markerStarts;  // sample index where each marker begins
  std::vector<float> marker;         // the chirp on its own, to search for
};

struct MarkerResult {
  double sentAtSeconds;
  bool found;
  double delayMs;
  double score; // match quality, 0 to 1. 1 is a perfect match.
};

constexpr double kMinMatchScore = 0.5;

// withMarkers = false gives the background noise alone, for a mic that
// should hear nobody talking.
inline MarkedSignal makeMarkedSignal(int seconds, uint32_t seed,
                                     bool withMarkers = true) {
  constexpr double pi = 3.14159265358979;
  const size_t markerLength = kSampleRate / 10; // 100 ms
  const double lowHz = 300, highHz = 3000;

  MarkedSignal signal;
  signal.marker.resize(markerLength);
  for (size_t i = 0; i < markerLength; ++i) {
    const double t = static_cast<double>(i) / kSampleRate;
    const double duration = static_cast<double>(markerLength) / kSampleRate;
    const double phase = 2 * pi * (lowHz * t + (highHz - lowHz) * t * t / (2 * duration));
    const double fade = 0.5 - 0.5 * std::cos(2 * pi * i / (markerLength - 1));
    signal.marker[i] = static_cast<float>(0.5 * fade * std::sin(phase));
  }

  // Quiet noise everywhere, so the mic is never perfectly silent.
  uint32_t state = seed ? seed : 1;
  signal.samples.resize(static_cast<size_t>(seconds) * kSampleRate);
  for (auto &sample : signal.samples) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    const float noise = static_cast<float>(state) / 2147483648.0f - 1.0f;
    sample = static_cast<int16_t>(0.003f * noise * 32767.0f);
  }

  // A marker every second, from 1 s until 2 s before the end. The gap at the
  // end gives the last marker time to arrive.
  for (int second = 1; withMarkers && second <= seconds - 2; ++second) {
    const size_t start = static_cast<size_t>(second) * kSampleRate;
    signal.markerStarts.push_back(start);
    for (size_t i = 0; i < markerLength; ++i) {
      const float mixed = signal.samples[start + i] / 32767.0f + signal.marker[i];
      signal.samples[start + i] = static_cast<int16_t>(mixed * 32767.0f);
    }
  }
  return signal;
}

inline std::vector<MarkerResult> findMarkers(const MarkedSignal &signal,
                                             const std::vector<int16_t> &output) {
  const size_t length = signal.marker.size();
  double markerEnergy = 0;
  for (float x : signal.marker) {
    markerEnergy += double(x) * x;
  }

  // energyUpTo[i] = sum of squares of output[0 .. i-1], so the energy of any
  // stretch of output is one subtraction instead of a loop.
  std::vector<double> energyUpTo(output.size() + 1, 0.0);
  for (size_t i = 0; i < output.size(); ++i) {
    const double x = output[i] / 32767.0;
    energyUpTo[i + 1] = energyUpTo[i] + x * x;
  }

  // Search up to 0.9 s after the first marker was sent. After that, search
  // 0.4 s either side of the last delay we found, so a delay that slowly
  // grows is still followed without confusing one marker with the next.
  const size_t firstSearch = kSampleRate * 9 / 10;
  const size_t aroundLast = kSampleRate * 4 / 10;
  bool haveLast = false;
  size_t lastDelay = 0;

  std::vector<MarkerResult> results;
  for (size_t sent : signal.markerStarts) {
    size_t from = sent, to = sent + firstSearch;
    if (haveLast) {
      from = sent + (lastDelay > aroundLast ? lastDelay - aroundLast : 0);
      to = sent + lastDelay + aroundLast;
    }
    to = std::min(to, output.size() >= length ? output.size() - length : 0);

    double bestScore = -1;
    size_t bestAt = from;
    for (size_t at = from; at < to; ++at) {
      const double energy = energyUpTo[at + length] - energyUpTo[at];
      if (energy <= 0) {
        continue; // pure silence can't contain the marker
      }
      double dot = 0;
      for (size_t i = 0; i < length; ++i) {
        dot += double(signal.marker[i]) * (output[at + i] / 32767.0);
      }
      const double score = dot / std::sqrt(markerEnergy * energy);
      if (score > bestScore) {
        bestScore = score;
        bestAt = at;
      }
    }

    MarkerResult result{static_cast<double>(sent) / kSampleRate,
                        bestScore >= kMinMatchScore,
                        1000.0 * static_cast<double>(bestAt - sent) / kSampleRate,
                        std::max(bestScore, 0.0)};
    if (result.found) {
      haveLast = true;
      lastDelay = bestAt - sent;
    }
    results.push_back(result);
  }
  return results;
}
