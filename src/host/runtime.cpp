// host/runtime.cpp — elispp::Runtime: engine lifecycle for embedders.
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <algorithm>
#include <cstdio>
#include "compiler/compiler.hpp"
#include "editor/buffer.hpp"
#include "host/frame.hpp"
#include "elispp/elispp.hpp"
#include "io/print.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"

namespace el {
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
  // load-path: extra dirs, then Emacs's lisp/ tree and its subdirectories
  // (every directory except obsolete/ and data dirs, like subdirs.el).
  Value lp = Qnil;
  for (auto it = opt.extra_load_path.rbegin(); it != opt.extra_load_path.rend(); ++it)
    lp = cons(make_string_auto(*it), lp);
  lp = nconc_append(lp, make_string_auto(opt.lisp_dir));
  std::vector<std::string> subs;
  if (DIR* d = opendir(opt.lisp_dir.c_str())) {
    while (dirent* e = readdir(d)) {
      std::string n = e->d_name;
      if (n.empty() || n[0] == '.' || n == "obsolete" || n == "term" || n == "COPYING" || n == "README") continue;
      struct stat sb;
      if (stat((opt.lisp_dir + "/" + n).c_str(), &sb) == 0 && S_ISDIR(sb.st_mode)) subs.push_back(n);
    }
    closedir(d);
  }
  std::sort(subs.begin(), subs.end());
  for (auto& s : subs) lp = nconc_append(lp, make_string_auto(opt.lisp_dir + "/" + s));
  // cedet has nested package dirs.
  for (const char* s : {"/cedet/semantic", "/cedet/ede", "/cedet/srecode"})
    lp = nconc_append(lp, make_string_auto(opt.lisp_dir + s));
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
  pthread_attr_t attr;
  pthread_getattr_np(pthread_self(), &attr);
  void* lo;
  size_t sz;
  pthread_attr_getstack(&attr, &lo, &sz);
  pthread_attr_destroy(&attr);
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
  // The first four files must succeed: everything else builds on them.
  for (const char* f : {"emacs-lisp/debug-early", "emacs-lisp/byte-run", "emacs-lisp/backquote", "subr"})
    funcall_lisp(Q<"load">, {make_string_auto(f), Qnil, Qt});
  funcall_lisp(Q<"load">, {make_string_auto(std::string(ELISPP_LISP_DIR) + "/elispp-loadup.el"), Qnil, Qt});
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
