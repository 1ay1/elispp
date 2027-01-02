// elispp/elispp.hpp — the embedding API.
//
// elispp is an Emacs Lisp engine and nothing else. An editor (TUI, GUI,
// or headless) embeds it through this header:
//
//   elispp::Options opt;
//   opt.lisp_dir = "/usr/share/emacs/31.1/lisp";
//   elispp::Runtime rt(opt, &my_host);        // my_host : elispp::Host
//   rt.run([&] {                              // runs on the Lisp thread
//     rt.bootstrap();                         // byte-run, backquote, subr, ...
//     rt.eval("(message \"hello\")");
//   });
//
// The host supplies everything that is not Lisp semantics: the echo area,
// redisplay, input events, and the frame/window objects. It extends Lisp
// with its own primitives through the same typed DEFUN DSL the engine uses
// (#include <elispp/defun.hpp>), and observes buffer edits through
// BufferObserver so display can be incremental instead of diff-based.
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "core/value.hpp"

namespace el {
struct BufferObj;
}  // namespace el

namespace elispp {

using el::Value;

// ------------------------------------------------------------ buffer events
// Positions are 1-based character positions, like Lisp's `point'.
// Called synchronously after the change, before Lisp's after-change-functions.
struct BufferChange {
  el::BufferObj* buffer;
  int64_t start;          // first changed position
  int64_t old_end;        // end of the replaced region before the change
  int64_t new_end;        // end of the new text after the change
};

struct BufferObserver {
  virtual ~BufferObserver() = default;
  virtual void on_change(const BufferChange&) {}
  virtual void on_point_moved(el::BufferObj*, int64_t /*pt*/) {}
  virtual void on_buffer_killed(el::BufferObj*) {}
  virtual void on_current_buffer(el::BufferObj*) {}
};

// ------------------------------------------------------------ the host
// Every method has a batch-mode default (stderr / no-op / stdin), so a
// headless embedder can override nothing.
struct Host {
  virtual ~Host() = default;

  // Echo area. `text` is UTF-8 (raw bytes encoded as Emacs does).
  virtual void message(std::string_view text);
  // Batch default: an empty line on stderr (xdisp.c message_to_stderr).
  virtual void clear_message();
  virtual void ding() {}

  // Redisplay. `force` is true for (redisplay t). Return quickly: the
  // engine calls this from `sit-for', `redisplay' and at command boundaries.
  virtual void redisplay(bool force) {}

  // Input. Block up to `timeout_s` (negative = forever) for one event and
  // return it as a Lisp event (character fixnum, symbol, or event list);
  // nullopt on timeout. The default reads characters from stdin.
  virtual std::optional<Value> read_event(double timeout_s);
  virtual bool input_pending() { return false; }
  // A file descriptor that is readable while input is pending (-1: none).
  // Waits for timers and process output (sit-for, read_char with a timer
  // pending) end as soon as it is, so input is never held for a poll tick.
  virtual int input_fd() { return -1; }

  // Printing to `t' (princ, print, terpri with standard-output t). Return
  // true if the host took the text (an interactive editor shows it in the
  // echo area, as Emacs does); false: batch stdout.
  virtual bool print(std::string_view /*utf8*/) { return false; }

  // kill-emacs, after kill-emacs-hook. The default exits the process; an
  // embedder that outlives the engine may unwind the Lisp thread instead
  // (throw an el::LispThrow nothing catches: Runtime::run then returns).
  virtual void kill_emacs(int code);

  // Frames and windows are host objects. nil in batch mode.
  virtual Value selected_frame();
  virtual Value selected_window();
  virtual Value frame_list();

  // A face's attributes changed (defface, set-face-attribute, ...).
  // `face' is the face symbol; `frame' is t for the global defaults.
  // Displays invalidate realized faces here instead of polling.
  virtual void face_changed(Value face, Value frame) {}

  // The window tree or a window's buffer/geometry/margins changed on FRAME
  // (split, delete, set-window-buffer, resize, configuration restore).
  virtual void window_changed(Value frame) {}

  // Images on window-system frames (image.c). OP is one of the symbols
  // size (ARG = pixels flag; return (W . H)), mask-p, metadata, flush,
  // clear-cache (SPEC nil; FRAME a frame or a file name string),
  // clear-animation-cache, transforms (image-transforms-p), cache-size.
  // Specs are already validated; text frames never get here.
  virtual Value image_query(Value op, Value spec, Value frame, Value arg);
  // The host draws images on its text frames (a GUI frontend over the
  // terminal frame): image primitives then ask image_query there too
  // instead of signalling "Window system frame should be used".
  virtual bool text_frames_show_images() { return false; }

  // Called once after the engine's primitives exist and before any Lisp
  // runs: register host primitives here (DEFUN, defvar_lisp, ...).
  virtual void install_primitives() {}
};

// ------------------------------------------------------------ the runtime
struct Options {
  std::string lisp_dir;   // Emacs's lisp/ tree; empty: the installed Emacs, found ($ELISPP_EMACS_DIR, /usr, Homebrew, MacPorts)
  std::vector<std::string> extra_load_path;                // prepended
  std::vector<std::string> command_line_args;
  size_t lisp_stack_bytes = size_t(1) << 30;               // C stack of the Lisp thread
  bool noninteractive = true;
  // The embedder will call startup.el's normal-top-level after bootstrap()
  // (as `emacs' does); it then builds load-path from subdirs.el itself.
  bool run_startup = false;
  // The embedder's own Lisp: evaluated by bootstrap() after Emacs's, and kept
  // in the startup snapshot with it, so that a later start doesn't evaluate it.
  // `preload_key' names it (another key: another snapshot). It must not depend
  // on the process: what it reads of the environment, but with getenv, is the
  // first run's for good.
  std::function<void()> preload;
  std::string preload_key;
};

class Runtime {
 public:
  explicit Runtime(Options opt, Host* host = nullptr);
  ~Runtime();
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  // Run `body` on the Lisp thread (a big-stack thread with GC roots set up).
  // All other Runtime calls must happen inside `body`. Returns body's
  // exit status, or 255 if it escaped via an uncaught signal.
  int run(const std::function<int()>& body);

  // Load Emacs's preloaded Lisp (loadup.el order). Returns the files that
  // failed, as "file: message" strings.
  std::vector<std::string> bootstrap();

 private:
  std::vector<std::string> load_or_restore();

 public:

  // Convenience entry points. Lisp errors propagate as el::LispSignal unless
  // the `_or_error` variants are used.
  Value eval(std::string_view source, bool lexical = true);
  Value load(std::string_view file);
  Value call(std::string_view function, std::initializer_list<Value> args);
  std::string prin1(Value v);
  std::string princ(Value v);
  // Evaluate, returning the printed value or the error message.
  std::string eval_to_string(std::string_view source, bool* ok = nullptr);

  // Observers are not owned; they must outlive their registration.
  // on_change fires only for watched buffers (the ones the display shows),
  // so temp buffers used by Lisp code cost nothing.
  void add_buffer_observer(BufferObserver*);
  void remove_buffer_observer(BufferObserver*);
  void watch_buffer(Value buffer, bool on = true);
  Value find_buffer(std::string_view name);   // nil if none

  // Event loop integration. A host's main loop polls event_fds() (process
  // pipes) together with its own input, sleeping at most next_timer_delay()
  // seconds (-1: no timer pending), then calls dispatch_events(0) to run
  // process filters, sentinels and due timers. Returns true if any process
  // output was handled.
  std::vector<int> event_fds();
  double next_timer_delay();
  bool dispatch_events(double timeout_s = 0);

  Host& host();
  static Runtime* current();

 private:
  Options opt_;
  Host* host_;
  bool owns_host_;
};

// Access the active host from engine code.
Host& host();
const std::vector<BufferObserver*>& buffer_observers();

// Compile, on threads of their own, the tree-sitter queries noted in FILE by
// an earlier run (Lisp's `treesit-note-queries' writes it, the first time too):
// for a program that knows what it will open before its Lisp is up. Once.
void prepare_queries(std::string file);

}  // namespace elispp
