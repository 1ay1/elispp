// host/runtime.cpp — elispp::Runtime: engine lifecycle for embedders.
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <algorithm>
#include <cstdio>
#include <functional>
#include <string>
#include "core/platform.hpp"
#include "compiler/compiler.hpp"
#include "dump/dump.hpp"
#include "editor/buffer.hpp"
#include "host/frame.hpp"
#include "elispp/elispp.hpp"
#include "dump/dump.hpp"
#include "io/print.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"

namespace el {
bool read_file(const std::string& path, std::string* out);   // io/load.cpp
extern Value uncaught_backtrace;
void flush_output();
Value error_message_string(Value err);
Value nconc_append(Value list, Value x);
}  // namespace el

namespace elispp {

void set_active_host(Host* h);
void add_observer(BufferObserver* o);
void remove_observer(BufferObserver* o);

using namespace el;

static Runtime* current_rt = nullptr;
static bool engine_initialized = false;

Runtime::Runtime(Options opt, Host* host) : opt_(std::move(opt)), host_(host), owns_host_(false) {
  if (!host_) { host_ = new Host; owns_host_ = true; }
  if (opt_.lisp_dir.empty()) opt_.lisp_dir = el::platform::emacs_dir() + "/lisp";   // the installed Emacs, found
  current_rt = this;
  set_active_host(host_);
}

Runtime::~Runtime() {
  set_active_host(nullptr);
  if (current_rt == this) current_rt = nullptr;
  if (owns_host_) delete host_;
}

Runtime* Runtime::current() { return current_rt; }
Host& Runtime::host() { return *host_; }
void Runtime::add_buffer_observer(BufferObserver* o) { add_observer(o); }
void Runtime::remove_buffer_observer(BufferObserver* o) { remove_observer(o); }

void Runtime::watch_buffer(Value buffer, bool on) {
  native_of<BufferObj>(as<BufferObj>(buffer))->watched = on;
}

Value Runtime::find_buffer(std::string_view name) { return call("get-buffer", {make_string_auto(name)}); }

static void init_engine(Runtime& rt, const Options& opt) {
  if (engine_initialized) return;
  init_symbols();
  init_runtime();
  run_initializers();
  rt.host().install_primitives();
  {
    // The initial terminal frame and its windows exist before any Lisp runs.
    el::batch_frame();
  }
  // load-path: lread.c load_path_default gives the installed lisp dir;
  // normal-top-level (startup.el) then expands it through the subdirs.el
  // files. Native --bootstrap runs skip startup.el, so Runtime::bootstrap
  // performs that expansion itself (expand_subdirs_load_path).
  Value lp = Qnil;
  lp = cons(make_string_auto(opt.lisp_dir), lp);
  for (auto it = opt.extra_load_path.rbegin(); it != opt.extra_load_path.rend(); ++it)
    lp = cons(make_string_auto(*it), lp);
  set_default(Qload_path, lp);
  Value args = Qnil;
  for (auto it = opt.command_line_args.rbegin(); it != opt.command_line_args.rend(); ++it)
    args = cons(make_string_auto(*it), args);
  set_default(Q<"command-line-args-left">, args);
  set_default(Q<"command-line-args">, cons(make_string_auto("elispp"), args));
  set_default(Q<"noninteractive">, boolv(opt.noninteractive));
  engine_initialized = true;
}

namespace {
struct ThreadCtx {
  Runtime* rt;
  const Options* opt;
  const std::function<int()>* body;
  int rc;
};

void* lisp_thread(void* p) {
  auto* ctx = static_cast<ThreadCtx*>(p);
  char bottom;
  gc_set_stack_bottom(&bottom + 256);
  void* lo = nullptr;
  size_t sz = 0;
  el::platform::thread_stack(&lo, &sz);
  c_stack_limit = static_cast<char*>(lo) + 256 * 1024;
  try {
    init_engine(*ctx->rt, *ctx->opt);
    ctx->rc = (*ctx->body)();
  } catch (const LispSignal& e) {
    flush_output();
    if (stringp(uncaught_backtrace)) {
      std::string ev;
      print_object(ev, e.data, true);
      fprintf(stderr, "\nError: %s %s\n%.*s", std::string(symbol_name(e.sym)).c_str(),
              ev.c_str(),
              int(xstring(uncaught_backtrace)->nbytes()), reinterpret_cast<char*>(xstring(uncaught_backtrace)->data));
    }
    Value msg = error_message_string(cons(e.sym, e.data));
    fprintf(stderr, "%.*s\n", int(xstring(msg)->nbytes()), reinterpret_cast<char*>(xstring(msg)->data));
    ctx->rc = 255;
  } catch (const LispThrow& t) {
    flush_output();
    std::string s;
    print_object(s, t.tag, true);
    fprintf(stderr, "No catch for tag: %s\n", s.c_str());
    ctx->rc = 255;
  }
  flush_output();
  return nullptr;
}
}  // namespace

int Runtime::run(const std::function<int()>& body) {
  // Deep Lisp recursion maps onto C++ recursion: run on a big-stack thread.
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, opt_.lisp_stack_bytes);
  pthread_t th;
  ThreadCtx ctx{this, &opt_, &body, 0};
  if (pthread_create(&th, &attr, lisp_thread, &ctx) != 0) {
    perror("pthread_create");
    return 1;
  }
  pthread_attr_destroy(&attr);
  pthread_join(th, nullptr);
  return ctx.rc;
}

std::vector<std::string> Runtime::bootstrap() {
  auto failures = load_or_restore();
  // the snapshot froze the dumping run's clock; startup.el sets these when a
  // process starts, so `emacs-init-time' (dashboard's banner) means this run.
  // Native mode runs no startup.el: init is already over, as after `-Q'.
  if (!opt_.run_startup) {
    Value now = funcall_lisp(Q<"current-time">, {});
    GcRoot k(now);
    el::set_default(Q<"before-init-time">, now);
    el::set_default(Q<"after-init-time">, now);
  }
  return failures;
}

std::vector<std::string> Runtime::load_or_restore() {
  // Startup snapshot (dump/pdump.cpp): record the init-time heap, then try
  // to restore the post-loadup state instead of evaluating ~117 files.
  el::pdump_note_preload();
  el::PdumpKey key{opt_.lisp_dir, opt_.extra_load_path, opt_.preload_key};
  // normal-top-level's subdirs.el pass (startup.el), which native runs skip:
  // each subdirs.el adds its subdirectories right after its own directory.
  Value dumped_load_path = el::default_value(el::Qload_path);
  GcRoot kdl(dumped_load_path);
  if (el::pdump_restore(key)) {
    // The snapshot holds the expanded load-path (native mode's value).
    if (opt_.run_startup) el::set_default(el::Qload_path, dumped_load_path);
    return {};
  }
  {
    std::vector<std::string> dirs;
    std::function<void(const std::string&)> add_tree = [&](const std::string& dir) {
      dirs.push_back(dir);
      std::string text;
      if (!el::read_file(dir + "/subdirs.el", &text)) return;
      el::pdump_note_file(dir + "/subdirs.el");
      size_t k = text.find("(normal-top-level-add-to-load-path");
      if (k == std::string::npos) return;
      size_t open = text.find("'(", k);
      if (open == std::string::npos) return;
      size_t close = text.find(')', open);
      if (close == std::string::npos) return;
      std::string body = text.substr(open + 2, close - open - 2);
      for (size_t p = 0; (p = body.find('"', p)) != std::string::npos;) {
        size_t q = body.find('"', p + 1);
        if (q == std::string::npos) break;
        add_tree(dir + "/" + body.substr(p + 1, q - p - 1));
        p = q + 1;
      }
    };
    for (Value l = el::default_value(el::Qload_path); el::consp(l); l = el::XCDR(l))
      if (el::stringp(el::XCAR(l))) add_tree(std::string(el::xstring(el::XCAR(l))->sv()));
    Value lp = Qnil;
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) lp = el::cons(el::make_string_auto(*it), lp);
    el::set_default(el::Qload_path, lp);
  }
  // The first four files must succeed: everything else builds on them.
  for (const char* f : {"emacs-lisp/debug-early", "emacs-lisp/byte-run", "emacs-lisp/backquote", "subr"})
    funcall_lisp(Q<"load">, {make_string_auto(f), Qnil, Qt});
  funcall_lisp(Q<"load">, {make_string_auto(std::string(ELISPP_LISP_DIR) + "/elispp-loadup.el"), Qnil, Qt});
  if (opt_.preload) opt_.preload();
  // Save the snapshot only when loadup was clean.
  if (nilp(find_symbol_value(Q<"elispp-loadup-failures">))) el::pdump_save(key);
  // A dumped Emacs starts with load_path_default (lisp/ only) and lets
  // normal-top-level add the subdirs; keep the expanded path only when
  // startup.el won't run (native --bootstrap mode).
  if (opt_.run_startup) el::set_default(el::Qload_path, dumped_load_path);
  std::vector<std::string> failures;
  Value f = find_symbol_value(Q<"elispp-loadup-failures">);
  for (Value l = f; consp(l); l = XCDR(l)) {
    Value e = XCAR(l);
    std::string file(xstring(XCAR(e))->sv());
    Value msg = error_message_string(XCDR(e));
    failures.push_back(file + ": " + std::string(xstring(msg)->sv()));
  }
  return failures;
}

Value Runtime::eval(std::string_view source, bool lexical) {
  Value s = make_string_auto(source);
  GcRoot keep(s);
  Reader r(xstring(s)->sv(), xstring(s)->multibyte());
  Value result = Qnil;
  Value form;
  while (r.next(&form)) {
    GcRoot kf(form);
    result = eval_form(form, boolv(lexical));
  }
  return result;
}

Value Runtime::load(std::string_view file) { return funcall_lisp(Q<"load">, {make_string_auto(file), Qnil, Qt}); }

Value Runtime::call(std::string_view function, std::initializer_list<Value> args) {
  Value buf[16];
  int64_t n = 0;
  for (Value a : args) buf[n++] = a;
  return funcall(intern(function), buf, n);
}

std::string Runtime::prin1(Value v) {
  std::string s;
  print_object(s, v, true);
  return s;
}

std::string Runtime::princ(Value v) {
  std::string s;
  print_object(s, v, false);
  return s;
}

std::string Runtime::eval_to_string(std::string_view source, bool* ok) {
  try {
    Value v = eval(source);
    if (ok) *ok = true;
    return prin1(v);
  } catch (const LispSignal& e) {
    if (ok) *ok = false;
    Value msg = error_message_string(cons(e.sym, e.data));
    return std::string(xstring(msg)->sv());
  }
}

}  // namespace elispp
