// cli/main.cpp — the `elispp` command: a batch-mode embedder of the engine.
// Uses only the public API (include/elispp), like any editor would.
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "elispp/elispp.hpp"

namespace {

void usage() {
  fprintf(stderr,
          "usage: elispp [options] [FILE]\n"
          "  -l FILE, --load FILE    load Lisp file\n"
          "  --eval EXPR             evaluate EXPR\n"
          "  -p EXPR                 evaluate EXPR and print the result\n"
          "  -f FUNC, --funcall FUNC call FUNC with no arguments\n"
          "  -L DIR, --directory DIR prepend DIR to load-path\n"
          "  --bootstrap             load Emacs's preloaded Lisp (loadup.el order)\n"
          "  -Q, --batch, -q         accepted for Emacs compatibility\n"
          "  --script FILE           run FILE as a script\n");
}

std::string absolute(const std::string& f) {
  if (f.starts_with("/") || access(f.c_str(), R_OK) != 0) return f;
  char buf[4096];
  return getcwd(buf, sizeof buf) ? std::string(buf) + "/" + f : f;
}

// emacs.c load_seccomp: install a BPF filter from FILE before anything else.
// Exits with status 1 if FILE is unreadable or not a valid filter array.
void load_seccomp(const char* file) {
  FILE* f = fopen(file, "rb");
  if (!f) { fprintf(stderr, "Failed to open seccomp file %s: %s\n", file, strerror(errno)); std::exit(1); }
  std::string data;
  char buf[8192];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
  fclose(f);
  size_t count = data.size() / sizeof(sock_filter);
  if (data.empty() || data.size() % sizeof(sock_filter) != 0 || count > USHRT_MAX) {
    fprintf(stderr, "seccomp filter %s has invalid size %zu\n", file, data.size());
    std::exit(1);
  }
  sock_fprog prog{static_cast<unsigned short>(count), reinterpret_cast<sock_filter*>(data.data())};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
      prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
    fprintf(stderr, "Failed to set seccomp filter: %s\n", strerror(errno));
    std::exit(1);
  }
}

}  // namespace

int main(int argc, char** argv) {
  elispp::Options opt;
  std::vector<std::pair<char, std::string>> actions;
  bool bootstrap = false;
  // --seccomp is processed first, before any other initialization (emacs.c).
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--") break;
    if (a.starts_with("--seccomp=")) load_seccomp(argv[i] + 10);
    else if (a == "--seccomp" && i + 1 < argc) load_seccomp(argv[++i]);
  }
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.starts_with("--seccomp=")) continue;
    if (a == "--seccomp") { ++i; continue; }
    auto need = [&]() -> std::string {
      if (i + 1 >= argc) { usage(); std::exit(2); }
      return argv[++i];
    };
    if (a == "-l" || a == "--load") actions.push_back({'l', need()});
    else if (a.starts_with("--eval=")) actions.push_back({'e', a.substr(7)});
    else if (a == "--eval" || a == "-eval") actions.push_back({'e', need()});
    else if (a == "-p" || a == "--print") actions.push_back({'p', need()});
    else if (a == "-f" || a == "--funcall") actions.push_back({'f', need()});
    else if (a == "-L" || a == "--directory") opt.extra_load_path.push_back(need());
    else if (a == "--script" || a == "-script") actions.push_back({'l', need()});
    else if (a == "--bootstrap") bootstrap = true;
    else if (a == "-Q" || a == "-q" || a == "--batch" || a == "-batch") bootstrap = true;  // Emacs always has its preloaded Lisp
    else if (a == "--quick" || a == "-nw" ||
             a == "--no-site-file" || a == "--no-init-file" || a == "--no-splash" || a == "-no-site-file" ||
             a == "--no-site-lisp" || a == "-nsl" || a == "--no-x-resources" || a == "-D" || a == "--basic-display") {}
    else if (a == "--version") { printf("GNU Emacs 31.1 (elispp)\n"); return 0; }
    else if (a == "-h" || a == "--help") { usage(); return 0; }
    else if (a == "--") { for (++i; i < argc; ++i) opt.command_line_args.push_back(argv[i]); }
    else if (!a.starts_with("-") && actions.empty()) actions.push_back({'l', a});
    else opt.command_line_args.push_back(a);
  }

  elispp::Runtime rt(opt);
  return rt.run([&] {
    if (bootstrap) rt.bootstrap();
    for (auto& [kind, arg] : actions) {
      switch (kind) {
        case 'l': rt.load(absolute(arg)); break;
        case 'e': rt.eval(arg); break;
        case 'f': rt.call(arg, {}); break;
        case 'p': {
          elispp::Value v = rt.eval(arg);
          rt.call("prin1", {v});
          rt.call("terpri", {});
          break;
        }
      }
    }
    return 0;
  });
}
