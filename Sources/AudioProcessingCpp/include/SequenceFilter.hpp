#pragma once
#include <cstdint>

// Rejects duplicate and late packets. It does not wait for missing ones or put
// packets back in order; that would be a jitter buffer's job.
class SequenceFilter {
public:
  bool accept(uint32_t sessionId, uint32_t sequence) {
    // A new session means the sender restarted and its numbers began again at
    // 0. Without this we would reject its audio until they caught up.
    if (hasLast && sessionId == lastSession) {
      // Distance modulo 2^32: 1 to 2^31 - 1 means newer. This still works when
      // the number wraps from 4294967295 to 0; `sequence > lastSequence` fails.
      const uint32_t ahead = sequence - lastSequence;
      if (ahead == 0 || ahead >= 0x80000000u) {
        return false;
      }
    }
    hasLast = true;
    lastSession = sessionId;
    lastSequence = sequence;
    return true;
  }

  void reset() { hasLast = false; }

private:
  bool hasLast = false;
  uint32_t lastSession = 0;
  uint32_t lastSequence = 0;
};
