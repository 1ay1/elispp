// io/filenames.cpp — file name syntax (fileio.c, Unix semantics) and
// file-name-handler dispatch.
//
// Every file primitive that fileio.c/dired.c/filelock.c route through
// `find-file-name-handler' is wrapped here after all primitives exist: if a
// handler in `file-name-handler-alist' claims the file name, the handler is
// called with (OPERATION ARGS...) instead of the primitive. That is what
// makes tramp, jka-compr, epa-file and `/:' quoting work.
#include <pwd.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"
#include "editor/buffer.hpp"

namespace el {

static std::string bytes(Value s) { return std::string(xstring(s)->sv()); }
std::string expand_file_name_emacs(std::string nm, std::string dir, bool dir_given);

[[noreturn]] static void bad_file_name(Value s) { wrong_type(Q<"filenamep">, s); }
void check_string_null_bytes(Value s) {
  if (!stringp(s)) wrong_type(Qstringp, s);
  std::string_view v = xstring(s)->sv();
  if (v.find('\0') != std::string_view::npos) bad_file_name(s);
}

static std::string cwd_dir() {
  char buf[4096];
  if (!getcwd(buf, sizeof buf)) return "/";
  std::string d = buf;
  if (!d.ends_with("/")) d += '/';
  return d;
}

// The home directory of the current user ($HOME, else the password entry).
static std::string get_homedir() {
  Value hv = funcall_lisp(Q<"getenv-internal">, {make_string_auto("HOME")});
  std::string h = stringp(hv) ? bytes(hv) : "";
  if (h.empty()) {
    if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_dir) h = pw->pw_dir;
    else h = "/";
  }
  // A relative $HOME is relative to the directory Emacs started in.
  if (h[0] != '/') {
    static const std::string wd = cwd_dir();
    h = expand_file_name_emacs(h, wd, true);
  }
  return h;
}

// Home of the user named by NAME up to the first slash, if any.
static bool user_homedir(std::string_view name, std::string* out) {
  std::string user(name.substr(0, name.find('/')));
  struct passwd* pw = getpwnam(user.c_str());
  if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') return false;
  *out = pw->pw_dir;
  return true;
}

static bool absolute_no_tilde(std::string_view s) { return !s.empty() && s[0] == '/'; }

bool file_name_absolute_p(std::string_view s) {
  if (absolute_no_tilde(s)) return true;
  if (s.empty() || s[0] != '~') return false;
  if (s.size() == 1 || s[1] == '/') return true;
  std::string h;
  return user_homedir(s.substr(1), &h);
}

static std::string as_directory(std::string_view d) {
  if (d.empty()) return "./";
  std::string r(d);
  if (r.back() != '/') r += '/';
  return r;
}

std::string expand_file_name_emacs(std::string nm, std::string dir, bool dir_given);

// fileio.c expand-file-name (Unix), without handlers. DIR empty means the
// current buffer's default-directory.
std::string expand_file_name_emacs(std::string nm, std::string dir, bool dir_given) {
  if (dir_given && dir.empty()) dir_given = false;
  if (!dir_given) {
    Value dd = find_symbol_value(Q<"default-directory">);
    if (stringp(dd)) {
      dir = bytes(dd);
      if (!absolute_no_tilde(dir)) {
        Value inv = find_symbol_value(Q<"invocation-directory">);
        std::string absdir = stringp(inv) && absolute_no_tilde(xstring(inv)->sv()) ? bytes(inv) : "/";
        dir = expand_file_name_emacs(dir, absdir, true);
      }
    } else {
      dir = "/";
    }
  }
  if (dir.empty()) dir = "/";
  if (!absolute_no_tilde(dir) && dir != nm) dir = expand_file_name_emacs(dir, "", false);

  // Already canonical absolute names are returned as they are.
  if (absolute_no_tilde(nm)) {
    bool lose = false;
    for (size_t p = 0; p < nm.size() && !lose; ++p) {
      if (nm[p] != '/') continue;
      char c1 = p + 1 < nm.size() ? nm[p + 1] : 0, c2 = p + 2 < nm.size() ? nm[p + 2] : 0,
           c3 = p + 3 < nm.size() ? nm[p + 3] : 0;
      if (c1 == '.' && (c2 == '/' || c2 == 0 || (c2 == '.' && (c3 == '/' || c3 == 0)))) lose = true;
      else if (c1 == '/' && (p != 0 || c2 == '/')) lose = true;
    }
    if (!lose) return nm;
  }

  std::string newdir;
  bool have_newdir = false;
  size_t start = 0;
  if (!nm.empty() && nm[0] == '~') {
    if (nm.size() == 1 || nm[1] == '/') {
      newdir = get_homedir();
      have_newdir = true;
      start = 1;
    } else if (user_homedir(std::string_view(nm).substr(1), &newdir)) {
      have_newdir = true;
      start = nm.find('/', 1);
      if (start == std::string::npos) start = nm.size();
    }
  }
  std::string rest = nm.substr(start);
  if (!(!rest.empty() && rest[0] == '/') && !have_newdir) {
    newdir = dir;
    have_newdir = true;
  }
  std::string target;
  if (have_newdir) {
    size_t length = newdir.size();
    while (length > 1 && newdir[length - 1] == '/' && !(length == 2 && newdir[0] == '/')) --length;
    newdir.resize(length);
    if (rest.empty() || rest[0] == '/') target = newdir;
    else target = as_directory(newdir);
  }
  target += rest;

  // Canonicalize: remove `//', `/.' and `/foo/..'.
  std::string o;
  size_t p = 0, n = target.size();
  auto at = [&](size_t i) { return i < n ? target[i] : '\0'; };
  while (p < n) {
    if (target[p] != '/') {
      o += target[p++];
    } else if (at(p + 1) == '.' && (at(p + 2) == '/' || at(p + 2) == 0)) {
      if (o.empty() && at(p + 2) == 0) o += '/';
      p += 2;
    } else if (at(p + 1) == '.' && at(p + 2) == '.' && !o.empty() && (at(p + 3) == '/' || at(p + 3) == 0)) {
      while (!o.empty()) {
        char c = o.back();
        o.pop_back();
        if (c == '/') break;
      }
      // Keep the initial slash only if this is the whole name.
      if (o.empty() && at(p + 3) == 0) o += '/';
      p += 3;
    } else if (at(p + 1) == '/' && (p != 0 || at(p + 2) == '/')) {
      ++p;   // collapse multiple slashes, except a leading "//"
    } else {
      o += target[p++];
    }
  }
  return o;
}

static std::string directory_file_name(std::string s) {
  // Leave "/" and "//" alone; "///" and longer all-slash names become "/".
  size_t len = s.size();
  if (!(len == 2 && s[0] == '/'))
    while (len > 1 && s[len - 1] == '/') --len;
  s.resize(len);
  return s;
}

// ------------------------------------------------------------ handlers
Value find_file_name_handler(Value filename, Value operation) {
  if (!stringp(filename)) wrong_type(Qstringp, filename);
  Value alist = find_symbol_value(Q<"file-name-handler-alist">);
  if (!consp(alist)) return Qnil;
  Value inhibited = find_symbol_value(Q<"inhibit-file-name-operation">) == operation
                        ? find_symbol_value(Q<"inhibit-file-name-handlers">)
                        : Qnil;
  Value result = Qnil;
  int64_t pos = -1;
  for (Value chain = alist; consp(chain); chain = XCDR(chain)) {
    Value elt = XCAR(chain);
    if (!consp(elt) || !stringp(XCAR(elt))) continue;
    Value handler = XCDR(elt);
    Value operations = symbolp(handler) ? get(handler, Q<"operations">) : Qnil;
    if (!nilp(operations) && nilp(memq_value(operation, operations))) continue;
    Value m = funcall_lisp(Q<"string-match">, {XCAR(elt), filename, Qnil, Qt});
    if (!fixnump(m) || xfixnum(m) <= pos) continue;
    if (nilp(memq_value(handler, inhibited))) {
      result = handler;
      pos = xfixnum(m);
    }
  }
  return result;
}

static Value expand_lisp(Value name, Value dir) { return funcall_lisp(Q<"expand-file-name">, {name, dir}); }

// Operations and the argument positions whose file names select a handler.
// kind: 0 = check the argument as given, 1 = check its expansion (and pass
// the expansion to the handler, like fileio.c's `absname').
struct HandledOp {
  const char* name;
  int arg1, arg2;
  int kind;
};
static constexpr HandledOp handled_ops[] = {
    {"file-name-directory", 0, -1, 0},       {"file-name-nondirectory", 0, -1, 0},
    {"unhandled-file-name-directory", 0, -1, 0}, {"file-name-as-directory", 0, -1, 0},
    {"directory-file-name", 0, -1, 0},       {"substitute-in-file-name", 0, -1, 0},
    {"file-name-case-insensitive-p", 0, -1, 1},
    {"copy-file", 0, 1, 1},                  {"make-directory-internal", 0, -1, 1},
    {"delete-directory-internal", 0, -1, 1}, {"delete-file-internal", 0, -1, 1},
    {"rename-file", 0, 1, 1},                {"add-name-to-file", 0, 1, 1},
    {"make-symbolic-link", 1, -1, 1},         {"file-exists-p", 0, -1, 1},
    {"file-executable-p", 0, -1, 1},         {"file-readable-p", 0, -1, 1},
    {"file-writable-p", 0, -1, 1},           {"access-file", 0, -1, 1},
    {"file-symlink-p", 0, -1, 1},            {"file-directory-p", 0, -1, 1},
    {"file-accessible-directory-p", 0, -1, 1}, {"file-regular-p", 0, -1, 1},
    {"file-selinux-context", 0, -1, 1},      {"set-file-selinux-context", 0, -1, 1},
    {"file-acl", 0, -1, 1},                  {"set-file-acl", 0, -1, 1},
    {"file-modes", 0, -1, 1},                {"set-file-modes", 0, -1, 1},
    {"set-file-times", 0, -1, 1},            {"file-newer-than-file-p", 0, 1, 1},
    {"file-system-info", 0, -1, 1},          {"insert-file-contents", 0, -1, 1},
    {"write-region", 2, -1, 1},              {"file-attributes", 0, -1, 1},
    {"directory-files", 0, -1, 1},           {"directory-files-and-attributes", 0, -1, 1},
    {"file-name-all-completions", 1, -1, 1}, {"file-name-completion", 1, -1, 1},
    {"lock-file", 0, -1, 1},                 {"unlock-file", 0, -1, 1},
    {"file-locked-p", 0, -1, 1},
};
static constexpr size_t NOPS = sizeof handled_ops / sizeof handled_ops[0];
static SubrFn original_fn[NOPS];
static Value op_symbol[NOPS];

static constexpr size_t find_op(std::string_view name) {
  for (size_t i = 0; i < NOPS; ++i)
    if (std::string_view(handled_ops[i].name) == name) return i;
  return NOPS;
}
static constexpr size_t WRITE_REGION_OP = find_op("write-region");
static constexpr size_t RENAME_FILE_OP = find_op("rename-file");
static constexpr bool CP_TARGET_OP(size_t i) {
  return i == find_op("copy-file") || i == RENAME_FILE_OP || i == find_op("add-name-to-file");
}

// fileio.c write_region: after a handler did the work of a visiting write,
// the buffer is unmodified and visits VISIT (or FILENAME).
// CALL = (write-region START END FILENAME APPEND VISIT LOCKNAME MUSTBENEW).
static Value write_region_via_handler(Value handler, GcVec& call) {
  auto arg = [&](size_t i) { return i < call.size() ? call[i] : Qnil; };
  Value visit = arg(5);
  bool visiting = visit == Qt || stringp(visit);
  BufferObj* b = current_buffer();
  if (b->base && visiting) error("Cannot do file visiting in an indirect buffer");
  Value visit_file = stringp(visit) ? expand_lisp(visit, Qnil) : arg(3);
  GcRoot keep(visit_file);
  Value val = funcall(handler, call.data(), int64_t(call.size()));
  if (visiting) {
    current_buffer()->save_modiff = current_buffer()->modiff;
    current_buffer()->modified = false;
    funcall_lisp(Q<"set">, {Q<"buffer-file-name">, visit_file});
  }
  return val;
}

template <size_t I>
static Value dispatch(Value* args, int64_t n) {
  const HandledOp& op = handled_ops[I];
  if (op.kind == 1)
    for (int which : {op.arg1, op.arg2})
      if (which >= 0 && which < n && stringp(args[which]) &&
          xstring(args[which])->sv().find('\0') != std::string_view::npos)
        bad_file_name(args[which]);
  Value alist = find_symbol_value(Q<"file-name-handler-alist">);
  if (consp(alist)) {
    GcVec call;
    call.assign(args, args + n);
    if (op.kind == 1)
      for (int which : {op.arg1, op.arg2})
        if (which >= 0 && which < n && stringp(call[size_t(which)]))
          call[size_t(which)] = expand_lisp(call[size_t(which)], Qnil);
    // fileio.c expand_cp_target: a directory-name NEWNAME means
    // NEWNAME/(file-name-nondirectory FILE) (rename-file uses the
    // directory-file-name of FILE first).
    if constexpr (CP_TARGET_OP(I)) {
      if (n > 1 && stringp(call[0]) && stringp(call[1]) &&
          !nilp(funcall_lisp(Q<"directory-name-p">, {args[1]}))) {
        Value src = call[0];
        if constexpr (I == RENAME_FILE_OP) src = funcall_lisp(Q<"directory-file-name">, {src});
        call[1] = expand_lisp(funcall_lisp(Q<"file-name-nondirectory">, {src}), call[1]);
      }
    }
    for (int which : {op.arg1, op.arg2}) {
      if (which < 0 || which >= n || !stringp(call[size_t(which)])) continue;
      Value handler = find_file_name_handler(call[size_t(which)], op_symbol[I]);
      if (nilp(handler)) continue;
      call.insert(call.begin(), op_symbol[I]);
      if constexpr (I == WRITE_REGION_OP) return write_region_via_handler(handler, call);
      return funcall(handler, call.data(), int64_t(call.size()));
    }
    // fileio.c write_region: if FILENAME has no handler, VISIT may have one.
    if constexpr (I == WRITE_REGION_OP) {
      if (n > 4 && stringp(args[4])) {
        Value handler = find_file_name_handler(args[4], op_symbol[I]);
        if (!nilp(handler)) {
          call.insert(call.begin(), op_symbol[I]);
          return write_region_via_handler(handler, call);
        }
      }
    }
  }
  return original_fn[I](args, n);
}

template <size_t... I>
static void install(std::index_sequence<I...>) {
  ((void)([] {
     Value sym = intern(handled_ops[I].name);
     op_symbol[I] = sym;
     Value f = xsymbol(sym)->function;
     if (!pvecp(f, PVec::Subr)) return;
     Subr* s = reinterpret_cast<Subr*>(xvec(f));
     original_fn[I] = s->fn;
     s->fn = &dispatch<I>;
   }()),
   ...);
}

// Handler check for expand-file-name: on NAME, then on the default directory.
static Value expand_file_name_f(Value name, Value dflt) {
  check_string_null_bytes(name);
  bool have_alist = consp(find_symbol_value(Q<"file-name-handler-alist">));
  if (have_alist) {
    Value h = find_file_name_handler(name, Q<"expand-file-name">);
    if (!nilp(h)) {
      Value r = funcall_lisp(h, {Q<"expand-file-name">, name, dflt});
      if (stringp(r)) return r;
      error("Invalid handler in `file-name-handler-alist'");
    }
  }
  std::string dir;
  bool given = false;
  if (!nilp(dflt)) {
    if (!stringp(dflt)) {
      dflt = Qnil;
    } else {
      check_string_null_bytes(dflt);
      dir = bytes(dflt);
      given = true;
    }
  }
  if (have_alist) {
    Value dv = given ? dflt : find_symbol_value(Q<"default-directory">);
    if (stringp(dv)) {
      Value h = find_file_name_handler(dv, Q<"expand-file-name">);
      if (!nilp(h)) {
        Value r = funcall_lisp(h, {Q<"expand-file-name">, name, dv});
        if (stringp(r)) return r;
        error("Invalid handler in `file-name-handler-alist'");
      }
    }
    // fileio.c: a relative DEFAULT-DIRECTORY is expanded first; that may
    // produce a remote name (the buffer's default-directory is remote), so
    // the handlers get one last chance.
    if (given && !(dflt == name) && !dir.empty() && dir[0] != '/') {
      Value ed = expand_file_name_f(dflt, Qnil);
      GcRoot keep(ed);
      Value h = find_file_name_handler(ed, Q<"expand-file-name">);
      if (!nilp(h)) {
        Value r = funcall_lisp(h, {Q<"expand-file-name">, name, ed});
        if (stringp(r)) return r;
        error("Invalid handler in `file-name-handler-alist'");
      }
    }
  }
  String* ns = xstring(name);
  if (!given) {
    Value dd = find_symbol_value(Q<"default-directory">);
    if (stringp(dd)) check_string_null_bytes(dd);
  }
  bool mb = ns->multibyte();
  if (given && xstring(dflt)->multibyte()) mb = true;
  std::string out = expand_file_name_emacs(bytes(name), dir, given);
  Value result = make_string(out, mb && !valid_multibyte(out) ? false : mb);
  if (have_alist && !(bytes(name) == out)) {
    // "/foo/../user@host:/bar" may only now be a remote name.
    Value h = find_file_name_handler(result, Q<"expand-file-name">);
    if (!nilp(h)) {
      Value r = funcall_lisp(h, {Q<"expand-file-name">, result, dflt});
      if (stringp(r)) return r;
      error("Invalid handler in `file-name-handler-alist'");
    }
  }
  return result;
}

EL_INIT_PRIO(init_filenames, 990) {
  for (size_t i = 0; i < NOPS; ++i) staticpro(&op_symbol[i]);
  DEFUN("find-file-name-handler", (Value f, Value op) -> Value { return find_file_name_handler(f, op); });
  DEFUN("expand-file-name", (Value name, Opt<Value> dir) -> Value {
    return expand_file_name_f(name, dir.value_or(Qnil));
  });
  DEFUN("file-name-absolute-p", (Str f) -> bool { return file_name_absolute_p(xstring(f.value())->sv()); });
  DEFUN("directory-file-name", (Str f) -> Value {
    String* s = xstring(f.value());
    return make_string(directory_file_name(std::string(s->sv())), s->multibyte());
  });
  DEFUN("file-name-concat", (Value dir, Rest comps) -> Value {
    // Same multibyteness for all, else unibyte parts become multibyte
    // (raw bytes stay raw bytes).
    GcVec parts;
    bool any_mb = false;
    auto take = [&](Value c) {
      if (nilp(c)) return;
      if (!stringp(c)) wrong_type(Qstringp, c);
      if (xstring(c)->size == 0) return;
      parts.push_back(c);
      if (xstring(c)->multibyte()) any_mb = true;
    };
    take(dir);
    for (Value c : comps) take(c);
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
      String* s = xstring(parts[i]);
      if (any_mb && !s->multibyte()) append_as_multibyte(out, parts[i]);
      else out.append(s->sv());
      if (i + 1 < parts.size() && !out.ends_with("/")) out += '/';
    }
    return make_string(out, any_mb);
  });
  install(std::make_index_sequence<NOPS>{});
}

}  // namespace el
