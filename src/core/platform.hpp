// core/platform.hpp — every OS difference elispp cares about, in one place.
//
// Linux (glibc) is the reference platform; macOS (Darwin) is supported by
// mapping the few Linux-only interfaces onto their POSIX / Darwin
// equivalents here. Call sites use these names and never #ifdef on the OS.
#pragma once
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <string>

#if defined(__APPLE__)
#include <crt_externs.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <xlocale.h>
#include <wctype.h>
#include <wchar.h>
#include <langinfo.h>
#define ELISPP_DARWIN 1
#else
#include <pthread.h>
#define ELISPP_DARWIN 0
// at namespace scope: declared inside el::platform it would name
// el::platform::environ, which nothing defines
extern "C" char** environ;
#endif

namespace el::platform {

// ── stat timestamps (st_atim / st_mtim / st_ctim on Linux) ───────────────
inline timespec atime(const struct stat& st) noexcept {
#if ELISPP_DARWIN
  return st.st_atimespec;
#else
  return st.st_atim;
#endif
}
inline timespec mtime(const struct stat& st) noexcept {
#if ELISPP_DARWIN
  return st.st_mtimespec;
#else
  return st.st_mtim;
#endif
}
inline timespec ctime(const struct stat& st) noexcept {
#if ELISPP_DARWIN
  return st.st_ctimespec;
#else
  return st.st_ctim;
#endif
}

// ── the process environment ──────────────────────────────────────────────
inline char** environment() noexcept {
#if ELISPP_DARWIN
  return *_NSGetEnviron();
#else
  return ::environ;
#endif
}

// ── wiping secrets (explicit_bzero is glibc / BSD; Darwin has memset_s) ──
inline void secure_zero(void* p, std::size_t n) noexcept {
#if ELISPP_DARWIN
  memset_s(p, n, 0, n);
#else
  explicit_bzero(p, n);
#endif
}

// ── sockets created close-on-exec / non-blocking ─────────────────────────
// Linux takes SOCK_CLOEXEC / SOCK_NONBLOCK in socket()'s type; elsewhere the
// flags are set right after. `socket_flags` is what to OR into the type;
// `finish_socket` applies what the platform couldn't.
inline constexpr int sock_cloexec =
#if defined(SOCK_CLOEXEC)
    SOCK_CLOEXEC;
#else
    0;
#endif
inline constexpr int sock_nonblock =
#if defined(SOCK_NONBLOCK)
    SOCK_NONBLOCK;
#else
    0;
#endif
inline int finish_socket(int fd, bool cloexec, bool nonblock) noexcept {
#if !defined(SOCK_CLOEXEC)
  if (fd >= 0 && cloexec) fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);
#endif
#if !defined(SOCK_NONBLOCK)
  if (fd >= 0 && nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#endif
  (void)cloexec;
  (void)nonblock;
  return fd;
}

// ── the VM page size (4 KiB on x86-64 Linux, 16 KiB on Apple Silicon) ────
// Guard pages and mprotect ranges must be whole pages of this size.
inline std::size_t page_size() noexcept {
  static const std::size_t n = [] {
    const long p = sysconf(_SC_PAGESIZE);
    return p > 0 ? std::size_t(p) : std::size_t(4096);
  }();
  return n;
}

// ── the calling thread's stack: [lo, lo + size) ────────────────────────────
inline bool thread_stack(void** lo, std::size_t* size) noexcept {
#if ELISPP_DARWIN
  pthread_t self = pthread_self();
  std::size_t sz = pthread_get_stacksize_np(self);
  char* hi = static_cast<char*>(pthread_get_stackaddr_np(self));   // the top: stacks grow down
  *size = sz;
  *lo = hi - sz;
  return true;
#else
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return false;
  pthread_attr_getstack(&attr, lo, size);
  pthread_attr_destroy(&attr);
  return true;
#endif
}

// ── seconds since boot, including time asleep (CLOCK_BOOTTIME) ───────────
inline bool uptime(timespec* ts) noexcept {
#if ELISPP_DARWIN
  timeval boot{};
  std::size_t len = sizeof boot;
  int mib[2] = {CTL_KERN, KERN_BOOTTIME};
  if (sysctl(mib, 2, &boot, &len, nullptr, 0) != 0) return false;
  timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  long long ns = (now.tv_sec - boot.tv_sec) * 1000000000LL + now.tv_nsec - boot.tv_usec * 1000LL;
  ts->tv_sec = ns / 1000000000LL;
  ts->tv_nsec = ns % 1000000000LL;
  return true;
#else
  return clock_gettime(CLOCK_BOOTTIME, ts) == 0;
#endif
}

// ── memory: total / free RAM and swap, in bytes ───────────────────────────
// (Emacs's memory-info). False when the system won't say.
struct Memory {
  unsigned long long total_ram = 0, free_ram = 0, total_swap = 0, free_swap = 0;
};
bool memory(Memory* out) noexcept;   // platform.cpp

/// malloc-trim / malloc-info: glibc's allocator controls; elsewhere nothing
/// to trim (returns false) and no report.
bool malloc_trim(std::size_t pad) noexcept;
bool malloc_info_to_stderr() noexcept;

/// The realtime signal range, or {0, -1} where there is none (Darwin).
struct SignalRange { int lo, hi; };
SignalRange realtime_signals() noexcept;

/// The running executable's absolute path ("" if the system won't say).
[[nodiscard]] std::string executable_path();

/// GNU Emacs's installed tree that elispp runs: "<prefix>/share/emacs/<ver>".
/// $ELISPP_EMACS_DIR wins; else the first of the usual prefixes (/usr,
/// /usr/local, Homebrew, MacPorts) that has lisp/subr.el(.gz). Everything
/// else (lisp/, etc/, the exec dir) is derived from it.
[[nodiscard]] std::string emacs_dir();

}  // namespace el::platform
