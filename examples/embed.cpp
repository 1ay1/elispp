// examples/embed.cpp — how an editor embeds elispp.
//
// Shows the three integration points an Emacs built on elispp uses:
//   1. a Host (echo area, redisplay, input, frames/windows),
//   2. host primitives defined with the typed DEFUN DSL,
//   3. a BufferObserver feeding incremental redisplay.
#include <cstdio>
#include "elispp/defun.hpp"

using namespace el;

struct DemoHost : elispp::Host {
  int redisplays = 0;
  void message(std::string_view text) override { printf("[echo] %.*s\n", int(text.size()), text.data()); }
  void redisplay(bool force) override { ++redisplays; }
  void install_primitives() override {
    // A display primitive owned by the editor, not the engine.
    DEFUN("window-body-width", (Opt<Value> window, Opt<Value> pixelwise) -> int64_t { return 80; });
  }
};

// The display engine learns exactly which ranges changed: no diffing.
struct DamageTracker : elispp::BufferObserver {
  int changes = 0;
  void on_change(const elispp::BufferChange& c) override {
    ++changes;
    printf("[damage] [%lld, %lld) -> [%lld, %lld)\n", (long long)c.start, (long long)c.old_end,
           (long long)c.start, (long long)c.new_end);
  }
};

int main() {
  DemoHost host;
  DamageTracker damage;
  elispp::Runtime rt({}, &host);
  rt.add_buffer_observer(&damage);
  return rt.run([&] {
    rt.bootstrap();   // Emacs's preloaded Lisp: subr.el etc.
    rt.eval("(message \"width is %d\" (window-body-width))");
    rt.watch_buffer(rt.eval("(get-buffer-create \"demo\")"));   // the buffer we "display"
    rt.eval("(with-temp-buffer (insert \"invisible: not watched\"))");
    rt.eval("(with-current-buffer (get-buffer-create \"demo\") (insert \"hello world\") (delete-region 1 7))");
    rt.eval("(redisplay)");
    printf("%s\n", rt.eval_to_string("(with-current-buffer \"demo\" (buffer-string))").c_str());
    printf("changes=%d redisplays=%d\n", damage.changes, host.redisplays);
    return 0;
  });
}
