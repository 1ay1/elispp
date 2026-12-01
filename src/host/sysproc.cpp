// host/sysproc.cpp — list-system-processes and process-attributes, a port
// of sysdep.c's GNU/Linux /proc implementation.
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "core/platform.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"

namespace el {

namespace {

Value call(const char* fn, std::initializer_list<Value> args) { return funcall_lisp(intern(fn), args); }

bool read_file(const std::string& path, std::string* out) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[4096];
  out->clear();
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof buf);
    if (n <= 0) break;
    out->append(buf, size_t(n));
  }
  ::close(fd);
  return true;
}

Value decode_locale(const std::string& s) {
  Value str = make_string(s, false);
  Value cs = find_symbol_value(Q<"locale-coding-system">);
  if (nilp(cs) || cs == Qunbound) return call("decode-coding-string", {str, Q<"utf-8">, Qt});
  return call("decode-coding-string", {str, cs, Qt});
}

// sysdep.c procfs_ttyname: name of the tty with device number RDEV.
Value procfs_ttyname(unsigned rdev) {
  unsigned dmaj = (rdev >> 8) & 0xfff;
  unsigned long dmin = (rdev & 0xff) | ((rdev & 0xfff00000) >> 12);
  FILE* f = std::fopen("/proc/tty/drivers", "re");
  std::string name;
  if (f) {
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
      char drv[128], nm[256], minor[64];
      unsigned major;
      if (std::sscanf(line, "%127s %255s %u %63s", drv, nm, &major, minor) < 4 || major != dmaj) continue;
      char* endp;
      unsigned long lo = std::strtoul(minor, &endp, 0), hi = lo;
      if (*endp == '-') hi = std::strtoul(endp + 1, &endp, 0);
      else if (*endp != '\0') continue;
      if (dmin >= lo && dmin <= hi) {
        name = std::string(nm) + std::to_string(dmin);
        break;
      }
    }
    std::fclose(f);
  }
  return make_string_auto(name);
}

uint64_t total_memory_kib() {
  std::string s;
  if (read_file("/proc/meminfo", &s)) {
    size_t p = s.find("MemTotal:");
    if (p != std::string::npos) return std::strtoull(s.c_str() + p + 9, nullptr, 10);
  }
  return 2 * 1024 * 1024;
}

// (TICKS . HZ) converted with time-convert to FORM.
Value jiffies(uint64_t ticks, Value hz, Value form) {
  return call("time-convert", {cons(make_integer(int64_t(ticks)), hz), form});
}

}  // namespace

EL_INIT(init_sysproc) {
  DEFUN("list-system-processes", () -> Value {
    std::vector<int64_t> pids;
    if (DIR* d = ::opendir("/proc")) {
      while (dirent* e = ::readdir(d)) {
        const char* n = e->d_name;
        if (!*n) continue;
        bool digits = true;
        for (const char* c = n; *c; ++c) if (!std::isdigit((unsigned char)*c)) { digits = false; break; }
        if (digits) pids.push_back(std::strtoll(n, nullptr, 10));
      }
      ::closedir(d);
    }
    Value out = Qnil;
    for (size_t i = pids.size(); i-- > 0;) out = cons(make_fixnum(pids[i]), out);
    return out;
  });

  DEFUN("process-attributes", (Value pid) -> Value {
    if (!integerp(pid) && !floatp(pid)) wrong_type(Q<"numberp">, pid);
    int64_t proc_id = integerp(pid) ? xfixnum(pid) : int64_t(xfloat(pid));
    std::string procfn = "/proc/" + std::to_string(proc_id);
    struct stat st;
    if (::stat(procfn.c_str(), &st) < 0) return Qnil;
    Value attrs = Qnil;
    GcRoot keep(attrs);
    auto add = [&](const char* key, Value v) { attrs = cons(cons(intern(key), v), attrs); };
    add("euid", make_integer(int64_t(st.st_uid)));
    if (passwd* pw = ::getpwuid(st.st_uid)) add("user", make_string_auto(pw->pw_name));
    add("egid", make_integer(int64_t(st.st_gid)));
    if (group* gr = ::getgrgid(st.st_gid)) add("group", make_string_auto(gr->gr_name));

    std::string statbuf, cmd = "???";
    if (read_file(procfn + "/stat", &statbuf) && !statbuf.empty()) {
      size_t lp = statbuf.find('('), rp = statbuf.rfind(')');
      if (lp != std::string::npos && rp != std::string::npos && rp > lp) cmd = statbuf.substr(lp + 1, rp - lp - 1);
      add("comm", decode_locale(cmd));
      char c;
      int ppid, pgrp, sess, tty, tpgid, thcount;
      unsigned long minflt, cminflt, majflt, cmajflt, vsize;
      unsigned long long utime, stime, cutime, cstime, start;
      long priority, niceness, rss;
      if (rp != std::string::npos && rp + 2 <= statbuf.size() &&
          std::sscanf(statbuf.c_str() + rp + 2,
                      "%c %d %d %d %d %d %*u %lu %lu %lu %lu %llu %llu %llu %llu %ld %ld %d %*d %llu %lu %ld", &c,
                      &ppid, &pgrp, &sess, &tty, &tpgid, &minflt, &cminflt, &majflt, &cmajflt, &utime, &stime,
                      &cutime, &cstime, &priority, &niceness, &thcount, &start, &vsize, &rss) == 20) {
        add("state", make_string_auto(std::string(1, c)));
        add("ppid", make_fixnum(ppid));
        add("pgrp", make_fixnum(pgrp));
        add("sess", make_fixnum(sess));
        add("ttname", procfs_ttyname(unsigned(tty)));
        add("tpgid", make_fixnum(tpgid));
        add("minflt", make_integer(int64_t(minflt)));
        add("majflt", make_integer(int64_t(majflt)));
        add("cminflt", make_integer(int64_t(cminflt)));
        add("cmajflt", make_integer(int64_t(cmajflt)));
        long clk = ::sysconf(_SC_CLK_TCK);
        if (clk > 0) {
          Value hz = make_fixnum(clk);
          add("utime", jiffies(utime, hz, Qnil));
          add("stime", jiffies(stime, hz, Qnil));
          add("time", jiffies(utime + stime, hz, Qnil));
          add("cutime", jiffies(cutime, hz, Qnil));
          add("cstime", jiffies(cstime, hz, Qnil));
          add("ctime", jiffies(cutime + cstime, hz, Qnil));
          timespec upt;
          if (el::platform::uptime(&upt)) {
            Value uptime = call("time-convert", {cons(make_integer(int64_t(upt.tv_sec) * 1000000000 + upt.tv_nsec),
                                                      make_fixnum(1000000000)),
                                                 hz});
            GcRoot ku(uptime);
            Value now = call("time-convert", {Qnil, hz});
            Value boot = call("time-subtract", {now, uptime});
            GcRoot kb(boot);
            Value tstart = jiffies(start, hz, hz);
            GcRoot kt(tstart);
            add("start", call("time-convert", {call("time-add", {boot, tstart}), Qnil}));
            Value etime = call("time-convert", {call("time-subtract", {uptime, tstart}), Qnil});
            add("etime", etime);
            double et = xfloat(call("float-time", {etime}));
            double pcpu = et > 0 ? 100.0 * double(utime + stime) / (double(clk) * et) : 0.0;
            add("pcpu", make_float(pcpu));
          }
        }
        add("pri", make_fixnum(priority));
        add("nice", make_fixnum(niceness));
        add("thcount", make_fixnum(thcount));
        add("vsize", make_integer(int64_t(vsize / 1024)));
        uint64_t rssk = uint64_t(rss) * uint64_t(::getpagesize() >> 10);
        add("rss", make_integer(int64_t(rssk)));
        double pmem = 100.0 * double(rssk) / double(total_memory_kib());
        add("pmem", make_float(pmem > 100 ? 100 : pmem));
      }
    }
    std::string cmdline;
    if (read_file(procfn + "/cmdline", &cmdline)) {
      while (!cmdline.empty() && cmdline.back() == '\0') cmdline.pop_back();
      std::string args;
      for (char ch : cmdline) {
        if (std::isspace((unsigned char)ch) || ch == '\\') args.push_back('\\');
        args.push_back(ch ? ch : ' ');
      }
      if (args.empty()) args = "[" + cmd + "]";
      add("args", decode_locale(args));
    }
    return attrs;
  });
}

}  // namespace el
