#ifndef RINGBUFFER_H
#define RINGBUFFER_H

#include <array>
#include <atomic>
#include <cstddef>

using std::array;
using std::atomic;
using std::size_t;

template <typename T, size_t N> class RingBuffer {
  static_assert((N & (N - 1)) == 0, "N must be a power of 2");

public:
  bool push(const T &element) {
    size_t h = head.load(std::memory_order_relaxed);
    size_t next = (h + 1) & (N - 1);

    if (next == tail.load(std::memory_order_acquire)) {
      return false;
    }

    buffer[h] = element;
    head.store(next, std::memory_order_release);
    return true;
  }

  bool pop(T &out) {
    size_t t = tail.load(std::memory_order_relaxed);
    size_t next = (t + 1) & (N - 1);

    if (t == head.load(std::memory_order_acquire)) {
      return false;
    }

    out = buffer[t];
    tail.store(next, std::memory_order_release);
    return true;
  }

  // Throws away up to `count` of the oldest elements and returns how many it
  // threw away. This is "head drop": the newest elements are kept.
  //
  // Only the consumer (the thread that calls pop) may call this. The queue
  // works without locks because only the producer ever moves `head` and only
  // the consumer ever moves `tail`. Dropping the oldest means moving `tail`,
  // so if the producer did it, two threads would be moving `tail` at once.
  size_t discardOldest(size_t count) {
    size_t t = tail.load(std::memory_order_relaxed);
    size_t h = head.load(std::memory_order_acquire);
    size_t available = (h - t) & (N - 1);
    size_t n = count < available ? count : available;
    tail.store((t + n) & (N - 1), std::memory_order_release);
    return n;
  }

  size_t size() {
    size_t h = head.load(std::memory_order_acquire);
    size_t t = tail.load(std::memory_order_acquire);
    return ((h - t) & (N - 1));
  }

private:
  alignas(128) atomic<size_t> head = 0;
  alignas(128) atomic<size_t> tail = 0;
  alignas(128) array<T, N> buffer;
};

#endif
