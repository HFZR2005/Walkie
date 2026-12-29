#pragma once

// Ask macOS / iOS to treat the calling thread as a real-time thread.
//
// An ordinary thread gets the CPU "when it's fair": the system may wake it a
// few milliseconds late to save power, or run it on a slower core. A real-time
// thread instead makes a promise and gets a guarantee in return:
//
//   "Every periodMs I wake up, I need about computationMs of CPU, and I must
//    be finished within constraintMs of waking."
//
// The system then wakes it on time, ahead of almost everything else. The
// sound card's own thread works this way.
//
// The promise comes with rules. While doing its work, a real-time thread must
// not wait on anything that can take an unknown time: no locks another thread
// might hold, no memory allocation, no files, no printing. Sleeping while it
// has no work (for example, waiting on a semaphore) is fine. If it keeps using
// more than computationMs, the system may demote it back to ordinary.
//
// Call it from inside the thread you want to change, once, before it starts
// its work. Returns false if the system refused; the thread then carries on
// as an ordinary thread.
bool makeThisThreadRealtime(double periodMs, double computationMs,
                            double constraintMs);
