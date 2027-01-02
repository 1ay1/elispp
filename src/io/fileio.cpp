// io/fileio.cpp — file system primitives (fileio.c / dired.c semantics).
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>
#include <random>
#include "core/platform.hpp"
#include "editor/buffer.hpp"
#include "editor/regex.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

std::string expand_file_name(std::string name, std::string dir);

static std::string str(Value s) { return std::string(xstring(s)->sv()); }
static std::string expand(Value f) { return expand_file_name(str(as<String>(f)), ""); }

[[noreturn]] static void file_error(const char* what, Value file, int err) {
  Value sym = err == ENOENT ? Qfile_missing
              : err == EEXIST ? Q<"file-already-exists">
              : err == EACCES || err == EPERM ? Q<"permission-denied">
                                               : Qfile_error;
  std::string msg = strerror(err);
  xsignal3(sym, make_string_auto(what), make_string_auto(msg), file);
}

// Emacs's Lisp timestamp: (HIGH LOW USEC PSEC).
static Value lisp_time(const timespec& ts) {
  int64_t s = ts.tv_sec;
  return list({make_fixnum(s >> 16), make_fixnum(s & 0xFFFF), make_fixnum(ts.tv_nsec / 1000),
               make_fixnum((ts.tv_nsec % 1000) * 1000)});
}

static std::string mode_string(mode_t m) {
  std::string s(10, '-');
  s[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : '-';
  const char* rwx = "rwxrwxrwx";
  for (int i = 0; i < 9; ++i) if (m & (0400 >> i)) s[size_t(i + 1)] = rwx[i];
  if (m & S_ISUID) s[3] = (m & S_IXUSR) ? 's' : 'S';
  if (m & S_ISGID) s[6] = (m & S_IXGRP) ? 's' : 'S';
  if (m & S_ISVTX) s[9] = (m & S_IXOTH) ? 't' : 'T';
  return s;
}

static Value file_attributes(const std::string& path, bool names) {
  struct stat st;
  if (lstat(path.c_str(), &st) != 0) return Qnil;
  Value type = Qnil;
  if (S_ISDIR(st.st_mode)) type = Qt;
  else if (S_ISLNK(st.st_mode)) {
    char buf[4096];
    ssize_t n = readlink(path.c_str(), buf, sizeof buf);
    type = n >= 0 ? make_string_auto(std::string_view(buf, size_t(n))) : Qt;
  }
  Value uid = make_fixnum(st.st_uid), gid = make_fixnum(st.st_gid);
  if (names) {
    if (passwd* pw = getpwuid(st.st_uid)) uid = make_string_auto(pw->pw_name);
    if (group* gr = getgrgid(st.st_gid)) gid = make_string_auto(gr->gr_name);
  }
  return list({type, make_fixnum(int64_t(st.st_nlink)), uid, gid, lisp_time(el::platform::atime(st)), lisp_time(el::platform::mtime(st)),
               lisp_time(el::platform::ctime(st)), make_integer(int64_t(st.st_size)), make_string_auto(mode_string(st.st_mode)), Qt,
               make_integer(int64_t(st.st_ino)), make_integer(int64_t(st.st_dev))});
}

// Directory entries sorted like Emacs (string<), with an optional regexp filter.
static std::vector<std::string> list_directory(const std::string& dir, Value match) {
  DIR* d = opendir(dir.c_str());
  if (!d) file_error("Opening directory", make_string_auto(dir), errno);
  std::vector<std::string> names;
  while (dirent* e = readdir(d)) names.push_back(e->d_name);
  closedir(d);
  if (stringp(match)) {
    std::vector<std::string> keep;
    for (auto& n : names) {
      Value r = funcall_lisp(Q<"string-match-p">, {match, make_string_auto(n)});
      if (!nilp(r)) keep.push_back(n);
    }
    names.swap(keep);
  }
  return names;
}

static Value directory_files(Value dir, Value full, Value match, Value nosort, Value count, bool attrs, Value idfmt) {
  std::string d = expand(dir);
  std::vector<std::string> names = list_directory(d, match);
  if (nilp(nosort)) std::sort(names.begin(), names.end());
  int64_t limit = fixnump(count) ? xfixnum(count) : -1;
  if (limit == 0) return Qnil;
  std::string prefix = d.ends_with("/") ? d : d + "/";
  GcVec out;
  for (auto& n : names) {
    if (limit >= 0 && int64_t(out.size()) >= limit) break;
    Value name = make_string_auto(nilp(full) ? n : prefix + n);
    if (attrs) out.push_back(cons(name, file_attributes(prefix + n, idfmt == Q<"string">)));
    else out.push_back(name);
  }
  Value r = Qnil;
  for (size_t i = out.size(); i-- > 0;) r = cons(out[i], r);
  return r;
}

static bool completion_ignored(const std::string& name, bool dir) {
  if (dir) return false;
  for (Value l = find_symbol_value(Q<"completion-ignored-extensions">); consp(l); l = XCDR(l))
    if (stringp(XCAR(l)) && name.ends_with(str(XCAR(l)))) return true;
  return false;
}

static Value file_completions(Value file, Value dir, bool all, Value pred) {
  std::string d = expand(dir);
  std::string prefix = str(file);
  bool fold = !nilp(find_symbol_value(Q<"completion-ignore-case">));
  std::vector<std::string> names = list_directory(d, Qnil);
  // Like dired.c: entries are consed in readdir order, so the result is reversed.
  std::reverse(names.begin(), names.end());
  GcVec matches;
  for (auto& n : names) {
    if (n == "." || n == "..") { if (prefix.empty() || n.compare(0, prefix.size(), prefix) != 0) continue; }
    bool ok = fold ? strncasecmp(n.c_str(), prefix.c_str(), prefix.size()) == 0 : n.compare(0, prefix.size(), prefix) == 0;
    if (!ok) continue;
    struct stat st;
    bool isdir = stat((d + "/" + n).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    std::string cand = isdir ? n + "/" : n;
    if (!all && completion_ignored(n, isdir)) continue;
    Value c = make_string_auto(cand);
    if (!nilp(pred) && nilp(funcall_lisp(pred, {c}))) continue;
    matches.push_back(c);
  }
  if (all) {
    Value r = Qnil;
    for (size_t i = matches.size(); i-- > 0;) r = cons(matches[i], r);
    return r;
  }
  if (matches.empty()) return Qnil;
  Value lst = Qnil;
  for (size_t i = matches.size(); i-- > 0;) lst = cons(matches[i], lst);
  GcRoot keep(lst);
  return funcall_lisp(Q<"try-completion">, {file, lst});
}

static Value make_temp(Value prefix, bool dir, Value suffix, Value text) {
  std::string p = expand(prefix);
  std::string s = stringp(suffix) ? str(suffix) : "";
  static std::mt19937_64 rng(std::random_device{}());
  static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string name = p;
    for (int i = 0; i < 6; ++i) name.push_back(chars[rng() % 62]);
    name += s;
    if (dir) {
      if (mkdir(name.c_str(), 0700) == 0) return make_string_auto(name);
    } else {
      int fd = open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd >= 0) {
        if (stringp(text)) {
          std::string data(xstring(text)->sv());
          if (::write(fd, data.data(), data.size()) < 0) {}
        }
        close(fd);
        return make_string_auto(name);
      }
    }
    if (errno != EEXIST) file_error("Creating file with prefix", prefix, errno);
  }
  file_error("Creating file with prefix", prefix, EEXIST);
}

static bool copy_contents(const std::string& from, const std::string& to, mode_t mode) {
  int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
  if (in < 0) return false;
  int out = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  if (out < 0) { close(in); return false; }
  char buf[65536];
  ssize_t n;
  while ((n = ::read(in, buf, sizeof buf)) > 0)
    if (::write(out, buf, size_t(n)) != n) { close(in); close(out); return false; }
  close(in);
  close(out);
  return n == 0;
}

static void check_overwrite(Value newname, Value ok, const char* what) {
  if (!nilp(ok) && !fixnump(ok)) return;
  std::string p = expand(newname);
  struct stat st;
  if (lstat(p.c_str(), &st) == 0) {
    if (fixnump(ok)) {
      Value q = funcall_lisp(Q<"yes-or-no-p">, {funcall_lisp(Q<"format-message">, {make_string_auto("File %s already exists; %s anyway? "), newname, make_string_auto(what)})});
      if (!nilp(q)) return;
    }
    xsignal2(Q<"file-already-exists">, make_string_auto("File already exists"), newname);
  }
}

static std::string target_name(Value file, Value newname) {
  std::string n = expand(newname);
  // Like Emacs: a directory NEWNAME (trailing slash) means "into it".
  if (str(newname).ends_with("/")) {
    std::string f = str(file);
    size_t slash = f.rfind('/');
    n += f.substr(slash == std::string::npos ? 0 : slash + 1);
  }
  return n;
}

// coding.c coding_inherit_eol_type: if CODING has undecided EOL, use
// PARENT's EOL type (or unix).
static Value coding_inherit_eol_type(Value coding, Value parent) {
  if (nilp(coding)) coding = Q<"raw-text">;
  Value eol = funcall_lisp(Q<"coding-system-eol-type">, {coding});
  if (!vectorp(eol)) return coding;
  int64_t idx = 0;
  if (!nilp(parent)) {
    Value pe = funcall_lisp(Q<"coding-system-eol-type">, {parent});
    if (fixnump(pe)) idx = xfixnum(pe);
  }
  return idx >= 0 && idx < int64_t(xvector(eol)->size) ? xvector(eol)->items()[idx] : coding;
}

static Value raw_text_coding_system(Value coding) {
  if (nilp(coding)) return Q<"raw-text">;
  if (funcall_lisp(Q<"coding-system-type">, {coding}) == Q<"raw-text">) return coding;
  Value eol = funcall_lisp(Q<"coding-system-eol-type">, {coding});
  if (vectorp(eol)) return Q<"raw-text">;
  Value rt = funcall_lisp(Q<"coding-system-eol-type">, {Q<"raw-text">});
  int64_t i = fixnump(eol) ? xfixnum(eol) : 0;
  return vectorp(rt) && i >= 0 && i < 3 ? xvector(rt)->items()[i] : Q<"raw-text">;
}

// fileio.c choose_write_coding_system.
static Value choose_write_coding_system(Value start, Value end, Value filename, Value append, Value visit,
                                        Value lockname) {
  auto var = [](Value s) { Value v = find_symbol_value(s); return v == Qunbound ? Qnil : v; };
  Value sscf = var(Q<"select-safe-coding-system-function">);
  bool have_sscf = !nilp(sscf) && !nilp(funcall_lisp(Q<"fboundp">, {sscf}));
  Value val = var(Q<"coding-system-for-write">);
  if (!nilp(val)) {
    if (!nilp(var(Q<"coding-system-require-warning">)) && have_sscf)
      val = funcall_lisp(sscf, {start, end, list2(Qt, val), Qnil, filename});
    return coding_inherit_eol_type(val, Qnil);
  }
  bool using_default_coding = false, force_raw_text = false;
  val = var(Q<"buffer-file-coding-system">);
  if (nilp(val) || nilp(funcall_lisp(Q<"local-variable-p">, {Q<"buffer-file-coding-system">, Qnil}))) {
    val = Qnil;
    if (nilp(var(Q<"enable-multibyte-characters">))) force_raw_text = true;
  }
  if (nilp(val)) {
    Value args[7] = {Q<"write-region">, start, end, filename, append, visit, lockname};
    Value cs = funcall(Q<"find-operation-coding-system">, args, 7);
    if (consp(cs) && !nilp(XCDR(cs))) val = XCDR(cs);
  }
  if (nilp(val)) {
    val = var(Q<"buffer-file-coding-system">);
    using_default_coding = true;
  }
  if (!nilp(val) && !force_raw_text && funcall_lisp(Q<"coding-system-type">, {val}) == Q<"raw-text">)
    force_raw_text = true;
  if (!force_raw_text && have_sscf) val = funcall_lisp(sscf, {start, end, val, Qnil, filename});
  if (!using_default_coding) {
    Value dflt = default_value(Q<"buffer-file-coding-system">);
    if (!nilp(dflt) && !(dflt == Qunbound)) val = coding_inherit_eol_type(val, dflt);
  }
  if (force_raw_text) val = raw_text_coding_system(val);
  return coding_inherit_eol_type(val, Qnil);
}

EL_INIT(init_fileio) {
  defvar_lisp("completion-ignored-extensions",
              list({make_string_auto(".o"), make_string_auto("~"), make_string_auto(".elc"), make_string_auto(".a")}));
  defvar_lisp("file-precious-flag", Qnil);
  defvar_lisp("write-region-inhibit-fsync", Qt);
  defvar_lisp("delete-by-moving-to-trash", Qnil);
  defvar_lisp("auto-save-list-file-name", Qnil);
  defvar_lisp("auto-save-visited-file-name", Qnil);
  defvar_lisp("auto-save-include-big-deletions", Qnil);
  defvar_lisp("create-lockfiles", Qt);
  defvar_lisp("file-name-coding-system", Qnil);
  defvar_lisp("default-file-name-coding-system", Q<"utf-8-unix">);

  // GNU catches expand-file-name's error: (file-attributes nil) is nil, which
  // bookmark.el relies on before any bookmark file exists
  DEFUN("file-attributes", (Value f, Opt<Value> idfmt) -> Value {
    if (!stringp(f)) return Qnil;
    return file_attributes(expand(Str::unchecked(f)), idfmt && *idfmt == Q<"string">);
  });
  DEFUN("file-attributes-lessp", (Value a, Value b) -> bool {
    return !nilp(funcall_lisp(Q<"string<">, {car(a), car(b)}));
  });
  DEFUN("directory-files", (Str d, Opt<Value> full, Opt<Value> match, Opt<Value> nosort, Opt<Value> count) -> Value {
    return directory_files(d, full.value_or(Qnil), match.value_or(Qnil), nosort.value_or(Qnil), count.value_or(Qnil), false, Qnil);
  });
  DEFUN("directory-files-and-attributes", (Str d, Opt<Value> full, Opt<Value> match, Opt<Value> nosort, Opt<Value> idfmt, Opt<Value> count) -> Value {
    return directory_files(d, full.value_or(Qnil), match.value_or(Qnil), nosort.value_or(Qnil), count.value_or(Qnil), true, idfmt.value_or(Qnil));
  });
  DEFUN("file-name-all-completions", (Str f, Str d) -> Value { return file_completions(f, d, true, Qnil); });
  DEFUN("file-name-completion", (Str f, Str d, Opt<Value> pred) -> Value { return file_completions(f, d, false, pred.value_or(Qnil)); });
  DEFUN("directory-name-p", (Str f) -> bool { return sv(f).ends_with("/"); });
  DEFUN("unhandled-file-name-directory", (Str f) -> Value {
    return funcall_lisp(Q<"file-name-as-directory">, {make_string_auto(expand(f))});
  });
  DEFUN("make-temp-file-internal", (Str prefix, Value dir_flag, Value suffix, Opt<Value> text) -> Value {
    return make_temp(prefix, !nilp(dir_flag), suffix, text.value_or(Qnil));
  });
  DEFUN("make-temp-name", (Str prefix) -> Value {
    static std::mt19937_64 rng(std::random_device{}());
    static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string n = str(prefix);
    for (int i = 0; i < 6; ++i) n.push_back(chars[rng() % 62]);
    return make_string_auto(n);
  });
  DEFUN("copy-file", (Str file, Str newname, Opt<Value> ok, Opt<Value> keep_time, Opt<Value> preserve_ids, Opt<Value> preserve_perms) -> Value {
    std::string from = expand(file), to = target_name(file, newname);
    check_overwrite(make_string_auto(to), ok.value_or(Qnil), "copy to it");
    struct stat st;
    if (stat(from.c_str(), &st) != 0) file_error("Copying file", file, errno);
    if (S_ISDIR(st.st_mode)) xsignal2(Qfile_error, make_string_auto("Non-regular file"), file);
    if (!copy_contents(from, to, st.st_mode & 07777)) file_error("Copying file", newname, errno);
    if (keep_time) {
      timespec ts[2] = {el::platform::atime(st), el::platform::mtime(st)};
      utimensat(AT_FDCWD, to.c_str(), ts, 0);
    }
    return Qnil;
  });
  DEFUN("rename-file", (Str file, Str newname, Opt<Value> ok) -> Value {
    std::string from = expand(file), to = target_name(file, newname);
    check_overwrite(make_string_auto(to), ok.value_or(Qnil), "rename to it");
    if (::rename(from.c_str(), to.c_str()) != 0) {
      if (errno == EXDEV) {
        struct stat st;
        if (stat(from.c_str(), &st) == 0 && copy_contents(from, to, st.st_mode & 07777) && unlink(from.c_str()) == 0) return Qnil;
      }
      file_error("Renaming", file, errno);
    }
    return Qnil;
  });
  DEFUN("add-name-to-file", (Str file, Str newname, Opt<Value> ok) -> Value {
    std::string to = target_name(file, newname);
    check_overwrite(make_string_auto(to), ok.value_or(Qnil), "make it a new name");
    if (link(expand(file).c_str(), to.c_str()) != 0) file_error("Adding new name", newname, errno);
    return Qnil;
  });
  DEFUN("make-symbolic-link", (Str target, Str linkname, Opt<Value> ok) -> Value {
    std::string to = target_name(target, linkname);
    std::string t = str(target);
    if (ok && fixnump(*ok)) {
      if (t.starts_with("~")) t = expand(target);
      else if (t.starts_with("/:")) t = t.substr(2);
    }
    if (symlink(t.c_str(), to.c_str()) == 0) return Qnil;
    if (errno == EEXIST) {
      check_overwrite(make_string_auto(to), ok.value_or(Qnil), "make it a link");
      unlink(to.c_str());
      if (symlink(t.c_str(), to.c_str()) == 0) return Qnil;
    }
    file_error("Making symbolic link", linkname, errno);
  });
  DEFUN("delete-directory-internal", (Str d) -> Value {
    if (rmdir(expand(d).c_str()) != 0) file_error("Removing directory", d, errno);
    return Qnil;
  });
  DEFUN("delete-file-internal", (Str f) -> Value {
    if (unlink(expand(f).c_str()) != 0 && errno != ENOENT) file_error("Removing old name", f, errno);
    return Qnil;
  });
  DEFUN("make-directory-internal", (Str d) -> Value {
    if (mkdir(expand(d).c_str(), 0777) != 0) file_error("Creating directory", d, errno);
    return Qnil;
  });
  DEFUN("set-file-modes", (Str f, Int64 mode, Opt<Value> flag) -> Value {
    std::string p = expand(f);
    if (flag && *flag == Q<"nofollow"> ? fchmodat(AT_FDCWD, p.c_str(), mode_t(mode.get()), AT_SYMLINK_NOFOLLOW) != 0
                                        : chmod(p.c_str(), mode_t(mode.get())) != 0)
      file_error("Doing chmod", f, errno);
    return Qnil;
  });
  DEFUN("set-file-times", (Str f, Opt<Value> t, Opt<Value> flag) -> bool {
    timespec ts[2];
    if (!t || nilp(*t)) { ts[0].tv_nsec = ts[1].tv_nsec = UTIME_NOW; ts[0].tv_sec = ts[1].tv_sec = 0; }
    else {
      double s = xfloat(funcall_lisp(Q<"float-time">, {*t}));
      ts[0].tv_sec = ts[1].tv_sec = time_t(s);
      ts[0].tv_nsec = ts[1].tv_nsec = long((s - double(time_t(s))) * 1e9);
    }
    return utimensat(AT_FDCWD, expand(f).c_str(), ts, 0) == 0;
  });
  DEFUN("file-symlink-p", (Str f) -> Value {
    char buf[4096];
    ssize_t n = readlink(expand(f).c_str(), buf, sizeof buf);
    return n >= 0 ? make_string_auto(std::string_view(buf, size_t(n))) : Qnil;
  });
  DEFUN("file-truename", (Str f, Opt<Value> c, Opt<Value> p) -> Value {
    std::string e = expand(f);
    char buf[PATH_MAX];
    bool dir = sv(f).ends_with("/");
    if (realpath(e.c_str(), buf)) {
      std::string r = buf;
      if (dir && !r.ends_with("/")) r += "/";
      return make_string_auto(r);
    }
    return make_string_auto(e);
  });
  DEFUN("file-selinux-context", (Str f) -> Value { return list({Qnil, Qnil, Qnil, Qnil}); });
  DEFUN("set-file-selinux-context", (Str f, Value c) -> Value { return Qnil; });
  DEFUN("file-acl", (Str f) -> Value { return Qnil; });
  DEFUN("set-file-acl", (Str f, Value a) -> Value { return Qnil; });
  // fileio.c: a buffer's modtime is a timespec whose nsec is
  // UNKNOWN_MODTIME_NSECS (-2) or NONEXISTENT_MODTIME_NSECS (-1) for the
  // flags 0 and -1, plus the size recorded with it (-1: don't check).
  DEFUN("visited-file-modtime", () -> Value {
    BufferObj* b = current_buffer();
    if (b->visited_modtime_nsec < 0) return make_fixnum(-2 - b->visited_modtime_nsec);
    return lisp_time(timespec{time_t(b->visited_modtime_sec), long(b->visited_modtime_nsec)});
  });
  DEFUN("set-visited-file-modtime", (Opt<Value> t) -> Value {
    BufferObj* b = current_buffer();
    if (t && !nilp(*t)) {
      if (fixnump(*t)) {
        int64_t flag = xfixnum(*t);
        if (flag < -1 || flag > 0) xsignal2(Qargs_out_of_range, *t, make_fixnum(-1));
        b->visited_modtime_sec = 0;
        b->visited_modtime_nsec = -2 - flag;
      } else {
        Value ts = funcall_lisp(Q<"time-convert">, {*t, Q<"list">});
        int64_t hi = xfixnum(car(ts)), lo = xfixnum(car(cdr(ts)));
        int64_t us = xfixnum(car(cdr(cdr(ts)))), ps = xfixnum(car(cdr(cdr(cdr(ts)))));
        b->visited_modtime_sec = hi * 65536 + lo;
        b->visited_modtime_nsec = us * 1000 + ps / 1000;
      }
      b->visited_modtime_size = -1;
      return Qnil;
    }
    if (b->base) error("An indirect buffer does not have a visited file");
    Value f = funcall_lisp(Q<"expand-file-name">, {find_symbol_value(Q<"buffer-file-name">), Qnil});
    GcRoot keep(f);
    Value handler = funcall_lisp(Q<"find-file-name-handler">, {f, Q<"set-visited-file-modtime">});
    if (!nilp(handler)) return funcall_lisp(handler, {Q<"set-visited-file-modtime">, Qnil});
    struct stat st;
    if (stat(str(f).c_str(), &st) == 0) {
      b->visited_modtime_sec = el::platform::mtime(st).tv_sec;
      b->visited_modtime_nsec = el::platform::mtime(st).tv_nsec;
      b->visited_modtime_size = st.st_size;
    } else if (errno != ENOENT && errno != ENOTDIR) {
      file_error("Getting attributes", f, errno);
    }
    return Qnil;
  });
  DEFUN("verify-visited-file-modtime", (Opt<Value> buf) -> bool {
    BufferObj* b = buf && !nilp(*buf) ? as<BufferObj>(*buf).ptr() : current_buffer();
    Value bv = buf && !nilp(*buf) ? *buf : current_buffer_value();
    Value f = funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-name">, bv});
    if (!stringp(f) || b->visited_modtime_nsec == -2) return true;
    Value handler = funcall_lisp(Q<"find-file-name-handler">, {f, Q<"verify-visited-file-modtime">});
    if (!nilp(handler))
      return !nilp(funcall_lisp(handler, {Q<"verify-visited-file-modtime">, buf.value_or(Qnil)}));
    struct stat st;
    if (stat(expand(f).c_str(), &st) != 0) {
      // time_error_value: a missing file has the NONEXISTENT modtime.
      if (errno != ENOENT && errno != ENOTDIR) return false;
      return b->visited_modtime_nsec == -1;
    }
    return el::platform::mtime(st).tv_sec == b->visited_modtime_sec && el::platform::mtime(st).tv_nsec == b->visited_modtime_nsec &&
           (b->visited_modtime_size < 0 || st.st_size == b->visited_modtime_size);
  });
  DEFUN("next-read-file-uses-dialog-p", () -> bool { return false; });
  DEFUN("invocation-directory", () -> Value { return find_symbol_value(Q<"invocation-directory">); });
  // fileio.c Fsubstitute_in_file_name (the handler is dispatched by
  // filenames.cpp).  Environment variables are substituted by env.el's
  // substitute-env-in-file-name.
  DEFUN("substitute-in-file-name", (Str f) -> Value {
    auto user_homedir = [](std::string_view name) -> bool {
      size_t len = 0;
      while (len < name.size() && name[len] != '/') ++len;
      if (len == 0) return false;
      std::string u(name.substr(0, len));
      passwd* pw = getpwnam(u.c_str());
      return pw && !(pw->pw_dir && pw->pw_dir[0] != '/');
    };
    auto absolute_p = [&](std::string_view s) {
      return !s.empty() && (s[0] == '/' || (s[0] == '~' && (s.size() == 1 || s[1] == '/' || user_homedir(s.substr(1)))));
    };
    // search_embedded_absfilename: offset of an absolute name after a `/'.
    auto embedded = [&](std::string_view s) -> size_t {
      for (size_t p = 1; p < s.size(); ++p)
        if (s[p - 1] == '/' && absolute_p(s.substr(p))) return p;
      return std::string_view::npos;
    };
    Value filename = f;
    bool mb = xstring(filename)->multibyte();
    std::string_view nm = xstring(filename)->sv();
    if (size_t p = embedded(nm); p != std::string_view::npos)
      return funcall_lisp(Q<"substitute-in-file-name">, {make_string(std::string(nm.substr(p)), mb)});
    bool substituted = false;
    if (!nilp(funcall_lisp(Q<"fboundp">, {Q<"substitute-env-in-file-name">}))) {
      Value tmp = funcall_lisp(Q<"substitute-env-in-file-name">, {filename});
      if (!stringp(tmp)) wrong_type(Qstringp, tmp);
      if (!(tmp == filename)) substituted = true;
      filename = tmp;
    }
    if (!substituted) return filename;
    GcRoot keep(filename);
    std::string_view x = xstring(filename)->sv();
    size_t start = 0;
    for (size_t p; (p = embedded(x.substr(start))) != std::string_view::npos;) start += p;
    if (start == 0) return filename;
    return make_string(std::string(x.substr(start)), xstring(filename)->multibyte());
  });
  DEFUN("insert-file-contents", (Str f, Opt<Value> visit, Opt<Value> beg, Opt<Value> end, Opt<Value> replace) -> Value {
    extern bool read_file_raw(const std::string& path, std::string* out, bool* plain);
    extern bool read_file_part(const std::string& path, int64_t beg, int64_t end, std::string* out);
    // fileio.c empty_undo_list_p: if the undo log only contains the
    // insertion (first fill of a visiting buffer), drop it.
    bool empty_undo_list_p = visit && !nilp(*visit) && nilp(find_symbol_value(Q<"buffer-undo-list">)) &&
                             current_buffer()->z() == 1;
    std::string text;
    bool plain = false;   // known to be plain_text
    std::string p = expand(f);
    struct stat st;
    bool exists = stat(p.c_str(), &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) xsignal3(Qfile_error, make_string_auto("Read error"), make_string_auto("Is a directory"), make_string_auto(p));
    bool regular = exists && S_ISREG(st.st_mode);
    bool ranged = beg || end;
    if (exists && !regular) {
      // fileio.c: non-regular files can't seek; BEG must be nil and END bounds
      // the read (otherwise read until EOF, which may never come).
      if (beg && !nilp(*beg)) xsignal2(Qfile_error, make_string_auto("Read error"), make_string_auto("Illegal seek"));
      int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0) xsignal3(Qfile_missing, make_string_auto("Opening input file"), make_string_auto(strerror(errno)), f);
      int64_t limit = end && fixnump(*end) ? xfixnum(*end) : INT64_MAX;
      char buf[65536];
      while (int64_t(text.size()) < limit) {
        ssize_t want = ssize_t(std::min<int64_t>(int64_t(sizeof buf), limit - int64_t(text.size())));
        ssize_t r = read(fd, buf, size_t(want));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        text.append(buf, size_t(r));
      }
      close(fd);
      ranged = false;
    } else if (!exists || !(ranged ? read_file_part(p, beg && fixnump(*beg) ? xfixnum(*beg) : 0, end && fixnump(*end) ? xfixnum(*end) : INT64_MAX, &text) : read_file_raw(p, &text, &plain))) {
      if (visit) {
        funcall_lisp(Q<"set">, {Q<"buffer-file-name">, make_string_auto(p)});
        // fileio.c: visiting a missing file records the NONEXISTENT modtime.
        current_buffer()->visited_modtime_sec = 0;
        current_buffer()->visited_modtime_nsec = -1;
        current_buffer()->visited_modtime_size = -1;
      }
      xsignal3(Qfile_missing, make_string_auto("Opening input file"), make_string_auto("No such file or directory"), f);
    }
    // Decode with coding-system-for-read; else ask set-auto-coding-function
    // (coding: tags, auto-coding-alist...) about the head and tail of the
    // file, then file-coding-system-alist; else detect.
    Value coding = find_symbol_value(Q<"coding-system-for-read">);
    if (nilp(coding) || coding == Qunbound) {
      coding = Qnil;
      Value sacf = find_symbol_value(Q<"set-auto-coding-function">);
      if (regular && !nilp(sacf) && !(sacf == Qunbound) && !text.empty()) {
        // fileio.c: read up to 4 KiB; if the file is longer, keep the
        // first 1 KiB and append what follows from max(4 KiB, size - 3 KiB)
        // (at most 15 KiB, the rest of the 16 KiB read buffer).
        std::string probe;
        if (text.size() <= 4096) probe = text;
        else {
          size_t tail = std::max<size_t>(4096, text.size() - 3072);
          probe = text.substr(0, 1024) + text.substr(tail, std::min<size_t>(text.size() - tail, 16384 - 1024));
        }
        Value saved = current_buffer_value();
        // fileio.c uses " *code-converting-work*" only when the current
        // buffer is not empty; into an empty buffer it inserts and decides
        // in place, leaving no extra buffer behind. Use a buffer that is
        // killed afterwards for that case.
        bool reuse = !current_buffer()->text.empty();
        Value work = reuse ? funcall_lisp(Q<"get-buffer-create">, {make_string_auto(" *code-converting-work*"), Qt})
                           : funcall_lisp(Q<"generate-new-buffer">, {make_string_auto(" *code-conversion-work*"), Qt});
        GcRoot kw(work);
        auto done = [&] {
          funcall_lisp(Q<"set-buffer">, {saved});
          if (!reuse) funcall_lisp(Q<"kill-buffer">, {work});
        };
        funcall_lisp(Q<"set-buffer">, {work});
        try {
          size_t depth = specpdl.size();
          specbind(Q<"inhibit-read-only">, Qt);
          funcall_lisp(Q<"set">, {Q<"buffer-undo-list">, Qt});
          funcall_lisp(Q<"erase-buffer">, {});
          funcall_lisp(Q<"set-buffer-multibyte">, {Qnil});
          funcall_lisp(Q<"insert">, {make_string(probe, false)});
          funcall_lisp(Q<"goto-char">, {make_fixnum(1)});
          unbind_to(depth);
          coding = funcall_lisp(sacf, {make_string_auto(p), make_fixnum(int64_t(probe.size()))});
        } catch (...) {
          done();
          throw;
        }
        done();
      }
      if (nilp(coding)) {
        Value ops[6] = {Q<"insert-file-contents">, make_string_auto(p), visit.value_or(Qnil), beg.value_or(Qnil),
                        end.value_or(Qnil), replace.value_or(Qnil)};
        coding = funcall(Q<"find-operation-coding-system">, ops, 6);
        if (consp(coding)) coding = XCAR(coding);
      }
      if (nilp(coding)) coding = Q<"undecided">;
    }
    if (nilp(find_symbol_value(Q<"enable-multibyte-characters">)))
      coding = funcall_lisp(Q<"coding-system-change-text-conversion">, {coding, Q<"raw-text">});
    extern Value decode_coding_for_file(std::string_view raw, Value coding, std::string_view* direct, bool plain);
    extern int64_t insert_file_text(BufferObj* b, std::string&& bytes, std::string_view text, bool ascii);
    // (a big file's text goes from its bytes into the buffer, with no string between)
    std::string_view direct;
    const bool straight = !(replace && !nilp(*replace)) && current_buffer()->multibyte && text.size() > 65536;
    Value s = decode_coding_for_file(std::string_view(text), coding, straight ? &direct : nullptr, plain);
    if (!direct.data()) std::string().swap(text);   // a big file's bytes are not kept while its text is inserted
    GcRoot keep(s);
    Value used = find_symbol_value(Q<"last-coding-system-used">);
    bool replacing = replace && !nilp(*replace);
    int64_t replaced_middle = -1;   // REPLACE: chars actually inserted
    std::function<void()> restore_pt;
    GcRoot ptroot(Qnil);
    if (replacing && current_buffer()->multibyte) {
      // fileio.c: REPLACE keeps the text that already matches at the start
      // and end of the accessible portion and only replaces the middle, so
      // markers and point outside it stay put and an unchanged file doesn't
      // modify the buffer.  Point inside the middle keeps its relative place.
      BufferObj* b = current_buffer();
      std::vector<int64_t> nc = string_to_chars(s);
      int64_t begv = b->begv, zv = b->zv;
      size_t n_old = size_t(zv - begv), pre = 0, suf = 0;
      while (pre < n_old && pre < nc.size() && int64_t(b->text[size_t(begv - 1) + pre]) == nc[pre]) ++pre;
      while (suf < n_old - pre && suf < nc.size() - pre &&
             int64_t(b->text[size_t(zv - 2) - suf]) == nc[nc.size() - 1 - suf])
        ++suf;
      int64_t ds = begv + int64_t(pre), de = zv - int64_t(suf);
      int64_t oldpt = b->pt;
      Value ptm = funcall_lisp(Q<"point-marker">, {});
      ptroot.v = ptm;
      size_t depth = specpdl.size();
      if (visit) specbind(Q<"inhibit-read-only">, Qt);
      // Inserting while visiting makes the buffer more like the file:
      // no supersession prompt (fileio.c binds buffer-file-name to nil).
      if (visit && b->begv == 1 && b->zv == int64_t(b->text.size()) + 1) specbind(Q<"buffer-file-name">, Qnil);
      if (de > ds) funcall_lisp(Q<"delete-region">, {make_fixnum(ds), make_fixnum(de)});
      int64_t mid = int64_t(nc.size() - pre - suf);
      if (mid > 0) {
        funcall_lisp(Q<"goto-char">, {make_fixnum(ds)});
        funcall_lisp(Q<"insert">, {funcall_lisp(Q<"substring">, {s, make_fixnum(int64_t(pre)),
                                                                  make_fixnum(int64_t(nc.size() - suf))})});
      }
      unbind_to(depth);
      // fileio.c: point stays at the start of the inserted text while the
      // coding/format hooks run; restore_point_unwind puts it back after.
      funcall_lisp(Q<"goto-char">, {make_fixnum(ds)});
      restore_pt = [ptm, oldpt, ds, de, mid] {
        funcall_lisp(Q<"goto-char">, {ptm});
        funcall_lisp(Q<"set-marker">, {ptm, Qnil});
        if (mid > 0 && oldpt > ds && oldpt <= de) {
          double growth = double(mid) / double(de - ds);
          funcall_lisp(Q<"goto-char">, {make_fixnum(ds + int64_t(growth * double(oldpt - ds)))});
        }
      };
      replaced_middle = mid;
    } else if (replacing) {
      funcall_lisp(Q<"erase-buffer">, {});
    }
    bool was_empty = replacing || current_buffer()->text.empty();
    Value pt = funcall_lisp(Q<"point">, {});
    int64_t direct_n = 0;
    if (replaced_middle < 0) {
      size_t depth = specpdl.size();
      specbind(Q<"inhibit-read-only">, visit ? Qt : find_symbol_value(Q<"inhibit-read-only">));
      if (direct.data()) direct_n = insert_file_text(current_buffer(), std::move(text), direct, plain);
      else funcall_lisp(Q<"insert">, {s});
      unbind_to(depth);
      funcall_lisp(Q<"goto-char">, {pt});
    }
    if (visit) {
      if (empty_undo_list_p) funcall_lisp(Q<"set">, {Q<"buffer-undo-list">, Qnil});
      funcall_lisp(Q<"set">, {Q<"buffer-file-name">, make_string_auto(p)});
      funcall_lisp(Q<"set-visited-file-modtime">, {});
      funcall_lisp(Q<"set-buffer-modified-p">, {Qnil});
      if (!nilp(used)) funcall_lisp(Q<"set">, {Q<"buffer-file-coding-system">, used});
    } else if (was_empty && !nilp(used)) {
      // Emacs also records the detected coding when inserting into an empty buffer.
      funcall_lisp(Q<"set">, {Q<"buffer-file-coding-system">, used});
    }
    int64_t inserted = replaced_middle >= 0 ? replaced_middle : direct.data() ? direct_n : xstring(s)->size;
    Value visitv = visit.value_or(Qnil);
    auto check_inserted = [&](Value v) {
      BufferObj* b = current_buffer();
      if (!fixnump(v) || xfixnum(v) < 0 || xfixnum(v) > b->zv - b->pt) wrong_type(Q<"inserted-chars">, v);
      return xfixnum(v);
    };
    // The deletions and insertions above ran change hooks, which may encode
    // things of their own (Eglot counts columns in UTF-16): what this read was
    // decoded with is still `used' (fileio.c sets it here), or a file reverted
    // would be saved in the hooks' coding.
    if (!nilp(used)) funcall_lisp(Q<"set">, {Q<"last-coding-system-used">, used});
    if (!nilp(funcall_lisp(Q<"fboundp">, {Q<"after-insert-file-set-coding">}))) {
      Value v = funcall_lisp(Q<"after-insert-file-set-coding">, {make_fixnum(inserted), visitv});
      if (!nilp(v)) inserted = check_inserted(v);
    }
    // Decode file formats, then run after-insert-file-functions, without
    // modification hooks or undo records (fileio.c).
    if (inserted > 0 && !nilp(funcall_lisp(Q<"fboundp">, {Q<"format-decode">}))) {
      size_t depth = specpdl.size();
      specbind(Q<"inhibit-point-motion-hooks">, Qt);
      specbind(Q<"inhibit-modification-hooks">, Qt);
      Value old_undo = find_symbol_value(Q<"buffer-undo-list">);
      GcRoot keep_undo(old_undo);
      funcall_lisp(Q<"set">, {Q<"buffer-undo-list">, Qt});
      try {
        bool rep = replace && !nilp(*replace);
        auto run = [&](Value fn, bool fmt) {
          BufferObj* b = current_buffer();
          if (!rep) {
            Value v = fmt ? funcall_lisp(fn, {Qnil, make_fixnum(inserted), visitv}) : funcall_lisp(fn, {make_fixnum(inserted)});
            if (fmt || !nilp(v)) inserted = check_inserted(v);
            return;
          }
          int64_t opoint = b->pt, oinserted = b->zv - b->begv, ochars = b->chars_modiff;
          b->pt = b->begv;
          Value v = fmt ? funcall_lisp(fn, {Qnil, make_fixnum(oinserted), visitv}) : funcall_lisp(fn, {make_fixnum(oinserted)});
          if (!fmt && nilp(v)) return;
          int64_t n = check_inserted(v);
          if (ochars == current_buffer()->chars_modiff) current_buffer()->pt = opoint;
          else inserted = n;
        };
        run(Q<"format-decode">, true);
        Value fns = find_symbol_value(Q<"after-insert-file-functions">);
        if (fns == Qunbound) fns = Qnil;
        // FOR_EACH_TAIL: a circular list signals circular-list.
        Value tortoise = fns;
        int64_t steps = 0;
        for (Value l = fns; consp(l); l = XCDR(l)) {
          run(XCAR(l), false);
          if (++steps % 2 == 0) {
            tortoise = XCDR(tortoise);
            if (tortoise == XCDR(l)) xsignal1(Q<"circular-list">, fns);
          }
        }
      } catch (...) {
        funcall_lisp(Q<"set">, {Q<"buffer-undo-list">, old_undo});
        unbind_to(depth);
        if (restore_pt) restore_pt();
        throw;
      }
      funcall_lisp(Q<"set">, {Q<"buffer-undo-list">, old_undo});
      unbind_to(depth);
    }
    if (restore_pt) restore_pt();
    return list2(make_string_auto(p), make_fixnum(inserted));
  });
  // fileio.c write_region (file-name handlers are dispatched by filenames.cpp).
  DEFUN("write-region", (Value start, Value end, Str file, Opt<Value> append_, Opt<Value> visit_, Opt<Value> lockname_, Opt<Value> mustbenew_) -> Value {
    extern bool auto_saving;
    Value append = append_.value_or(Qnil), visit = visit_.value_or(Qnil);
    Value lockname = lockname_.value_or(Qnil), mustbenew = mustbenew_.value_or(Qnil);
    bool visiting = visit == Qt || stringp(visit);
    bool quietly = !nilp(visit) && !visiting;
    if (current_buffer()->base && visiting) error("Cannot do file visiting in an indirect buffer");
    if (!nilp(start) && !stringp(start)) {
      // validate_region
      Value s = funcall_lisp(Q<"+">, {start}), e = funcall_lisp(Q<"+">, {end});
      if (xfixnum(s) > xfixnum(e)) std::swap(s, e);
      if (xfixnum(s) < current_buffer()->begv || xfixnum(e) > current_buffer()->zv)
        xsignal2(Qargs_out_of_range, start, end);
      start = s, end = e;
    }
    Value filename = funcall_lisp(Q<"expand-file-name">, {file, Qnil});
    GcRoot keepfn(filename);
    std::string p = str(filename);
    if (!nilp(mustbenew) && mustbenew != Q<"excl">) {
      // barf_or_query_if_file_exists (quick: y-or-n-p)
      struct stat st;
      if (stat(p.c_str(), &st) == 0) {
        Value q = funcall_lisp(Q<"y-or-n-p">, {funcall_lisp(Q<"format-message">,
            {make_string_auto("File %s already exists; overwrite anyway? "), filename})});
        if (nilp(q)) xsignal2(Q<"file-already-exists">, make_string_auto("File already exists"), filename);
      }
    }
    Value visit_file = stringp(visit) ? funcall_lisp(Q<"expand-file-name">, {visit, Qnil}) : filename;
    GcRoot keepvf(visit_file);
    if (nilp(lockname)) lockname = visit_file;
    GcRoot keepln(lockname);

    size_t count = specpdl.size();
    extern Value save_state(int which);
    record_unwind(SpecBinding::UnwindRestriction, save_state(1));
    if (nilp(start)) funcall_lisp(Q<"widen">, {});
    // build_annotations
    specbind(Q<"write-region-annotation-buffers">, list1(current_buffer_value()));
    Value given_buffer = current_buffer_value();
    Value annotations = Qnil;
    GcRoot keepann(annotations);
    auto merge = [](Value a, Value b) {
      // fileio.c merges with car-less-than-car; sort via the GC-safe `sort'
      // (a Lisp predicate inside std::stable_sort is a GC hazard).
      Value all = funcall_lisp(Q<"append">, {a, b});
      GcRoot keep(all);
      return funcall_lisp(Q<"sort">, {all, Q<"car-less-than-car">});
    };
    if (!stringp(start)) {
      Value original_buffer = current_buffer_value();
      GcRoot keepob(original_buffer);
      bool used_global = false;
      Value fns = find_symbol_value(Q<"write-region-annotate-functions">);
      GcRoot keepfns(fns);
      for (Value l = fns; consp(l); l = XCDR(l)) {
        if (XCAR(l) == Qt && !used_global) {
          used_global = true;
          l = cons(Qnil, funcall_lisp(Q<"append">, {funcall_lisp(Q<"default-value">, {Q<"write-region-annotate-functions">}), XCDR(l)}));
          fns = l;
          continue;
        }
        Value gb = current_buffer_value();
        set_internal(Q<"write-region-annotations-so-far">, annotations);
        Value res = funcall_lisp(XCAR(l), {start, end});
        if (!(current_buffer_value() == gb)) {
          set_internal(Q<"write-region-annotation-buffers">,
                       cons(current_buffer_value(), find_symbol_value(Q<"write-region-annotation-buffers">)));
          start = make_fixnum(current_buffer()->begv);
          end = make_fixnum(current_buffer()->zv);
          annotations = Qnil;
        }
        funcall_lisp(Q<"length">, {res});
        annotations = merge(annotations, res);
      }
      Value fmt = find_symbol_value(auto_saving && find_symbol_value(Q<"buffer-auto-save-file-format">) != Qt
                                        ? Q<"buffer-auto-save-file-format">
                                        : Q<"buffer-file-format">);
      GcRoot keepfmt(fmt);
      int64_t i = 0;
      for (Value l = fmt; consp(l); l = XCDR(l)) {
        Value gb = current_buffer_value();
        set_internal(Q<"write-region-annotations-so-far">, annotations);
        Value res = funcall_lisp(Q<"format-annotate-function">,
                                 {XCAR(l), start, end, original_buffer, make_fixnum(i++)});
        if (!(current_buffer_value() == gb)) {
          start = make_fixnum(current_buffer()->begv);
          end = make_fixnum(current_buffer()->zv);
          annotations = Qnil;
        }
        if (consp(res)) annotations = merge(annotations, res);
      }
      if (!(current_buffer_value() == given_buffer)) {
        start = make_fixnum(current_buffer()->begv);
        end = make_fixnum(current_buffer()->zv);
      }
    }
    if (nilp(start)) {
      start = make_fixnum(current_buffer()->begv);
      end = make_fixnum(current_buffer()->zv);
    }
    Value coding = choose_write_coding_system(start, end, filename, append, visit, lockname);
    GcRoot keepc(coding);
    set_internal(Q<"last-coding-system-used">, coding);

    // The text, with the annotations interspersed (a_write). A buffer written
    // as its own bytes (UTF-8, Unix line ends) is not made a string first, and
    // that string another: it goes to the file a megabyte at a time below.
    extern bool coding_writes_as_is(Value coding);
    int64_t stream_from = 0, stream_to = 0;
    bool stream = false;
    if (!stringp(start) && !consp(annotations) && current_buffer()->multibyte && coding_writes_as_is(coding)) {
      BufferObj* b = current_buffer();
      stream_from = position_arg(start), stream_to = position_arg(end);
      if (stream_from > stream_to) std::swap(stream_from, stream_to);
      if (stream_from >= b->begv && stream_to <= b->zv) {
        char32_t most = 0;   // a raw byte is written as itself, not as its two bytes: the long way
        b->text.each(size_t(stream_from - 1), size_t(stream_to - stream_from),
                     [&]<class C>(const C* t, size_t k) {
                       if constexpr (sizeof(C) > 1) for (size_t i = 0; i < k; ++i) most = std::max(most, t[i]);
                     });
        stream = most <= char32_t(MAX_5_BYTE_CHAR);
      }
    }
    Value text = stream ? Qnil : stringp(start) ? start
                                : funcall_lisp(Q<"buffer-substring-no-properties">, {start, end});
    GcRoot keept(text);
    if (!stringp(start) && consp(annotations)) {
      int64_t pos = xfixnum(start), stop = xfixnum(end);
      Value pieces = Qnil;
      for (Value l = annotations; consp(l); l = XCDR(l)) {
        Value a = XCAR(l);
        if (!consp(a) || !fixnump(XCAR(a))) continue;
        int64_t at = std::clamp(xfixnum(XCAR(a)), pos, stop);
        if (at > pos) pieces = cons(funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(pos), make_fixnum(at)}), pieces);
        pos = at;
        if (stringp(XCDR(a))) pieces = cons(XCDR(a), pieces);
      }
      if (stop > pos) pieces = cons(funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(pos), make_fixnum(stop)}), pieces);
      text = funcall_lisp(Q<"apply">, {Q<"concat">, nreverse_list(pieces)});
    }
    Value enc = stream ? Qnil : funcall_lisp(Q<"encode-coding-string">, {text, coding, Qt});
    GcRoot keepe(enc);
    set_internal(Q<"last-coding-system-used">, coding);

    bool file_locked = false;
    if (!auto_saving) {
      funcall_lisp(Q<"lock-file">, {lockname});
      file_locked = true;
    }
    int flags = O_WRONLY | O_CREAT | O_CLOEXEC;
    flags |= mustbenew == Q<"excl"> ? O_EXCL : !nilp(append) ? 0 : O_TRUNC;
    bool seek = fixnump(append) || floatp(append);
    if (!nilp(append) && !seek) flags |= O_APPEND;
    int fd = open(p.c_str(), flags, 0666);
    if (fd < 0) {
      int err = errno;
      if (file_locked) funcall_lisp(Q<"unlock-file">, {lockname});
      file_error("Opening output file", filename, err);
    }
    if (seek) {
      int64_t off = fixnump(append) ? xfixnum(append) : int64_t(xfloat(append));
      if (lseek(fd, off < 0 ? 0 : off, off < 0 ? SEEK_END : SEEK_SET) < 0) {
        int err = errno;
        close(fd);
        if (file_locked) funcall_lisp(Q<"unlock-file">, {lockname});
        file_error("Setting file position", filename, err);
      }
    }
    bool ok = true;
    int save_errno = 0;
    const auto put = [&](const char* data, size_t n) {
      for (size_t off = 0; ok && off < n;) {
        ssize_t w = write(fd, data + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { ok = false; save_errno = errno; break; }
        off += size_t(w);
      }
    };
    if (stream) {
      BufferObj* b = current_buffer();
      stream_to = std::min(stream_to, b->z());
      stream_from = std::min(stream_from, stream_to);
      constexpr size_t kChars = size_t(1) << 18;   // at most 5 bytes each
      std::unique_ptr<uint8_t[]> bytes;
      b->text.each(size_t(stream_from - 1), size_t(stream_to - stream_from), [&]<class C>(const C* t, size_t k) {
        if constexpr (sizeof(C) == 1) put(t, k);   // (ASCII lies there as it is written)
        else {
          if (!bytes) bytes.reset(new uint8_t[kChars * 5]);
          for (size_t i = 0; ok && i < k; i += kChars) {
            const uint8_t* e = chars_encode(t + i, std::min(kChars, k - i), bytes.get());
            put(reinterpret_cast<const char*>(bytes.get()), size_t(e - bytes.get()));
          }
        }
      });
    } else {
      std::string_view out = xstring(enc)->sv();
      put(out.data(), out.size());
    }
    struct stat st{};
    bool have_mtime = false;
    if (visiting) {
      if (fstat(fd, &st) == 0) have_mtime = true;
      else ok = false, save_errno = errno;
    }
    if (close(fd) < 0) ok = false, save_errno = errno;
    // write-region-post-annotation-function in each annotation buffer.
    for (Value bl = find_symbol_value(Q<"write-region-annotation-buffers">); consp(bl); bl = XCDR(bl)) {
      if (nilp(funcall_lisp(Q<"buffer-live-p">, {XCAR(bl)}))) continue;
      funcall_lisp(Q<"set-buffer">, {XCAR(bl)});
      Value f = find_symbol_value(Q<"write-region-post-annotation-function">);
      if (!nilp(f) && f != Qunbound && !nilp(funcall_lisp(Q<"functionp">, {f}))) funcall_lisp(f, {});
    }
    unbind_to(count);
    if (file_locked) funcall_lisp(Q<"unlock-file">, {lockname});
    if (have_mtime) {
      BufferObj* b = current_buffer();
      b->visited_modtime_sec = el::platform::mtime(st).tv_sec;
      b->visited_modtime_nsec = el::platform::mtime(st).tv_nsec;
      b->visited_modtime_size = st.st_size;
    }
    if (!ok) file_error("Write error", filename, save_errno);
    if (visiting) {
      BufferObj* b = current_buffer();
      b->save_modiff = b->modiff;
      b->modified = false;
      funcall_lisp(Q<"set">, {Q<"buffer-saved-size">, make_fixnum(int64_t(b->text.size()))});
      funcall_lisp(Q<"set">, {Q<"buffer-file-name">, visit_file});
    } else if (quietly) {
      return Qnil;
    }
    if (!auto_saving && nilp(find_symbol_value(Q<"noninteractive">)))
      funcall_lisp(Q<"message">, {make_string_auto(seek ? "Updated %s" : !nilp(append) ? "Added to %s" : "Wrote %s"), visit_file});
    return Qnil;
  });
}

}  // namespace el
