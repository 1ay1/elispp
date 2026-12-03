// io/filelock.cpp — file locks (filelock.c): `.#FILE' symlinks whose
// target is USER@HOST.PID:BOOT_TIME.
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "prims/defun.hpp"

namespace el {

enum { MAX_LFINFO = 8 * 1024 };
enum { ANOTHER_OWNS_IT = -1, I_OWN_IT = -2 };

static std::string sbytes(Value s) { return std::string(xstring(s)->sv()); }

static time_t get_boot_sec() {
  static time_t boot = [] {
    FILE* f = fopen("/proc/stat", "r");
    if (!f) return time_t(0);
    char line[256];
    time_t b = 0;
    while (fgets(line, sizeof line, f))
      if (strncmp(line, "btime ", 6) == 0) { b = time_t(strtoll(line + 6, nullptr, 10)); break; }
    fclose(f);
    return b;
  }();
  return boot;
}

struct LockInfo {
  std::string user;   // USER@HOST.PID[:BOOT]
  size_t at = 0, dot = 0, colon = 0;
};

static Value system_name() { return funcall_lisp(Q<"system-name">, {}); }

static int create_lock_file(const std::string& lfname, const std::string& info, bool force) {
  int err = symlink(info.c_str(), lfname.c_str()) == 0 ? 0 : errno;
  if (err == EEXIST && force) {
    unlink(lfname.c_str());
    err = symlink(info.c_str(), lfname.c_str()) == 0 ? 0 : errno;
  }
  if (err == ENOSYS || err == EPERM || err == ENAMETOOLONG) {
    // No symlinks here: write a regular file and rename it into place.
    std::string nonce = lfname.substr(0, lfname.rfind('/') + 1) + ".#-emacsXXXXXX";
    int fd = mkostemp(nonce.data(), O_CLOEXEC);
    if (fd < 0) return errno;
    err = 0;
    if (write(fd, info.data(), info.size()) != ssize_t(info.size()) || fchmod(fd, 0644) != 0) err = errno;
    if (close(fd) != 0) err = errno;
    if (!err) {
      if (!force) {
        if (link(nonce.c_str(), lfname.c_str()) == 0) unlink(nonce.c_str());
        else err = errno;
      } else if (rename(nonce.c_str(), lfname.c_str()) != 0) {
        err = errno;
      }
    }
    if (err) unlink(nonce.c_str());
  }
  return err;
}

static int lock_file_1(const std::string& lfname, bool force) {
  time_t boot = get_boot_sec();
  Value luser = funcall_lisp(Q<"user-login-name">, {});
  Value lhost = system_name();
  std::string info = (stringp(luser) ? sbytes(luser) : std::string()) + "@";
  if (stringp(lhost))
    for (char c : xstring(lhost)->sv()) info.push_back(c == '@' ? '-' : c);
  info += "." + std::to_string(getpid());
  if (boot) info += ":" + std::to_string(int64_t(boot));
  if (info.size() > MAX_LFINFO) return ENAMETOOLONG;
  return create_lock_file(lfname, info, force);
}

static bool integer_prefixed(const char* s) { return std::isdigit(uint8_t(s[s[0] == '-'])); }

static int64_t read_lock_data(const std::string& lfname, std::string* out) {
  char buf[MAX_LFINFO + 1];
  ssize_t n;
  for (;;) {
    n = readlink(lfname.c_str(), buf, sizeof buf);
    if (n >= 0 || errno != EINVAL) break;
    int fd = open(lfname.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
      n = read(fd, buf, sizeof buf);
      int e = errno;
      if (close(fd) != 0) return -1;
      errno = e;
      break;
    }
    if (errno != ELOOP) return -1;
  }
  if (n >= 0) out->assign(buf, size_t(n));
  return n;
}

// 0: unowned or stale (removed); ANOTHER_OWNS_IT; I_OWN_IT; else errno.
static int current_lock_owner(LockInfo* owner, const std::string& lfname) {
  LockInfo local;
  if (!owner) owner = &local;
  int64_t len = read_lock_data(lfname, &owner->user);
  if (len < 0) return errno == ENOENT || errno == ENOTDIR ? 0 : errno;
  if (len) {
    if (len > MAX_LFINFO) return ENAMETOOLONG;
    const std::string& u = owner->user;
    size_t at = u.rfind('@');
    if (at == std::string::npos) return EINVAL;
    size_t dot = u.find('.', at) == std::string::npos ? std::string::npos : u.rfind('.');
    if (dot == std::string::npos || dot < at) return EINVAL;
    owner->at = at;
    owner->dot = dot;
    const char* p = u.c_str() + dot + 1;
    if (!integer_prefixed(p)) return EINVAL;
    errno = 0;
    char* end;
    long long pid = strtoll(p, &end, 10);
    if (errno == ERANGE) pid = -1;
    owner->colon = size_t(end - u.c_str());
    long long boot_time = 0;
    const char* boot = end + 1;
    const char* lend;
    switch (*end) {
      case 0: lend = end; break;
      case '\357':
        if (!(boot[0] == '\200' && boot[1] == '\242')) return EINVAL;
        boot += 2;
        [[fallthrough]];
      case ':': {
        if (!integer_prefixed(boot)) return EINVAL;
        char* be;
        boot_time = strtoll(boot, &be, 10);
        lend = be;
        break;
      }
      default: return EINVAL;
    }
    if (lend != u.c_str() + u.size()) return EINVAL;
    std::string linkhost = u.substr(at + 1, dot - at - 1);
    Value sn = system_name();
    bool on_current_host;
    if (nilp(sn)) {
      on_current_host = linkhost.empty();
    } else {
      std::string sys = sbytes(sn);
      for (char& c : sys)
        if (c == '@') c = '-';
      on_current_host = linkhost == sys;
    }
    if (!on_current_host) return ANOTHER_OWNS_IT;
    if (pid == getpid()) return I_OWN_IT;
    if (pid > 0 && pid <= INT_MAX && !(kill(pid_t(pid), 0) < 0 && errno != EPERM) &&
        (boot_time == 0 || (boot_time - get_boot_sec() >= -1 && boot_time - get_boot_sec() <= 1)))
      return ANOTHER_OWNS_IT;
  }
  // The owner is gone, or the lock file is empty or strange: zap it.
  return unlink(lfname.c_str()) < 0 && errno != ENOENT ? errno : 0;
}

static int lock_if_free(LockInfo* clasher, const std::string& lfname) {
  int err;
  while ((err = lock_file_1(lfname, false)) == EEXIST) {
    err = current_lock_owner(clasher, lfname);
    if (err != 0) return err == I_OWN_IT ? 0 : err;
  }
  return err;
}

static Value make_lock_file_name(Value fn) {
  fn = funcall_lisp(Q<"expand-file-name">, {fn, Qnil});
  return funcall_lisp(Q<"make-lock-file-name">, {fn});
}

[[noreturn]] static void report_file_errno(const char* what, Value file, int err) {
  Value msg = make_string_auto(strerror(err));
  Value sym = err == ENOENT ? Q<"file-missing"> : err == EEXIST ? Q<"file-already-exists"> : Qfile_error;
  xsignal3(sym, make_string_auto(what), msg, file);
}

static bool create_lockfiles() {
  Value v = find_symbol_value(Q<"create-lockfiles">);
  return !nilp(v) && !(v == Qunbound);
}

static void lock_file(Value fn) {
  Value lfname = Qnil;
  GcRoot keep(lfname);
  if (create_lockfiles()) {
    lfname = make_lock_file_name(fn);
    if (nilp(lfname)) return;
  }
  // A visited file changed on disk since it was visited: ask first.
  Value subject_buf = funcall_lisp(Q<"get-truename-buffer">, {fn});
  if (!nilp(subject_buf) && nilp(funcall_lisp(Q<"verify-visited-file-modtime">, {subject_buf})) &&
      !nilp(funcall_lisp(Q<"file-exists-p">, {fn})) &&
      !(!nilp(lfname) && current_lock_owner(nullptr, sbytes(lfname)) == I_OWN_IT))
    funcall_lisp(Q<"userlock--ask-user-about-supersession-threat">, {fn});
  if (nilp(lfname)) return;
  LockInfo info;
  std::string lf = sbytes(lfname);
  if (lock_if_free(&info, lf) == ANOTHER_OWNS_IT) {
    // "USER@HOST (pid PID)" for the question.
    std::string who = info.user.substr(0, info.dot) + " (pid " +
                      info.user.substr(info.dot + 1, info.colon - info.dot - 1) + ")";
    Value attack = funcall_lisp(Q<"ask-user-about-lock">, {fn, make_string_auto(who)});
    if (!nilp(attack)) lock_file_1(lf, true);
  }
}

static void unlock_file(Value fn) {
  Value lfname = make_lock_file_name(fn);
  if (nilp(lfname)) return;
  std::string lf = sbytes(lfname);
  int err = current_lock_owner(nullptr, lf);
  if (err == 0 || err == ANOTHER_OWNS_IT) return;
  if (err == I_OWN_IT) {
    if (unlink(lf.c_str()) == 0 || errno == ENOENT) return;
    err = errno;
  }
  report_file_errno("Unlocking file", fn, err);
}

static Value lock_file_f(Value file) {
  if (!stringp(file)) wrong_type(Qstringp, file);
  lock_file(file);
  return Qnil;
}

static Value unlock_file_f(Value file) {
  if (!stringp(file)) wrong_type(Qstringp, file);
  try {
    unlock_file(file);
  } catch (LispSignal& e) {
    Value conds = get(e.sym, Qerror_conditions);
    if (nilp(memq_value(Qfile_error, conds))) throw;
    Value err = e.err();
    GcRoot keep(err);
    funcall_lisp(Q<"userlock--handle-unlock-error">, {err});
  }
  return Qnil;
}

static Value file_truename_of(BufferObj* b, Value bv) {
  Value saved = current_buffer_value();
  if (!(saved == bv)) funcall_lisp(Q<"set-buffer">, {bv});
  Value tn = find_symbol_value(Q<"buffer-file-truename">);
  Value fnm = find_symbol_value(Q<"buffer-file-name">);
  if (!(saved == bv)) funcall_lisp(Q<"set-buffer">, {saved});
  return stringp(tn) && stringp(fnm) ? tn : Qnil;
}

// Used by modification (prepare_to_modify_buffer) and set-buffer-modified-p.
void lock_buffer_file_if_unmodified(BufferObj* b) {
  BufferObj* base = b->base ? b->base : b;
  if (base->save_modiff < base->modiff) return;
  Value tn = file_truename_of(base, buffer_value_of(base));
  if (stringp(tn)) funcall_lisp(Q<"lock-file">, {tn});
}

void unlock_buffer_file(BufferObj* b, Value bv) {
  if (!(b->save_modiff < b->modiff)) return;
  Value tn = file_truename_of(b, bv);
  if (stringp(tn)) funcall_lisp(Q<"unlock-file">, {tn});
}

// filelock.c unlock_all_files: kill-emacs releases the lock of every
// modified file buffer, so no .#FILE is left behind for the next editor.
void unlock_all_files() {
  for (Value l = funcall_lisp(Q<"buffer-list">, {}); consp(l); l = XCDR(l)) {
    Value bv = XCAR(l);
    if (!pvecp(bv, PVec::Buffer)) continue;
    BufferObj* b = native_of<BufferObj>(bv);
    if (!b->live) continue;
    try { unlock_buffer_file(b, bv); } catch (LispSignal&) {}
  }
}

EL_INIT(init_filelock) {
  DEFUN("lock-file", (Value file) -> Value { return lock_file_f(file); });
  DEFUN("unlock-file", (Value file) -> Value { return unlock_file_f(file); });
  DEFUN("lock-buffer", (Opt<Value> file) -> Value {
    Value f = file ? *file : file_truename_of(current_buffer(), current_buffer_value());
    if (file && !stringp(*file)) wrong_type(Qstringp, *file);
    BufferObj* b = current_buffer();
    if (b->save_modiff < b->modiff && !nilp(f)) funcall_lisp(Q<"lock-file">, {f});
    return Qnil;
  });
  DEFUN("unlock-buffer", () -> Value {
    unlock_buffer_file(current_buffer(), current_buffer_value());
    return Qnil;
  });
  DEFUN("file-locked-p", (Value filename) -> Value {
    Value lfname = make_lock_file_name(filename);
    if (nilp(lfname)) return Qnil;
    LockInfo locker;
    int owner = current_lock_owner(&locker, sbytes(lfname));
    switch (owner) {
      case I_OWN_IT: return Qt;
      case ANOTHER_OWNS_IT: return make_string(locker.user.substr(0, locker.at), false);
      case 0: return Qnil;
      default: report_file_errno("Testing file lock", filename, owner);
    }
  });
}

}  // namespace el
