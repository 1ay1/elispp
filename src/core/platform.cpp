// core/platform.cpp — the parts of platform.hpp that need system headers
// best kept out of every translation unit (malloc.h, sys/sysinfo.h, mach).
#include "core/platform.hpp"

#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

#if ELISPP_DARWIN
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <malloc.h>
#include <sys/sysinfo.h>
#endif

namespace el::platform {

bool memory(Memory* out) noexcept {
#if ELISPP_DARWIN
  unsigned long long ram = 0;
  std::size_t len = sizeof ram;
  if (sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) != 0) return false;
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) != KERN_SUCCESS)
    return false;
  const unsigned long long page = static_cast<unsigned long long>(vm_kernel_page_size);
  xsw_usage swap{};
  len = sizeof swap;
  sysctlbyname("vm.swapusage", &swap, &len, nullptr, 0);
  out->total_ram = ram;
  out->free_ram = (static_cast<unsigned long long>(vm.free_count) + vm.inactive_count) * page;
  out->total_swap = swap.xsu_total;
  out->free_swap = swap.xsu_avail;
  return true;
#else
  struct sysinfo si;
  if (sysinfo(&si) != 0) return false;
  const unsigned long long u = si.mem_unit;
  out->total_ram = si.totalram * u;
  out->free_ram = si.freeram * u;
  out->total_swap = si.totalswap * u;
  out->free_swap = si.freeswap * u;
  return true;
#endif
}

bool malloc_trim(std::size_t pad) noexcept {
#if ELISPP_DARWIN
  (void)pad;
  return false;
#else
  return ::malloc_trim(pad) == 1;
#endif
}

bool malloc_info_to_stderr() noexcept {
#if ELISPP_DARWIN
  return true;
#else
  return ::malloc_info(0, stderr) == 0;
#endif
}

SignalRange realtime_signals() noexcept {
#if defined(SIGRTMIN)
  return {SIGRTMIN, SIGRTMAX};
#else
  return {0, -1};
#endif
}

std::string executable_path() {
#if ELISPP_DARWIN
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
  buf.resize(std::strlen(buf.c_str()));
  char real[PATH_MAX];
  return realpath(buf.c_str(), real) ? std::string(real) : buf;
#else
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  return n > 0 ? std::string(buf, std::size_t(n)) : std::string();
#endif
}

std::string emacs_dir() {
  const auto has_subr = [](const std::string& dir) {
    struct stat st;
    return ::stat((dir + "/lisp/subr.el").c_str(), &st) == 0 || ::stat((dir + "/lisp/subr.el.gz").c_str(), &st) == 0;
  };
  if (const char* env = std::getenv("ELISPP_EMACS_DIR"); env && *env) return env;
  for (const char* prefix : {"/usr", "/usr/local", "/opt/homebrew", "/opt/local"})
    for (const char* ver : {"31.1", "31.0.50", "30.2", "30.1"}) {
      std::string dir = std::string(prefix) + "/share/emacs/" + ver;
      if (has_subr(dir)) return dir;
    }
  return "/usr/share/emacs/31.1";   // the reference layout, even if absent (errors name it)
}

}  // namespace el::platform
