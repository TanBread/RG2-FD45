#pragma once

/*
 * Naming Basalt's worker threads, so a scheduling audit can tell them apart.
 *
 * WHY: a live RT audit of the running stack (reverb-g2 docs/19) could account for exactly three
 * threads at SCHED_FIFO:99 and then hit a wall -- every Basalt worker showed up under the host
 * process's own name, so `ps -L`, `top -H`, `perf sched` and any per-thread pinning plan could
 * not distinguish the optical-flow front end (measured as the pipeline's real #1 cost, 48.5 ms
 * p50) from the VIO back end (~12 ms) or from a UI helper. Threads that cannot be told apart
 * cannot be measured or pinned, which blocks both the per-title pinning design and any future
 * "which stage is starving" question.
 *
 * Linux caps the name at 15 characters plus the terminator and silently FAILS the call if the
 * string is longer -- not truncates it -- so the names below are short on purpose and the helper
 * truncates defensively rather than leaving a thread unnamed.
 */

#include <cstring>

#ifdef __linux__
#include <pthread.h>
#endif

namespace basalt {

inline void set_thread_name(const char* name) {
#ifdef __linux__
  char buf[16];
  std::strncpy(buf, name, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  pthread_setname_np(pthread_self(), buf);
#else
  (void)name;
#endif
}

}  // namespace basalt
