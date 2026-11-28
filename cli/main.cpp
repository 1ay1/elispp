// cli/main.cpp — the `elispp` command: a batch-mode embedder of the engine.
// Uses only the public API (include/elispp), like any editor would.
#include <unistd.h>
#include <cstdio>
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

}  // namespace

int main(int argc, char** argv) {
  elispp::Options opt;
  std::vector<std::pair<char, std::string>> actions;
  bool bootstrap = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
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
    else if (a == "-Q" || a == "-q" || a == "--batch" || a == "-batch" || a == "--quick" || a == "-nw") {}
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
