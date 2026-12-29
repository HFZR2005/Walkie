#include "include/Realtime.hpp"

#include <cstdint>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>

bool makeThisThreadRealtime(double periodMs, double computationMs,
                            double constraintMs) {
  // This API counts time in the CPU's own clock ticks, not nanoseconds. The
  // timebase says how many nanoseconds one tick is (numer / denom).
  mach_timebase_info_data_t timebase;
  mach_timebase_info(&timebase);
  auto msToTicks = [&](double ms) {
    return static_cast<uint32_t>(ms * 1e6 * timebase.denom / timebase.numer);
  };

  thread_time_constraint_policy_data_t policy;
  policy.period = msToTicks(periodMs);
  policy.computation = msToTicks(computationMs);
  policy.constraint = msToTicks(constraintMs);
  policy.preemptible = 1; // may be paused briefly, as long as it finishes in time

  // pthread_mach_thread_np gives this thread's Mach name without adding a
  // reference. (mach_thread_self() adds one that must be given back with
  // mach_port_deallocate, or it leaks a little on every call.)
  const thread_port_t self = pthread_mach_thread_np(pthread_self());
  return thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY,
                           reinterpret_cast<thread_policy_t>(&policy),
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}
