// io/load.cpp — load/require, the read-eval loop, files, process environment.
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include "core/parallel.hpp"
#include "core/platform.hpp"
#include "compiler/compiler.hpp"
#include "gc/heap.hpp"
#include "io/print.hpp"
#include "io/reader.hpp"
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
#include "prims/defun.hpp"
#include "dump/dump.hpp"
#include "prims/strings.hpp"

namespace el {

void flush_output();

// ------------------------------------------------------------ files
// The file's bytes as stored (insert-file-contents: decompression is
// jka-compr's business).
// The first N bytes of a file, read in pieces side by side: how many there were, up to where one fell short.
// *PLAIN: whether they are plain_text (each part looked at as it comes, while the processor has it at hand).
static size_t read_pieces(int fd, char* p, size_t n, bool* plain) {
  const size_t pieces = pieces_of(n, 4 << 20), step = n / pieces + 1;
  std::vector<size_t> got(pieces, 0);
  std::atomic<bool> odd = false;
  at_once(pieces, [&](size_t k) {
    const size_t from = std::min(n, step * k), most = std::min(n, from + step) - from;
    bool fine = true;
    while (got[k] < most) {
      char* const to = p + from + got[k];
      const ssize_t r = pread(fd, to, std::min<size_t>(most - got[k], 1 << 19), off_t(from + got[k]));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break;
      fine = fine && plain_text({to, size_t(r)});
      got[k] += size_t(r);
    }
    if (!fine) odd = true;
  });
  *plain = !odd;
  size_t have = 0;
  for (size_t k = 0; k < pieces; ++k) {
    have += got[k];
    if (have < std::min(n, step * (k + 1))) break;
  }
  return have;
}

// *PLAIN, when asked for: whether it is known to be plain_text (looked for in a big one only).
bool read_file_raw(const std::string& path, std::string* out, bool* plain) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  // As much room as the file says it needs, so a large one is in memory once,
  // not three times; then on to its end, for one that grows or says 0 (/proc).
  struct stat st;
  size_t room = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? size_t(st.st_size) + 1 : 65536, have = 0;
  bool more = true, fine = false;
  size_t seen = 0;   // how much of it FINE is said of
  out->clear();
  if (room > 65536) out->reserve(room + room / 16 + 256);   // (ASCII, it becomes the buffer's text as it is: with room to type in)
  while (more) {
    out->resize_and_overwrite(room, [&](char* p, size_t n) {   // (not filled with zeros first)
      if (have == 0 && n > (8 << 20)) seen = have = size_t(std::max<off_t>(0, lseek(fd, off_t(read_pieces(fd, p, n - 1, &fine)), SEEK_SET)));
      while (have < n) {
        const ssize_t r = read(fd, p + have, n - have);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { more = false; break; }
        have += size_t(r);
      }
      return have;
    });
    room = have + std::max<size_t>(65536, have / 2);
  }
  close(fd);
  if (plain) *plain = fine && seen == have;
  return true;
}

// Its bytes BEG to END (as many as there are): only those are read, however
// large the file is.
bool read_file_part(const std::string& path, int64_t beg, int64_t end, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  beg = std::max<int64_t>(beg, 0);
  if (beg > 0 && !in.seekg(beg)) return true;
  char buf[65536];
  for (int64_t left = end - beg; left > 0;) {
    in.read(buf, std::streamsize(std::min<int64_t>(left, int64_t(sizeof buf))));
    if (in.gcount() <= 0) break;
    out->append(buf, size_t(in.gcount()));
    left -= in.gcount();
  }
  return true;
}

// For `load': lread.c reads .gz files through zlib.
bool read_file(const std::string& path, std::string* out) {
  if (path.ends_with(".gz")) {
    gzFile f = gzopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    int n;
    while ((n = gzread(f, buf, sizeof buf)) > 0) out->append(buf, size_t(n));
    gzclose(f);
    return true;
  }
  return read_file_raw(path, out, nullptr);
}

static bool file_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
}
static bool dir_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string str(Value s) { return std::string(xstring(s)->sv()); }

static std::string cwd() {
  char buf[4096];
  if (!getcwd(buf, sizeof buf)) return "/";
  return std::string(buf) + "/";
}

// sysdep.c init_system_name: the node name, as uname/gethostname reports it.
static std::string host_name() {
  char buf[256] = {};
  if (gethostname(buf, sizeof buf - 1) != 0 || !*buf) return "localhost";
  return buf;
}

std::string expand_file_name_emacs(std::string nm, std::string dir, bool dir_given);   // io/filenames.cpp

// expand-file-name without handlers; DIR "" means default-directory.
std::string expand_file_name(std::string name, std::string dir) {
  if (dir.empty()) return expand_file_name_emacs(std::move(name), "", false);
  return expand_file_name_emacs(std::move(name), std::move(dir), true);
}

// Locate FILE along load-path trying SUFFIXES; returns "" if not found.
static std::string locate(const std::string& file, bool nosuffix, bool must_suffix) {
  std::vector<std::string> sufs;
  if (!nosuffix) {
    // Like Emacs with load-prefer-newer nil: compiled first, then source.
    // ELISPP_PREFER_SOURCE=1 loads sources even when .elc exists.
    static const bool prefer_source = std::getenv("ELISPP_PREFER_SOURCE") != nullptr;
    if (prefer_source) sufs = {".el", ".el.gz", ".elc"};
    else sufs = {".elc", ".el", ".el.gz"};
    if (file.ends_with(".el") || file.ends_with(".elc") || file.ends_with(".gz")) sufs.insert(sufs.begin(), "");
    else if (!must_suffix) sufs.push_back("");
  } else sufs = {""};
  std::vector<std::string> dirs;
  // only absolute names skip load-path; GNU expands "./data/x" against each
  // load-path directory (nerd-icons loads its data files that way)
  if (file.starts_with("/") || file.starts_with("~")) dirs = {""};
  else {
    for (Value l = find_symbol_value(Qload_path); consp(l); l = XCDR(l))
      if (stringp(XCAR(l))) dirs.push_back(str(XCAR(l)));
      else if (nilp(XCAR(l))) dirs.push_back(cwd());
  }
  for (auto& d : dirs) {
    std::string base = d.empty() ? expand_file_name(file, "") : expand_file_name(file, d);
    for (auto& s : sufs) {
      std::string p = base + s;
      if (file_exists(p)) return p;
    }
  }
  return "";
}

// ------------------------------------------------------------ read-eval loop
static Value eager_eval(Value form, Value lexical, int depth) {
  Value expander = xsymbol(Q<"internal-macroexpand-for-load">)->function;
  if (!nilp(expander) && depth < 100) {
    Value one = funcall_lisp(Q<"internal-macroexpand-for-load">, {form, Qnil});
    GcRoot keep(one);
    if (consp(one) && XCAR(one) == Q<"progn">) {
      Value val = Qnil;
      for (Value l = XCDR(one); consp(l); l = XCDR(l)) val = eager_eval(XCAR(l), lexical, depth + 1);
      return val;
    }
    Value full = funcall_lisp(Q<"internal-macroexpand-for-load">, {one, Qt});
    GcRoot keep2(full);
    return eval_form(full, lexical);
  }
  // No macroexp yet: split top-level progn after expanding the head.
  Value ex = macroexpand(form, Qnil);
  GcRoot keep(ex);
  if (consp(ex) && XCAR(ex) == Q<"progn"> && depth < 100) {
    Value val = Qnil;
    for (Value l = XCDR(ex); consp(l); l = XCDR(l)) val = eager_eval(XCAR(l), lexical, depth + 1);
    return val;
  }
  return eval_form(ex, lexical);
}

void eval_text(std::string_view text, Value filename, bool lexical_default) {
  bool na;
  std::string mb = bytes_to_multibyte(text, &na);
  Reader r(mb, true);
  bool lexical = r.lexical_cookie() || lexical_default;
  size_t depth = specpdl.size();
  specbind(Qlexical_binding, boolv(lexical));
  {
    // lread.c readevalloop: top-level defvars macroexp records stay local.
    Value dv = find_symbol_value(Q<"macroexp--dynvars">);
    if (dv != Qunbound) specbind(Q<"macroexp--dynvars">, dv);
  }
  extern Value Vtoplevel_specials;
  Value saved_specials = Vtoplevel_specials;
  Vtoplevel_specials = Qnil;
  try {
    static const bool timing = [] { const char* e = std::getenv("ELISPP_TRACE_LOAD"); return e && e[0] == 't'; }();
    double t_read = 0, t_eval = 0;
    using clk = std::chrono::steady_clock;
    Value form;
    for (;;) {
      auto a = clk::now();
      bool more = r.next(&form);
      auto b = clk::now();
      t_read += std::chrono::duration<double>(b - a).count();
      if (!more) break;
      GcRoot keep(form);
      Value lex = find_symbol_value(Qlexical_binding);
      eager_eval(form, nilp(lex) ? Qnil : Qt, 0);
      t_eval += std::chrono::duration<double>(clk::now() - b).count();
    }
    if (timing) fprintf(stderr, "[read] %8.2f ms read %8.2f ms eval  %s\n", t_read * 1e3, t_eval * 1e3,
                        stringp(filename) ? std::string(xstring(filename)->sv()).c_str() : "?");
  } catch (...) {
    Vtoplevel_specials = saved_specials;
    unbind_to(depth);
    throw;
  }
  Vtoplevel_specials = saved_specials;
  unbind_to(depth);
}

// lread.c build_load_history: add CURRENT-LOAD-LIST to `load-history' for
// FILENAME (replacing an old entry if ENTIRE, else merging into it).
static void build_load_history(Value filename, bool entire) {
  Value hist = default_value(Qload_history);
  GcRoot k(hist);
  Value cll = find_symbol_value(Qcurrent_load_list);
  bool foundit = false;
  Value prev = Qnil;
  for (Value tail = hist; consp(tail); tail = XCDR(tail)) {
    Value tem = XCAR(tail);
    if (equal(filename, car(tem))) {
      foundit = true;
      if (entire) {
        if (nilp(prev)) hist = XCDR(tail);
        else xcons(prev)->cdr = XCDR(tail);
        continue;
      }
      for (Value t2 = cll; consp(t2); t2 = XCDR(t2)) {
        Value newelt = XCAR(t2);
        if (nilp(funcall_lisp(Q<"member">, {newelt, XCAR(tail)})))
          xcons(tail)->car = cons(car(XCAR(tail)), cons(newelt, cdr(XCAR(tail))));
      }
    }
    prev = tail;
  }
  if (entire || !foundit) hist = cons(nreverse_list(cll), hist);
  set_default(Qload_history, hist);
}

// lread.c readevalloop over buffer BUF from START to END (nil: point to the
// accessible end), with SOURCENAME recorded in load-history.
static void readevalloop_buffer(Value buf, Value sourcename, bool printflag, Value readfun, Value start, Value end) {
  auto call = [](Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); };
  size_t count = specpdl.size();
  BufferObj* b = native_of<BufferObj>(buf);
  Value macroexpand = Q<"internal-macroexpand-for-load">;
  if (nilp(xsymbol(macroexpand)->function)) macroexpand = Qnil;
  specbind(Qcurrent_load_list, Qnil);
  {
    // lread.c readevalloop: top-level defvars macroexp records stay local.
    Value dv = find_symbol_value(Q<"macroexp--dynvars">);
    if (dv != Qunbound) specbind(Q<"macroexp--dynvars">, dv);
  }
  Value lex = find_symbol_value(Qlexical_binding);
  bool lexical = !(nilp(lex) || lex == Qunbound);
  extern Value Vtoplevel_specials;
  Value saved_specials = Vtoplevel_specials;
  Vtoplevel_specials = Qnil;
  if (!nilp(sourcename) && !nilp(call(Q<"file-name-absolute-p">, {sourcename})))
    sourcename = call(Q<"expand-file-name">, {sourcename, Qnil});
  GcRoot ks(sourcename), kst(start), ke(end), kb(buf);
  set_internal(Qcurrent_load_list, list1(sourcename));   // loadhist_initialize
  bool whole_buffer = false, first = true;
  try {
    for (;;) {
      if (!b->live) error("Reading from killed buffer");
      Value val;
      bool stop = false;
      {
        // With START, read in BUF between START and END with point, ZV and
        // the current buffer restored afterwards; without it the buffer
        // itself is the stream and its point advances (lread.c).
        Value saved = current_buffer_value();
        Value opt = Qnil, oend = Qnil;
        GcRoot kv(saved), k1(opt), k3(oend);
        if (!nilp(start)) {
          call(Q<"set-buffer">, {buf});
          opt = call(Q<"point-marker">, {});
          oend = call(Q<"point-max-marker">, {});
        }
        auto restore = [&] {
          if (!nilp(start) && b->live) {
            call(Q<"narrow-to-region">, {call(Q<"point-min">, {}), oend});
            call(Q<"goto-char">, {opt});
          }
          if (native_of<BufferObj>(saved)->live) call(Q<"set-buffer">, {saved});
        };
        try {
          if (!nilp(start)) {
            call(Q<"goto-char">, {start});
            if (!nilp(end)) call(Q<"narrow-to-region">, {call(Q<"point-min">, {}), end});
            if (fixnump(end)) end = call(Q<"point-max-marker">, {});
          }
          if (first) whole_buffer = b->pt == 1 && b->zv == b->z();
          // lread.c: skip whitespace and ;-comments to detect the end.
          {
            int64_t p = b->pt;
            while (p < b->zv) {
              char32_t ch = b->text[size_t(p - 1)];
              if (ch == U';') {
                while (p < b->zv && b->text[size_t(p - 1)] != U'\n') ++p;
              } else if (ch == U' ' || ch == U'\t' || ch == U'\n' || ch == U'\f' || ch == U'\r' || ch == 0xA0) {
                ++p;
              } else {
                break;
              }
            }
            b->pt = p;
            stop = b->pt >= b->zv;
          }
          if (!stop) {
            if (!nilp(readfun)) {
              val = call(readfun, {buf});
              if (b->pt == b->zv) stop = false;
            } else {
              Value lrf = find_symbol_value(Q<"load-read-function">);
              val = (!nilp(lrf) && lrf != Qunbound && lrf != Q<"read">) ? call(lrf, {buf}) : call(Q<"read">, {buf});
            }
            if (!nilp(start)) start = call(Q<"point-marker">, {});
          }
        } catch (...) { restore(); throw; }
        restore();
      }
      if (stop) break;
      GcRoot kv(val);
      Value res;
      if (!nilp(macroexpand)) {
        res = eager_eval(val, lexical ? Qt : Qnil, 0);
      } else {
        res = eval_form(val, lexical ? Qt : Qnil);
      }
      if (printflag) {
        set_internal(Q<"values">, cons(res, find_symbol_value(Q<"values">)));
        if (find_symbol_value(Qstandard_output) == Qt) call(Q<"prin1">, {res});
        else call(Q<"print">, {res});
      }
      first = false;
    }
  } catch (...) {
    Vtoplevel_specials = saved_specials;
    unbind_to(count);
    throw;
  }
  Vtoplevel_specials = saved_specials;
  build_load_history(sourcename, whole_buffer);
  unbind_to(count);
}

static Value load_file(Value file, bool noerror, bool nomessage, bool nosuffix, bool must_suffix) {
  extern int expansion_load_block;
  if (expansion_load_block > 0) xsignal1(Q<"elispp--load-blocked">, file);
  std::string path = locate(str(file), nosuffix, must_suffix);
  if (path.empty()) {
    if (noerror) return Qnil;
    xsignal3(Qfile_missing, make_string_auto("Cannot open load file"),
             make_string_auto("No such file or directory"), file);
  }
  if (path.ends_with(".elc") && std::getenv("ELISPP_PREFER_SOURCE")) {
    // Fall back to a sibling source file if present.
    std::string base = path.substr(0, path.size() - 1);
    if (file_exists(base)) path = base;
    else if (file_exists(base + ".gz")) path = base + ".gz";
  }
  std::string text;
  if (!read_file(path, &text)) {
    if (noerror) return Qnil;
    xsignal2(Qfile_error, make_string_auto("Opening input file"), make_string_auto(path));
  }
  pdump_note_file(path);
  Value pathv = make_string_auto(path);
  GcRoot keep(pathv);
  static const bool trace = std::getenv("ELISPP_TRACE_LOAD") != nullptr;
  if (trace) {
    Value parent = find_symbol_value(Qload_file_name);
    fprintf(stderr, "[load] %s (depth %lld) from %s\n", path.c_str(), (long long)lisp_eval_depth,
            stringp(parent) ? std::string(xstring(parent)->sv()).c_str() : "-");
    if (std::getenv("ELISPP_TRACE_LOAD")[0] == '2') {
      extern Value function_owner(Value);
      size_t n = backtrace_depth();
      for (size_t i = n > 12 ? n - 12 : 0; i < n; ++i) {
        Value o = function_owner(bt_base[i].fn);
        std::string args;
        for (int64_t k = 0; k < bt_base[i].nargs && k < 3; ++k) {
          std::string a;
          print_object(a, bt_base[i].args[k], true);
          args += " " + a.substr(0, 60);
        }
        fprintf(stderr, "    %s%s\n", nilp(o) ? "<lambda>" : std::string(symbol_name(o)).c_str(), args.c_str());
      }
    }
  }
  std::string hist = path;
  if (hist.ends_with(".gz")) hist.resize(hist.size() - 3);
  Value histv = make_string_auto(hist);
  GcRoot keep_hist(histv);
  // lread.c safe_to_load_version: a file starting with ";ELC" is compiled
  // whatever its suffix.
  bool compiled = path.ends_with(".elc") || path.ends_with(".elc.gz") || text.starts_with(";ELC");
  bool force_msgs = !nilp(find_symbol_value(Q<"force-load-messages">));
  bool batch = !nilp(find_symbol_value(Q<"noninteractive">));
  // lread.c: collect deprecated unescaped character literals while reading
  // and warn once the file is loaded (load_warn_unescaped_character_literals),
  // whichever way it is loaded.
  size_t warn_depth = specpdl.size();
  specbind(Q<"lread--unescaped-character-literals">, Qnil);
  auto warn_unescaped = [&] {
    Value fn = xsymbol(Q<"byte-run--unescaped-character-literals-warning">)->function;
    if (nilp(fn)) return;
    Value w = funcall_lisp(Q<"byte-run--unescaped-character-literals-warning">, {});
    if (!nilp(w)) funcall_lisp(Q<"message">, {make_string_auto("Loading `%s': %s"), file, w});
  };
  // lread.c: source files go through load-source-file-function
  // (load-with-code-conversion: decoding, lexical-binding default, messages)
  // once it is set; a compressed one needs jka-compr to read it.
  if (!compiled) {
    Value lsf = find_symbol_value(Q<"load-source-file-function">);
    bool can = !nilp(lsf) && lsf != Qunbound && !std::getenv("ELISPP_NATIVE_SOURCE_LOAD");
    if (can && path.ends_with(".gz"))
      can = !nilp(funcall_lisp(Q<"find-file-name-handler">, {pathv, Q<"insert-file-contents">}));
    if (can) {
      specbind(Qlexical_binding, Qnil);
      Value r;
      try {
        r = funcall_lisp(lsf, {pathv, histv, noerror ? Qt : Qnil, (!nomessage || force_msgs) ? Qnil : Qt});
      } catch (...) {
        try { warn_unescaped(); } catch (...) {}
        unbind_to(warn_depth);
        throw;
      }
      GcRoot keepr(r);
      warn_unescaped();
      unbind_to(warn_depth);
      return r;
    }
  }
  if (!nomessage || force_msgs)
    funcall_lisp(Q<"message">, {make_string_auto(compiled ? "Loading %s..." : "Loading %s (source)..."), file});
  size_t depth = specpdl.size();
  specbind(Qload_file_name, pathv);
  specbind(Qload_true_file_name, pathv);
  specbind(Qload_in_progress, Qt);
  // readevalloop: LOADHIST_ATTACH (sourcename) — the file is the list's last
  // element, which is how `macroexp-file-name' finds it.
  specbind(Qcurrent_load_list, list1(histv));
  specbind(Q<"standard-input">, Qt);
  // load-with-code-conversion: hack-read-symbol-shorthands-function computes
  // read-symbol-shorthands from the file's Local Variables; .elc files have
  // them expanded already (lread.c binds the variable to nil).
  {
    Value sh = Qnil;
    bool elc = path.ends_with(".elc");
    size_t lv = elc ? std::string::npos : text.rfind("Local Variables:");
    if (lv != std::string::npos && text.size() - lv < 3000 &&
        !nilp(find_symbol_value(Q<"hack-read-symbol-shorthands-function">))) {
      size_t k = text.find("read-symbol-shorthands:", lv);
      if (k != std::string::npos) {
        size_t start = k + std::strlen("read-symbol-shorthands:");
        Value src = make_string_auto(text.substr(start, std::min<size_t>(2000, text.size() - start)));
        GcRoot ks(src);
        try { sh = car(funcall_lisp(Q<"read-from-string">, {src})); } catch (LispSignal&) { sh = Qnil; }
      }
    }
    specbind(Q<"read-symbol-shorthands">, sh);
  }
  // (lread--unescaped-character-literals is bound above.)
  // ELISPP_TRACE_LOAD=t: per-file wall time (exclusive of nested loads).
  static const bool timing = trace && std::getenv("ELISPP_TRACE_LOAD")[0] == 't';
  static double nested = 0;
  auto t0 = std::chrono::steady_clock::now();
  double nested0 = nested;
  try {
    eval_text(text, pathv, false);
  } catch (...) {
    try { warn_unescaped(); } catch (...) {}
    unbind_to(warn_depth);
    throw;
  }
  if (timing) {
    double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    double self = total - (nested - nested0);
    nested = nested0 + total;
    fprintf(stderr, "[time] %8.2f ms self %8.2f ms total  %s\n", self * 1e3, total * 1e3, path.c_str());
  }
  warn_unescaped();
  // load-history: (FILE . ENTRIES), replacing an older entry for FILE.
  {
    Value cll = find_symbol_value(Qcurrent_load_list);
    Value entry = nreverse_list(cll);
    if (!consp(entry) || !equal(XCAR(entry), histv)) entry = cons(histv, entry);
    set_internal(Qcurrent_load_list, nreverse_list(entry));
    build_load_history(histv, true);
  }
  unbind_to(warn_depth);
  if (!nilp(xsymbol(Q<"do-after-load-evaluation">)->function))
    funcall_lisp(Q<"do-after-load-evaluation">, {make_string_auto(hist)});
  if (!batch && (!nomessage || force_msgs))
    funcall_lisp(Q<"message">, {make_string_auto(compiled ? "Loading %s...done" : "Loading %s (source)...done"), file});
  return Qt;
}

void load_file_for_autoload(Value file) {
  size_t depth = specpdl.size();
  load_file(file, false, true, false, false);
  unbind_to(depth);
}

// eval.c Vautoload_queue: while an autoload (or `require') loads a file,
// t or a list of what to undo if loading fails: symbols whose old
// definition is in function-history, and (0 . OLD-FEATURES) entries.
Value Vautoload_queue = Qnil;

// eval.c un_autoload: undo the definitions and provides in the queue.
static void un_autoload(Value oldqueue) {
  extern void function_cell_set(Value);   // runtime/obarray.cpp
  Value queue = Vautoload_queue;
  GcRoot kq(queue);
  Vautoload_queue = oldqueue;
  for (; consp(queue); queue = XCDR(queue)) {
    Value first = XCAR(queue);
    if (consp(first) && XCAR(first) == make_fixnum(0)) set_default(Qfeatures, XCDR(first));
    else {
      xsymbol(first)->function = car(cdr(get(first, Q<"function-history">)));
      function_cell_set(first);
    }
  }
}

// eval.c load_with_autoload_queue: loading on behalf of "call this
// function" (or require) is undone if it signals.
Value load_with_autoload_queue(Value file, bool noerror, bool nomessage, bool nosuffix, bool must_suffix) {
  Value oldqueue = Vautoload_queue;
  GcRoot ko(oldqueue);
  Vautoload_queue = Qt;
  size_t depth = specpdl.size();
  Value tem;
  try {
    tem = load_file(file, noerror, nomessage, nosuffix, must_suffix);
  } catch (...) {
    un_autoload(oldqueue);
    throw;
  }
  unbind_to(depth);
  // Once loading finishes, don't undo it.
  Vautoload_queue = oldqueue;
  return tem;
}

Value read_stdin_line() {
  std::string line;
  if (!std::getline(std::cin, line)) return Qnil;
  return make_string_auto(line);
}

[[noreturn]] void kill_emacs(int code) {
  flush_output();
  fflush(stderr);
  elispp::host().kill_emacs(code);   // may unwind instead of returning
  std::_Exit(code);
}


EL_INIT(init_load) {
  staticpro(&Vautoload_queue);
  put(Q<"elispp--load-blocked">, Qerror_conditions, list2(Q<"elispp--load-blocked">, Qerror));
  put(Q<"elispp--load-blocked">, Qerror_message, make_string_auto("Load during ahead-of-time macro expansion"));
  defvar_lisp("load-path", Qnil);
  defvar_lisp("load-file-name", Qnil);
  defvar_lisp("load-true-file-name", Qnil);
  defvar_lisp("load-in-progress", Qnil);
  defvar_lisp("load-suffixes", list2(make_string_auto(".elc"), make_string_auto(".el")));
  defvar_lisp("load-file-rep-suffixes", list2(make_string_auto(""), make_string_auto(".gz")));
  defvar_lisp("load-prefer-newer", Qnil);
  defvar_lisp("load-force-doc-strings", Qnil);
  defvar_lisp("load-dangerous-libraries", Qnil);
  defvar_lisp("load-convert-to-unibyte", Qnil);
  defvar_lisp("load-no-native", Qt);
  defvar_lisp("after-load-alist", Qnil);
  defvar_lisp("load-source-file-function", Qnil);
  // lread.c: every DEFVAR_BOOL is pushed onto byte-boolean-vars. The
  // optimizer consults it (a varref of a boolean var can't be replaced by
  // the value just stored), so this is GNU Emacs's list in its order.
  {
    static const char* const names[] = {
      "font-use-system-font", "use-default-font-for-symbols", "x-gtk-file-dialog-help-text",
      "x-gtk-show-hidden-files", "x-gtk-use-old-file-dialog", "x-fast-protocol-requests",
      "x-dnd-use-unsupported-drop", "x-dnd-disable-motif-protocol", "x-dnd-preserve-selection-data",
      "x-dnd-disable-motif-drag", "x-dnd-fix-motif-leave", "x-input-grab-touch-events",
      "x-gtk-use-native-input", "x-gtk-use-window-move", "x-frame-normalize-before-maximize",
      "x-mouse-click-focus-ignore-position", "x-underline-at-descent-line",
      "x-use-underline-position-properties", "cross-disabled-images", "query-all-font-backends",
      "xft-ignore-color-fonts", "inhibit-compacting-font-caches", "composition-break-at-point",
      "redisplay-adhoc-scroll-in-resize-mini-windows", "redisplay-skip-fontification-on-input",
      "redisplay-skip-initial-frame", "tab-bar--dragging-in-progress", "mouse-fine-grained-tracking",
      "display-raw-bytes-as-hex", "redisplay--inhibit-bidi", "display-hourglass", "bidi-inhibit-bpa",
      "inhibit-bidi-mirroring", "inhibit-free-realized-faces", "inhibit-eval-during-redisplay",
      "display-fill-column-indicator", "display-line-numbers-widen", "inhibit-menubar-update",
      "message-truncate-lines", "unibyte-display-via-language-environment", "tab-bar-truncate",
      "make-window-start-visible", "auto-raise-tool-bar-buttons", "auto-raise-tab-bar-buttons",
      "multiple-frames", "highlight-nonselected-windows", "word-wrap-by-category",
      "nobreak-char-ascii-display", "x-stretch-cursor", "inhibit-message",
      "scroll-minibuffer-conservatively", "window-auto-redraw-on-parameter-change",
      "fast-but-imprecise-scrolling", "window-resize-pixelwise", "auto-window-vscroll",
      "mode-line-in-non-selected-windows", "undo-inhibit-record-point", "tty-cursor-movement-use-TAB-BS",
      "tty-menu-calls-mouse-position-function", "visible-cursor", "system-uses-terminfo",
      "comment-end-can-be-escaped", "open-paren-in-column-0-is-defun-start", "multibyte-syntax-as-symbol",
      "words-include-escapes", "parse-sexp-lookup-properties", "parse-sexp-ignore-comments",
      "use-system-tooltips", "tooltip-reuse-hidden-frame", "frame-resize-pixelwise",
      "scroll-bar-adjust-thumb-portion", "current-time-list", "fast-read-process-output",
      "process-prioritize-lower-fds", "delete-exited-processes", "read-minibuffer-restore-windows",
      "inhibit-interaction", "minibuffer-allow-text-properties", "minibuffer-auto-raise",
      "enable-recursive-minibuffers", "completion-ignore-case", "history-delete-duplicates",
      "read-buffer-completion-ignore-case", "inhibit-modification-hooks", "indent-tabs-mode",
      "create-lockfiles", "inhibit-x-resources", "noninteractive", "internal--text-quoting-flag",
      "documentation-dynamic-reload", "mouse-prefer-closest-glyph", "cursor-in-echo-area",
      "no-redraw-on-reenter", "visible-bell", "inverse-video", "case-symbols-as-words",
      "inhibit-mouse-event-check", "delete-auto-save-files", "kill-buffer-delete-auto-save-files",
      "backtrace-on-error-noninteractive", "debugger-stack-frame-as-list", "debugger-may-continue",
      "backtrace-on-redisplay-error", "debug-on-next-call", "debug-on-quit", "print-symbols-bare",
      "print-quoted", "print-escape-multibyte", "print-escape-nonascii", "print-escape-control-characters",
      "print-escape-newlines", "print-integers-as-characters", "load-no-native", "load-prefer-newer",
      "force-load-messages", "load-dangerous-libraries"};
    Value l = Qnil;
    for (int i = int(std::size(names)); --i >= 0;) l = cons(intern(names[i]), l);
    defvar_lisp("byte-boolean-vars", l);
  }
  defvar_lisp("values", Qnil);
  // lread.c: `values' is not declared special, so it can be a lexical
  // variable name (cl-pairlis, rx--expand-template).
  xsymbol(Q<"values">)->special = false;
  defvar_lisp("noninteractive", Qt);
  defvar_lisp("command-line-args", Qnil);
  defvar_lisp("command-line-args-left", Qnil);
  defvar_lisp("emacs-version", make_string_auto("31.1"));
  defvar_lisp("emacs-major-version", make_fixnum(31));
  defvar_lisp("emacs-minor-version", make_fixnum(1));
  defvar_lisp("emacs-build-number", make_fixnum(1));
  defvar_lisp("system-type", Q<"gnu/linux">);
  defvar_lisp("system-configuration", make_string_auto("x86_64-pc-linux-gnu"));
  defvar_lisp("system-configuration-options", make_string_auto(""));
  defvar_lisp("system-configuration-features",
              make_string_auto(std::string("GMP")
#ifdef __linux__
                               + " INOTIFY"
#endif
#if ELISPP_HAVE_LCMS2
                               + " LCMS2"
#endif
#if ELISPP_HAVE_LIBXML2
                               + " LIBXML2"
#endif
                               + " SECCOMP"
#if ELISPP_HAVE_SQLITE3
                               + " SQLITE3"
#endif
                               + " ZLIB"));
  defvar_lisp("system-name", make_string_auto(host_name()));
  defvar_lisp("window-system", Qnil);
  defvar_lisp("initial-window-system", Qnil);
  {
    // emacs.c init_cmdargs: the directory and file name of the running binary.
    std::string exe = el::platform::executable_path();
    if (exe.empty()) exe = cwd() + "/elispp";
    size_t slash = exe.rfind('/');
    defvar_lisp("invocation-name", make_string_auto(exe.substr(slash + 1)));
    defvar_lisp("invocation-directory", make_string_auto(exe.substr(0, slash + 1)));
  }
  defvar_lisp("installation-directory", Qnil);
  {
    // every directory follows from the one Emacs tree in use: <prefix>/share/emacs/<ver>
    const std::string share = el::platform::emacs_dir();          // .../share/emacs/31.1
    const std::string ver = share.substr(share.rfind('/') + 1);    // 31.1
    const std::string prefix = share.substr(0, share.rfind("/share/emacs/"));
    defvar_lisp("data-directory", make_string_auto(share + "/etc/"));
    defvar_lisp("doc-directory", make_string_auto(share + "/etc/"));
    // the helpers (hexl, movemail) are in a folder named for the machine:
    // <prefix>/lib/emacs/<ver>/x86_64-pc-linux-gnu/
    std::string exec = prefix + "/lib/emacs/" + ver + "/";
    std::error_code ec;
    for (std::filesystem::directory_iterator it(exec, ec), end; !ec && it != end; it.increment(ec))
        if (std::error_code e2; std::filesystem::exists(it->path() / "hexl", e2)) { exec = it->path().string() + "/"; break; }
    defvar_lisp("exec-directory", make_string_auto(exec));
    defvar_lisp("source-directory", make_string_auto(share + "/"));
  }
  defvar_lisp("purify-flag", Qnil);
  defvar_lisp("process-environment", Qnil);
  defvar_lisp("exec-path", Qnil);
  defvar_lisp("shell-file-name", make_string_auto(std::getenv("SHELL") && *std::getenv("SHELL") ? std::getenv("SHELL") : "/bin/sh"));
  defvar_lisp("path-separator", make_string_auto(":"));
  defvar_lisp("temporary-file-directory", make_string_auto(std::getenv("TMPDIR") ? std::string(std::getenv("TMPDIR")) + "/" : "/tmp/"));
  defvar_lisp("initial-environment", Qnil);
  defvar_lisp("report-emacs-bug-address", make_string_auto("bug-gnu-emacs@gnu.org"));
  defvar_lisp("kill-emacs-hook", Qnil);
  defvar_lisp("user-full-name", make_string_auto(""));
  defvar_lisp("user-login-name", make_string_auto(std::getenv("USER") ? std::getenv("USER") : "user"));
  defvar_lisp("user-emacs-directory", make_string_auto("~/.emacs.d/"));
  defvar_lisp("file-name-handler-alist", Qnil);
  defvar_lisp("inhibit-file-name-handlers", Qnil);
  defvar_lisp("inhibit-file-name-operation", Qnil);
  defvar_lisp("coding-system-for-read", Qnil);
  defvar_lisp("coding-system-for-write", Qnil);
  defvar_lisp("inhibit-message", Qnil);
  defvar_lisp("message-log-max", Qt);
  defvar_lisp("gc-cons-threshold", make_fixnum(800000));
  defvar_lisp("gc-cons-percentage", make_float(0.1));
  defvar_lisp("gcs-done", make_fixnum(0));
  defvar_lisp("gc-elapsed", make_float(0));
  defvar_lisp("pure-space-overflow", Qnil);
  defvar_lisp("text-quoting-style", Qnil);
  defvar_lisp("enable-character-translation", Qt);

  // process-environment from environ
  {
    Value env = Qnil;
    for (char** e = el::platform::environment(); *e; ++e) env = cons(make_string_auto(*e), env);
    set_default(Q<"process-environment">, nreverse_list(env));
  }

  DEFUN("load", (Str file, Opt<Value> noerror, Opt<Value> nomessage, Opt<Value> nosuffix, Opt<Value> must) -> Value {
    return load_file(file, bool(noerror), bool(nomessage), bool(nosuffix), bool(must));
  });
  // lread.c Flocate_file_internal / openp.
  DEFUN("locate-file-internal", (Str file, Value path, Opt<Value> suffixes, Opt<Value> pred) -> Value {
    extern Value find_file_name_handler(Value filename, Value operation);
    Value predicate = pred.value_or(Qnil);
    auto complete = [](std::string_view s) { return !s.empty() && s[0] == '/'; };
    std::vector<Value> sufs;
    for (Value l = suffixes.value_or(Qnil); consp(l); l = XCDR(l)) {
      if (!stringp(XCAR(l))) wrong_type(Qstringp, XCAR(l));
      sufs.push_back(XCAR(l));
    }
    if (sufs.empty()) sufs.push_back(make_string_auto(""));
    Value just_str = list1(Qnil);
    GcRoot keepj(just_str);
    if (nilp(path)) path = just_str;
    for (Value l = path; consp(l); l = XCDR(l)) {
      Value filename = l == just_str ? Value(file)
                                     : funcall_lisp(Q<"expand-file-name">, {file, XCAR(l)});
      if (!complete(xstring(filename)->sv())) {
        filename = funcall_lisp(Q<"expand-file-name">, {filename, find_symbol_value(Q<"default-directory">)});
        if (!stringp(filename) || !complete(xstring(filename)->sv())) continue;
      }
      GcRoot keepf(filename);
      // Remove a leading "/:" quoting prefix.
      std::string base = str(filename);
      if (base.size() > 2 && base[0] == '/' && base[1] == ':') base.erase(0, 2);
      for (Value suf : sufs) {
        Value cand = make_string_auto(base + str(suf));
        GcRoot keepc(cand);
        Value handler = find_file_name_handler(cand, Q<"file-exists-p">);
        if ((!nilp(handler) || (!nilp(predicate) && predicate != Qt)) && !fixnump(predicate)) {
          bool exists;
          if (nilp(predicate) || predicate == Qt)
            exists = !nilp(funcall_lisp(Q<"file-readable-p">, {cand}));
          else {
            Value r = funcall_lisp(predicate, {cand});
            exists = !nilp(r) && (r == Q<"dir-ok"> || nilp(funcall_lisp(Q<"file-directory-p">, {cand})));
          }
          if (exists) return cand;
          continue;
        }
        std::string p = str(cand);
        struct stat st;
        if (fixnump(predicate)) {
          int64_t mode = xfixnum(predicate);
          if (mode < 0 || mode > INT32_MAX) continue;
          if (faccessat(AT_FDCWD, p.c_str(), int(mode), AT_EACCESS) == 0 &&
              !(stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)))
            return cand;
        } else if (access(p.c_str(), R_OK) == 0 && stat(p.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
          return cand;
        }
      }
    }
    return Qnil;
  });
  DEFUN("require", (Sym feature, Opt<Value> filename, Opt<Value> noerror) -> Value {
    // fns.c: record the `require' in load-history once per file, when
    // loading or reading from a file.
    {
      Value cll = find_symbol_value(Qcurrent_load_list);
      Value lip = find_symbol_value(Q<"load-in-progress">);
      bool from_file = !nilp(lip) && lip != Qunbound;
      for (Value t = cll; !from_file && consp(t); t = XCDR(t))
        if (nilp(XCDR(t)) && stringp(XCAR(t))) from_file = true;
      if (from_file && cll != Qunbound) {
        Value tem = cons(Qrequire, feature.value());
        if (nilp(funcall_lisp(Q<"member">, {tem, cll}))) loadhist_attach(tem);
      }
    }
    if (!nilp(memq_value(feature, find_symbol_value(Qfeatures)))) return feature;
    // A certain amount of recursive `require' is legitimate, but requiring
    // the same feature recursively more than 3 times is an error.
    static Value require_nesting_list = (staticpro(&require_nesting_list), Qnil);
    int nesting = 0;
    for (Value t = require_nesting_list; consp(t); t = XCDR(t))
      if (XCAR(t) == feature.value()) nesting++;
    if (nesting > 3)
      error("Recursive `require' for feature `%s'", std::string(symbol_name(feature)).c_str());
    struct NestGuard {
      Value saved;
      ~NestGuard() { require_nesting_list = saved; }
    } guard{require_nesting_list};
    GcRoot keep_saved(guard.saved);
    require_nesting_list = cons(feature.value(), require_nesting_list);
    bool no_file = !filename || nilp(*filename);
    Value file = no_file ? feature->name : *filename;
    Value r = load_with_autoload_queue(file, noerror && !nilp(*noerror), true, false, no_file);
    if (nilp(r)) return Qnil;
    // Failing to provide FEATURE is an error even with NOERROR.
    if (nilp(memq_value(feature, find_symbol_value(Qfeatures)))) {
      Value lh = find_symbol_value(Q<"load-history">);
      Value loaded = consp(lh) && consp(XCAR(lh)) ? XCAR(XCAR(lh)) : Qnil;
      if (!stringp(loaded))
        error("Required feature `%s' was not provided", std::string(symbol_name(feature)).c_str());
      error("Loading file %s failed to provide feature `%s'", str(loaded).c_str(),
            std::string(symbol_name(feature)).c_str());
    }
    return feature;
  });
  DEFUN("eval-buffer", (Opt<Value> buffer, Opt<Value> printflag, Opt<Value> filename, Opt<Value> unibyte,
                         Opt<Value> do_allow_print) -> Value {
    auto call = [](Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); };
    size_t count = specpdl.size();
    Value buf = nilp(buffer.value_or(Qnil)) ? current_buffer_value() : call(Q<"get-buffer">, {*buffer});
    if (nilp(buf)) error("No such buffer");
    GcRoot kb(buf);
    Value pf = printflag.value_or(Qnil);
    Value tem = nilp(pf) && nilp(do_allow_print.value_or(Qnil)) ? Qsymbolp : pf;
    Value fname = filename.value_or(Qnil);
    if (nilp(fname)) fname = call(Q<"buffer-local-value">, {Q<"buffer-file-name">, buf});
    GcRoot kf(fname);
    specbind(Q<"eval-buffer-list">, cons(buf, find_symbol_value(Q<"eval-buffer-list">)));
    specbind(Qstandard_output, tem);
    // record_unwind_protect_excursion; read from BEGV.
    Value saved = current_buffer_value();
    BufferObj* b = native_of<BufferObj>(buf);
    GcRoot ks(saved);
    call(Q<"set-buffer">, {buf});
    Value pm = call(Q<"point-marker">, {});
    GcRoot kp(pm);
    call(Q<"set-buffer">, {saved});
    b->pt = b->begv;
    if (nilp(call(Q<"local-variable-p">, {Qlexical_binding, buf}))) {
      // get_lexical_binding (buf, buf)
      call(Q<"set-buffer">, {buf});
      Value lex;
      try {
        bool cookie_lex = false, cookie_dyn = false;
        Value line = call(Q<"buffer-substring-no-properties">,
                          {make_fixnum(b->begv), make_fixnum(std::min(b->zv, b->begv + 400))});
        const GcRoot held(line);
        Reader r(xstring(line)->sv(), true);
        int cookie = r.lexical_cookie_kind();
        cookie_lex = cookie == 1;
        cookie_dyn = cookie == 2;
        Value fn = find_symbol_value(Q<"internal--get-default-lexical-binding-function">);
        lex = cookie_lex ? Qt
              : cookie_dyn ? Qnil
              : (nilp(fn) || fn == Qunbound) ? call(Q<"default-toplevel-value">, {Qlexical_binding})
                                             : call(fn, {buf});
      } catch (...) { call(Q<"set-buffer">, {saved}); throw; }
      call(Q<"set-buffer">, {saved});
      specbind(Qlexical_binding, lex);
    }
    try {
      readevalloop_buffer(buf, fname, !nilp(pf), Qnil, Qnil, Qnil);
    } catch (...) {
      if (b->live) b->pt = xfixnum(call(Q<"marker-position">, {pm}));
      unbind_to(count);
      throw;
    }
    if (b->live) b->pt = xfixnum(call(Q<"marker-position">, {pm}));
    unbind_to(count);
    return Qnil;
  });
  DEFUN("eval-region", (Value start, Value end, Opt<Value> printflag, Opt<Value> read_function) -> Value {
    size_t count = specpdl.size();
    Value cbuf = current_buffer_value();
    GcRoot kb(cbuf);
    Value pf = printflag.value_or(Qnil);
    specbind(Qstandard_output, nilp(pf) ? Qsymbolp : pf);
    specbind(Q<"eval-buffer-list">, cons(cbuf, find_symbol_value(Q<"eval-buffer-list">)));
    Value fname = funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-name">, cbuf});
    try {
      readevalloop_buffer(cbuf, fname, !nilp(pf), read_function.value_or(Qnil), start, end);
    } catch (...) { unbind_to(count); throw; }
    unbind_to(count);
    return Qnil;
  });
  DEFUN("kill-emacs", (Opt<Value> arg, Opt<Value> restart) -> Value {
    if (!nilp(xsymbol(Q<"run-hooks">)->function)) {
      try { funcall_lisp(Q<"run-hooks">, {Q<"kill-emacs-hook">}); } catch (...) {}
    }
    extern void unlock_all_files();
    try { unlock_all_files(); } catch (...) {}
    if (arg && stringp(*arg)) {
      fwrite(xstring(*arg)->data, 1, size_t(xstring(*arg)->nbytes()), stderr);
      kill_emacs(0);
    }
    kill_emacs(arg && fixnump(*arg) ? int(xfixnum(*arg)) : 0);
  });
  DEFUN("getenv-internal", (Str var, Opt<Value> env) -> Value {
    std::string v = str(var);
    if (!env || nilp(*env)) pdump_note_env(v);
    for (Value l = env ? *env : find_symbol_value(Q<"process-environment">); consp(l); l = XCDR(l)) {
      if (!stringp(XCAR(l))) continue;
      std::string e = str(XCAR(l));
      if (e.starts_with(v) && (e.size() == v.size() || e[v.size()] == '=')) {
        if (e.size() == v.size()) return Qnil;
        return make_string_auto(e.substr(v.size() + 1));
      }
    }
    return Qnil;
  });
  DEFUN("file-name-directory", (Str f) -> Value {
    std::string s = str(f);
    size_t p = s.rfind('/');
    if (p == std::string::npos) return Qnil;
    return make_string_auto(s.substr(0, p + 1));
  });
  DEFUN("file-name-nondirectory", (Str f) -> Value {
    std::string s = str(f);
    size_t p = s.rfind('/');
    return make_string_auto(p == std::string::npos ? s : s.substr(p + 1));
  });
  DEFUN("file-name-as-directory", (Str f) -> Value {
    std::string s = str(f);
    if (s.empty()) return make_string_auto("./");
    if (!s.ends_with("/")) s += "/";
    return make_string_auto(s);
  });
  DEFUN("file-exists-p", (Str f) -> bool {
    struct stat st;
    return stat(expand_file_name(str(f), "").c_str(), &st) == 0;
  });
  DEFUN("file-readable-p", (Str f) -> bool { return access(expand_file_name(str(f), "").c_str(), R_OK) == 0; });
  DEFUN("file-executable-p", (Str f) -> bool { return access(expand_file_name(str(f), "").c_str(), X_OK) == 0; });
  DEFUN("file-writable-p", (Str f) -> bool {
    std::string p = expand_file_name(str(f), "");
    if (access(p.c_str(), F_OK) == 0) return access(p.c_str(), W_OK) == 0;
    size_t slash = p.find_last_of('/');
    std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : p.substr(0, slash);
    return access(dir.c_str(), W_OK) == 0 && dir_exists(dir);
  });
  DEFUN("file-directory-p", (Str f) -> bool { return dir_exists(expand_file_name(str(f), "")); });
  DEFUN("file-regular-p", (Str f) -> bool { return file_exists(expand_file_name(str(f), "")); });
  DEFUN("file-newer-than-file-p", (Str a, Str b) -> bool {
    struct stat sa, sb;
    if (stat(expand_file_name(str(a), "").c_str(), &sa) != 0) return false;
    if (stat(expand_file_name(str(b), "").c_str(), &sb) != 0) return true;
    return sa.st_mtime > sb.st_mtime;
  });
  DEFUN("emacs-pid", () -> int64_t { return getpid(); });
  DEFUN("garbage-collect", () -> Value {
    // alloc.c: ((conses SIZE USED FREE) ...), what memory-report reads
    garbage_collect();
    int64_t rest = 0;
    Value r = Qnil;
    GcRoot keep(r);
    const auto uses = gc_pool_use(&rest);
    const auto entry = [](const char* name, int64_t size, int64_t used) {
      return cons(intern(name), cons(make_fixnum(size), cons(make_fixnum(used), cons(make_fixnum(0), Qnil))));
    };
    r = cons(entry("vector-slots", 8, rest / 8), r);
    r = cons(entry("buffers", 1, 0), r);
    r = cons(entry("intervals", 1, 0), r);
    r = cons(entry("string-bytes", 1, 0), r);
    for (const GcPoolUse& u : uses)
      r = cons(cons(intern(u.name), cons(make_fixnum(u.size), cons(make_fixnum(u.used), cons(make_fixnum(u.free), Qnil)))), r);
    return r;
  });
  DEFUN("elispp--heap-census", () -> Value {
    extern std::vector<std::pair<std::string, int64_t>> heap_census();
    Value r = Qnil;
    GcRoot keep(r);
    for (auto& [k, n] : heap_census()) r = cons(cons(make_string_auto(k), make_fixnum(n)), r);
    return r;
  });
  DEFUN("garbage-collect-maybe", (Value f) -> Value { return Qnil; });
  // Debug: how many markers a buffer has (each costs every insert/delete).
  DEFUN("elispp--marker-count", (Opt<Value> buf) -> int64_t {
    BufferObj* b = buf && !nilp(*buf) ? native_of<BufferObj>(*buf) : current_buffer();
    return int64_t(b->markers.size());
  });
  // (TOTAL IDLE PENDING-BYTES ABORTED): collections so far, how many ran at
  // an idle point, bytes allocated since the last one, and idle collections
  // abandoned because input arrived. TOTAL - IDLE collections interrupted a
  // running command.
  DEFUN("elispp--gc-stats", () -> Value {
    return list({make_fixnum(int64_t(gc_count)), make_fixnum(int64_t(gc_idle_count)),
                 make_fixnum(int64_t(gc_bytes_since)), make_fixnum(int64_t(gc_idle_aborts))});
  });
  DEFUN("memory-use-counts", () -> Value { return list({make_fixnum(0), make_fixnum(0), make_fixnum(0)}); });
  DEFUN("purecopy", (Value x) -> Value { return x; });
  DEFUN("substitute-command-keys", (Value s, Opt<Value> nf, Opt<Value> nc) -> Value { return s; });
  DEFUN("internal--text-quoting-flag", () -> Value { return Qt; });
  DEFUN("set-buffer-major-mode", (Value b) -> Value { return Qnil; });
  DEFUN("user-uid", () -> Value { return make_integer(int64_t(geteuid())); });
  DEFUN("user-real-uid", () -> Value { return make_integer(int64_t(getuid())); });
  DEFUN("group-gid", () -> Value { return make_integer(int64_t(getegid())); });
  DEFUN("group-real-gid", () -> Value { return make_integer(int64_t(getgid())); });
  DEFUN("group-name", (Value gid) -> Value {
    if (!integerp(gid)) wrong_type(Qintegerp, gid);
    if (!fixnump(gid) || xfixnum(gid) < 0 || xfixnum(gid) > int64_t(UINT32_MAX)) return Qnil;
    struct group* gr = getgrgid(gid_t(xfixnum(gid)));
    return gr ? make_string_auto(gr->gr_name) : Qnil;
  });
  DEFUN("user-login-name", (Opt<Value> uid) -> Value {
    if (!uid) return find_symbol_value(Q<"user-login-name">);
    if (!integerp(*uid)) wrong_type(Qintegerp, *uid);
    if (!fixnump(*uid) || xfixnum(*uid) < 0) return Qnil;
    struct passwd* pw = getpwuid(uid_t(xfixnum(*uid)));
    return pw ? make_string_auto(pw->pw_name) : Qnil;
  });
  DEFUN("user-real-login-name", () -> Value {
    struct passwd* pw = getpwuid(getuid());
    return pw ? make_string_auto(pw->pw_name) : find_symbol_value(Q<"user-login-name">);
  });
  DEFUN("user-full-name", (Opt<Value> uid) -> Value {
    if (!uid) return find_symbol_value(Q<"user-full-name">);
    struct passwd* pw = nullptr;
    if (fixnump(*uid) && xfixnum(*uid) >= 0) pw = getpwuid(uid_t(xfixnum(*uid)));
    else if (stringp(*uid)) pw = getpwnam(std::string(xstring(*uid)->sv()).c_str());
    else wrong_type(Qintegerp, *uid);
    if (!pw) return Qnil;
    std::string g = pw->pw_gecos ? pw->pw_gecos : "";
    g = g.substr(0, g.find(','));
    // A `&' in the GECOS field stands for the capitalized login name.
    if (size_t amp = g.find('&'); amp != std::string::npos) {
      std::string login = pw->pw_name;
      if (!login.empty()) login[0] = char(std::toupper(uint8_t(login[0])));
      g.replace(amp, 1, login);
    }
    return make_string_auto(g);
  });
  DEFUN("system-name", () -> Value { return find_symbol_value(Q<"system-name">); });
}

}  // namespace el
