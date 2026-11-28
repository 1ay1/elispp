// main.cpp — command line driver (Emacs-compatible batch flags).
#include <pthread.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "compiler/compiler.hpp"
#include "io/print.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"

namespace el {
void flush_output();
void eval_text(std::string_view text, Value filename, bool lexical_default);
Value error_message_string(Value err);
[[noreturn]] void kill_emacs(int code);
Value nconc_append_public(Value list, Value x);
}  // namespace el

using namespace el;

namespace {

struct Options {
  std::vector<std::pair<char, std::string>> actions;   // 'l' load, 'e' eval, 'f' funcall, 's' script
  std::vector<std::string> load_path;
  bool bootstrap = false;
  std::vector<std::string> rest;
};

constexpr const char* kLispDir = "/usr/share/emacs/31.1/lisp";

void set_load_path(const Options& o) {
  Value lp = Qnil;
  for (auto it = o.load_path.rbegin(); it != o.load_path.rend(); ++it) lp = cons(make_string_auto(*it), lp);
  for (const char* sub : {"", "/emacs-lisp", "/international", "/language", "/progmodes", "/textmodes",
                          "/calendar", "/net", "/vc", "/eshell", "/org", "/use-package", "/term", "/image"})
    lp = el::nconc_append_public(lp, make_string_auto(std::string(kLispDir) + sub));
  set_default(Qload_path, lp);
}

int report_error(const LispSignal& e) {
  flush_output();
  Value msg = error_message_string(cons(e.sym, e.data));
  fprintf(stderr, "%.*s\n", int(xstring(msg)->nbytes()), reinterpret_cast<char*>(xstring(msg)->data));
  return 255;
}

int run(const Options& o) {
  set_load_path(o);
  Value args = Qnil;
  for (auto it = o.rest.rbegin(); it != o.rest.rend(); ++it) args = cons(make_string_auto(*it), args);
  set_default(Q<"command-line-args-left">, args);
  set_default(Q<"command-line-args">, cons(make_string_auto("elispp"), args));
  try {
    if (o.bootstrap) {
      // The first four files must succeed: everything else builds on them.
      for (const char* f : {"emacs-lisp/debug-early", "emacs-lisp/byte-run", "emacs-lisp/backquote", "subr"})
        funcall_lisp(Q<"load">, {make_string_auto(f), Qnil, Qt});
      funcall_lisp(Q<"load">, {make_string_auto(std::string(ELISPP_LISP_DIR) + "/elispp-loadup.el"), Qnil, Qt});
    }
    for (auto& [kind, arg] : o.actions) {
      switch (kind) {
        case 'l': {
          std::string f = arg;
          if (access(f.c_str(), R_OK) == 0 && !f.starts_with("/")) {
            char buf[4096];
            if (getcwd(buf, sizeof buf)) f = std::string(buf) + "/" + f;
          }
          funcall_lisp(Q<"load">, {make_string_auto(f), Qnil, Qt});
          break;
        }
        case 's': {
          funcall_lisp(Q<"load">, {make_string_auto(arg), Qnil, Qt, Qt});
          break;
        }
        case 'e': {
          Value s = make_string_auto(arg);
          Reader r(xstring(s)->sv(), xstring(s)->multibyte());
          Value form = r.read_one();
          eval_form(form, Qt);
          break;
        }
        case 'f': funcall_lisp(intern(arg), {}); break;
        case 'p': {
          Value s = make_string_auto(arg);
          Reader r(xstring(s)->sv(), xstring(s)->multibyte());
          Value v = eval_form(r.read_one(), Qt);
          funcall_lisp(Q<"prin1">, {v});
          funcall_lisp(Q<"terpri">, {});
          break;
        }
      }
    }
  } catch (const LispSignal& e) {
    return report_error(e);
  } catch (const LispThrow& t) {
    flush_output();
    std::string s;
    print_object(s, t.tag, true);
    fprintf(stderr, "No catch for tag: %s\n", s.c_str());
    return 255;
  }
  flush_output();
  return 0;
}

struct ThreadArgs { Options* o; int rc; };

void* thread_main(void* p) {
  auto* a = static_cast<ThreadArgs*>(p);
  char bottom;
  gc_set_stack_bottom(&bottom + 256);
  pthread_attr_t attr;
  pthread_getattr_np(pthread_self(), &attr);
  void* lo;
  size_t sz;
  pthread_attr_getstack(&attr, &lo, &sz);
  pthread_attr_destroy(&attr);
  c_stack_limit = static_cast<char*>(lo) + 256 * 1024;
  init_symbols();
  init_runtime();
  run_initializers();
  a->rc = run(*a->o);
  return nullptr;
}

void usage() {
  fprintf(stderr,
          "usage: elispp [options] [FILE]\n"
          "  -l FILE, --load FILE    load Lisp file\n"
          "  --eval EXPR             evaluate EXPR\n"
          "  -p EXPR                 evaluate EXPR and print the result\n"
          "  -f FUNC, --funcall FUNC call FUNC with no arguments\n"
          "  -L DIR, --directory DIR prepend DIR to load-path\n"
          "  --bootstrap             load Emacs's core Lisp (byte-run, backquote, subr)\n"
          "  -Q, --batch, -q         accepted for Emacs compatibility\n"
          "  --script FILE           run FILE as a script\n");
}

}  // namespace

namespace el {
Value nconc_append(Value list, Value x);
Value nconc_append_public(Value list, Value x) { return nconc_append(list, x); }
}  // namespace el

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto need = [&]() -> std::string {
      if (i + 1 >= argc) { usage(); std::exit(2); }
      return argv[++i];
    };
    if (a == "-l" || a == "--load") o.actions.push_back({'l', need()});
    else if (a.starts_with("--eval=")) o.actions.push_back({'e', a.substr(7)});
    else if (a == "--eval" || a == "-eval") o.actions.push_back({'e', need()});
    else if (a == "-p" || a == "--print") o.actions.push_back({'p', need()});
    else if (a == "-f" || a == "--funcall") o.actions.push_back({'f', need()});
    else if (a == "-L" || a == "--directory") o.load_path.push_back(need());
    else if (a == "--script" || a == "-script") o.actions.push_back({'s', need()});
    else if (a == "--bootstrap") o.bootstrap = true;
    else if (a == "-Q" || a == "-q" || a == "--batch" || a == "-batch" || a == "--quick" || a == "-nw") {}
    else if (a == "-h" || a == "--help") { usage(); return 0; }
    else if (a == "--") { for (++i; i < argc; ++i) o.rest.push_back(argv[i]); }
    else if (!a.starts_with("-") && o.actions.empty()) o.actions.push_back({'s', a});
    else o.rest.push_back(a);
  }
  // Run on a thread with a large stack: deep Lisp recursion maps onto C++ recursion.
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, size_t(1) << 30);
  pthread_t th;
  ThreadArgs ta{&o, 0};
  if (pthread_create(&th, &attr, thread_main, &ta) != 0) {
    perror("pthread_create");
    return 1;
  }
  pthread_join(th, nullptr);
  fflush(stdout);
  return ta.rc;
}
