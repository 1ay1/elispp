// editor/callint.cpp — callint.c: call-interactively and its helpers.
//
// The interactive spec is either a string of code letters, each reading one
// argument (via the minibuffer, the prefix argument, point/mark...), or a
// Lisp form evaluated to the argument list. The command is then invoked
// through `funcall-interactively', whose backtrace frame is what
// `called-interactively-p' looks for.
#include <string>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value interactive_form(Value cmd);   // runtime/control.cpp
Value closure_env(Value fn);         // compiler/compiler.cpp

static Value prefix_numeric(Value raw) {
  if (nilp(raw)) return make_fixnum(1);
  if (raw == Q<"-">) return make_fixnum(-1);
  if (consp(raw)) return nilp(XCAR(raw)) ? make_fixnum(1) : XCAR(raw);
  if (integerp(raw)) return raw;
  return make_fixnum(1);
}

// RAII backtrace frame for primitives that must appear in backtraces.
struct BtScope {
  BtFrame* saved;
  BtScope(Value fn, Value* args, int64_t n) : saved(bt_top) { backtrace_push(fn, args, n); }
  ~BtScope() { bt_top = saved; }
};

// Self-evaluating args go into `command-history' as is; others get quoted.
static Value quotify(Value v) {
  if (consp(v) || (symbolp(v) && !nilp(v) && v != Qt && !TypeTraits<Keyword>::test(v))) return list2(Qquote, v);
  return v;
}

static Value funcall_vec(Value fn, const std::vector<Value>& args) {
  Value* base = vm_sp;
  vm_reserve(args.size() + 1);
  base[0] = fn;
  for (size_t i = 0; i < args.size(); ++i) base[i + 1] = args[i];
  vm_sp = base + args.size() + 1;
  Value r = funcall(Q<"funcall-interactively">, base, int64_t(args.size() + 1));
  vm_sp = base;
  return r;
}

static void record_history(Value function, Value values) {
  funcall_lisp(Q<"add-to-history">, {Q<"command-history">, cons(function, values), Qnil, Qt});
}

// callint.c fix_command: apply FUNCTION's `interactive-args' replacements
// to the recorded VALUES and drop trailing nil optional arguments.
static void fix_command(Value function, Value values) {
  if (!consp(values) || !symbolp(function)) return;
  Value reps = funcall_lisp(Q<"get">, {function, Q<"interactive-args">});
  if (consp(reps)) {
    int64_t i = 0;
    for (Value vals = values; consp(vals); vals = XCDR(vals), ++i) {
      Value rep = funcall_lisp(Q<"assq">, {make_fixnum(i), reps});
      if (!nilp(rep)) xcons(vals)->car = XCDR(rep);
    }
  }
  Value arity = funcall_lisp(Q<"func-arity">, {function});
  if (fixnump(XCAR(arity)) && fixnump(XCDR(arity))) {
    Value final = Qnil;
    int64_t final_i = 0, i = 0;
    for (Value tail = values; consp(tail); tail = XCDR(tail), ++i)
      if (!nilp(XCAR(tail))) { final = tail; final_i = i; }
    if (final_i > 0 && final_i >= xfixnum(XCAR(arity)) - 1) xcons(final)->cdr = Qnil;
  }
}

static int64_t marker_pos_or_error(bool for_region) {
  BufferObj* b = native_of<BufferObj>(current_buffer_value());
  Value m = b->mark;
  Value mb = nilp(m) ? Qnil : funcall_lisp(Q<"marker-buffer">, {m});
  if (nilp(mb) || mb != current_buffer_value())
    error(for_region ? "The mark is not set now, so there is no region" : "The mark is not set now");
  if (!nilp(find_symbol_value(Q<"transient-mark-mode">)) && nilp(find_symbol_value(Q<"mark-even-if-inactive">)) &&
      nilp(find_symbol_value(Q<"mark-active">)))
    xsignal0(Q<"mark-inactive">);
  return xfixnum(funcall_lisp(Q<"marker-position">, {m}));
}

static Value call_interactively(Value function, Value record_flag, Value keys) {
  Value save_this_command = find_symbol_value(Q<"this-command">);
  Value save_real_this_command = find_symbol_value(Q<"real-this-command">);
  Value save_last_command = find_symbol_value(Q<"last-command">);
  Value save_this_original = find_symbol_value(Q<"this-original-command">);
  GcRoot r1(save_this_command), r2(save_real_this_command), r3(save_last_command), r4(save_this_original);
  if (nilp(keys)) keys = funcall_lisp(Q<"this-command-keys-vector">, {});
  GcRoot rk(keys);
  Value prefix_arg = find_symbol_value(Q<"current-prefix-arg">);
  GcRoot rp(prefix_arg);
  Value fun = indirect_function(function);
  // An autoloaded command: load it now, so the real interactive spec is used.
  if (consp(fun) && XCAR(fun) == Qautoload) {
    funcall_lisp(Q<"autoload-do-load">, {fun, function, Qnil});
    fun = indirect_function(function);
  }
  // Keyboard macros.
  if (stringp(fun) || vectorp(fun)) return funcall_lisp(Q<"execute-kbd-macro">, {fun, prefix_arg});

  Value form = interactive_form(function);
  if (nilp(form)) wrong_type(Q<"commandp">, function);
  Value specs = car(cdr(form));
  GcRoot rs(specs);
  auto restore_commands = [&] {
    set_internal(Q<"this-command">, save_this_command);
    set_internal(Q<"this-original-command">, save_this_original);
    set_internal(Q<"real-this-command">, save_real_this_command);
    set_internal(Q<"last-command">, save_last_command);
  };

  if (!stringp(specs)) {
    // Evaluate the user's expression, in the closure's lexical environment.
    Value env = Qt;
    if (closurep(fun) && consp(xclosure(fun)->slots()[CLOSURE_CODE])) env = closure_env(fun);
    Value events_before = find_symbol_value(Q<"num-input-keys">);
    Value args = eval_form(specs, env);
    GcRoot ra(args);
    if (!nilp(record_flag) || find_symbol_value(Q<"num-input-keys">) != events_before) {
      Value values = Qnil;
      for (Value l = args; consp(l); l = XCDR(l)) values = cons(quotify(XCAR(l)), values);
      values = nreverse_list(values);
      fix_command(function, values);
      record_history(function, values);
    }
    restore_commands();
    std::vector<Value> v;
    for (Value l = args; consp(l); l = XCDR(l)) v.push_back(XCAR(l));
    return funcall_vec(function, v);
  }

  std::string spec(xstring(specs)->sv());
  size_t p = 0;
  // Prefix flags: `*' read-only check, `@' select event window, `^' shift-selection.
  for (; p < spec.size(); ++p) {
    char c = spec[p];
    if (c == '*') {
      if (!nilp(find_symbol_value(Q<"buffer-read-only">))) funcall_lisp(Q<"barf-if-buffer-read-only">, {});
    } else if (c == '@') {
      if (vectorp(keys))
        for (int64_t i = 0; i < int64_t(xvector(keys)->size); ++i) {
          Value ev = xvector(keys)->items()[i];
          if (consp(ev) && consp(cdr(ev))) {
            Value w = car(car(cdr(ev)));
            if (pvecp(w, PVec::Window) && !nilp(funcall_lisp(Q<"window-live-p">, {w})))
              funcall_lisp(Q<"select-window">, {w});
            break;
          }
        }
    } else if (c == '^') {
      if (!nilp(funcall_lisp(Q<"fboundp">, {Q<"handle-shift-selection">}))) funcall_lisp(Q<"handle-shift-selection">, {});
    } else {
      break;
    }
  }

  std::vector<Value> args, visargs;
  std::vector<int> varies;   // 1: point, 2: mark, 3/4: region beg/end
  bool arg_from_tty = false;
  size_t next_event = 0;
  Value up_event = Qnil;
  GcRoot rup(up_event);
  while (p < spec.size()) {
    size_t p0 = p;
    char code = spec[p];
    size_t nl = spec.find('\n', p + 1);
    std::string prompt_text = spec.substr(p + 1, nl == std::string::npos ? std::string::npos : nl - p - 1);
    p = nl == std::string::npos ? spec.size() : nl + 1;
    // The prompt is formatted with the visible values read so far.
    std::vector<Value> fargs{make_string_auto(prompt_text)};
    for (Value v : visargs) fargs.push_back(v);
    Value* fb = vm_sp;
    vm_reserve(fargs.size());
    for (size_t i = 0; i < fargs.size(); ++i) fb[i] = fargs[i];
    vm_sp = fb + fargs.size();
    Value prompt = funcall(Q<"format-message">, fb, int64_t(fargs.size()));
    vm_sp = fb;
    GcRoot rpr(prompt);
    Value arg = Qnil, vis = Qnil;
    int vary = 0;
    switch (code) {
      case 'a':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"intern">, {funcall_lisp(Q<"completing-read">, {prompt, find_symbol_value(Q<"obarray">), Q<"fboundp">, Qt})});
        break;
      case 'b':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-buffer">, {prompt, current_buffer_value(), Qt});
        break;
      case 'B':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-buffer">, {prompt, funcall_lisp(Q<"other-buffer">, {current_buffer_value()}), Qnil});
        break;
      case 'c': {
        arg_from_tty = true;
        Value pr = funcall_lisp(Q<"copy-sequence">, {prompt});
        funcall_lisp(Q<"put-text-property">, {make_fixnum(0), make_fixnum(xstring(pr)->size), Q<"face">, Q<"minibuffer-prompt">, pr});
        arg = funcall_lisp(Q<"read-char">, {pr});
        if (!(fixnump(arg) && xfixnum(arg) >= 0 && xfixnum(arg) <= MAX_CHAR)) error("Non-character input-event");
        vis = funcall_lisp(Q<"char-to-string">, {arg});
        break;
      }
      case 'C':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-command">, {prompt});
        break;
      case 'd':
        arg = make_fixnum(native_of<BufferObj>(current_buffer_value())->pt);
        vary = 1;
        break;
      case 'D':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-file-name">, {prompt, Qnil, find_symbol_value(Q<"default-directory">), Q<"lambda">, Qnil, Q<"file-directory-p">});
        break;
      case 'e': {
        int64_t n = vectorp(keys) ? int64_t(xvector(keys)->size) : 0;
        while (int64_t(next_event) < n && !consp(xvector(keys)->items()[next_event])) ++next_event;
        if (int64_t(next_event) >= n)
          error("%s must be bound to an event with parameters",
                symbolp(function) ? std::string(symbol_name(function)).c_str() : "command");
        arg = xvector(keys)->items()[next_event++];
        // Skip the up-event that follows a down-event.
        break;
      }
      case 'f':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-file-name">, {prompt, Qnil, Qnil, Q<"lambda">});
        break;
      case 'F':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-file-name">, {prompt, Qnil, Qnil, Qnil});
        break;
      case 'G':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-file-name">, {prompt, Qnil, Qnil, Qnil, make_string_auto("")});
        break;
      case 'i':
        break;
      case 'k':
      case 'K': {
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-key-sequence">, {prompt, Qnil, code == 'K' ? Qt : Qnil});
        vis = funcall_lisp(Q<"key-description">, {arg});
        // A key sequence ending in a down-event: the up-event is for `U'.
        int64_t len = xfixnum(funcall_lisp(Q<"length">, {arg}));
        if (len > 0) {
          Value last = funcall_lisp(Q<"aref">, {arg, make_fixnum(len - 1)});
          Value mods = funcall_lisp(Q<"event-modifiers">, {last});
          if (!nilp(funcall_lisp(Q<"memq">, {Q<"down">, mods}))) up_event = funcall_lisp(Q<"read-event">, {});
        }
        break;
      }
      case 'U':
        arg = nilp(up_event) ? Qnil : funcall_lisp(Q<"vector">, {up_event});
        break;
      case 'm':
        arg = make_fixnum(marker_pos_or_error(false));
        vary = 2;
        break;
      case 'M':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-string">, {prompt, Qnil, Qnil, Qnil, Qt});
        break;
      case 'N':
        if (!nilp(prefix_arg)) { arg = prefix_numeric(prefix_arg); break; }
        [[fallthrough]];
      case 'n':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-number">, {prompt});
        break;
      case 'p':
        arg = prefix_numeric(prefix_arg);
        break;
      case 'P':
        arg = prefix_arg;
        break;
      case 'r': {
        int64_t mk = marker_pos_or_error(true);
        int64_t pt = native_of<BufferObj>(current_buffer_value())->pt;
        args.push_back(make_fixnum(std::min(pt, mk)));
        visargs.push_back(Qnil);
        varies.push_back(3);
        arg = make_fixnum(std::max(pt, mk));
        vary = 4;
        break;
      }
      case 's':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-string">, {prompt, Qnil, Qnil, Qnil, Qnil});
        break;
      case 'S':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"intern">, {funcall_lisp(Q<"read-no-blanks-input">, {prompt})});
        break;
      case 'v':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-variable">, {prompt});
        break;
      case 'x':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-minibuffer">, {prompt});
        break;
      case 'X':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"eval-minibuffer">, {prompt});
        break;
      case 'z':
        arg_from_tty = true;
        arg = funcall_lisp(Q<"read-coding-system">, {prompt});
        break;
      case 'Z':
        arg_from_tty = true;
        arg = nilp(prefix_arg) ? Qnil : funcall_lisp(Q<"read-non-nil-coding-system">, {prompt});
        break;
      default: {
        // callint.c: show the character at this point (a whole multibyte
        // sequence if there are enough bytes left, else its first byte).
        size_t at = p0;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(spec.data()) + at;
        int64_t letter = bytes[0];
        if (xstring(specs)->multibyte() && letter >= 0x80) {
          int len;
          size_t head = letter >= 0xF8 ? 5 : letter >= 0xF0 ? 4 : letter >= 0xE0 ? 3 : 2;
          if (spec.size() - at >= head) letter = string_char(bytes, &len);
        }
        std::string ch;
        append_char(ch, letter);
        error("Invalid control letter `%s' (#o%03llo, #x%04llx) in interactive calling string", ch.c_str(),
              (unsigned long long)letter, (unsigned long long)letter);
      }
    }
    if (nilp(vis) && stringp(arg)) vis = arg;
    args.push_back(arg);
    visargs.push_back(vis);
    varies.push_back(vary);
  }

  if (arg_from_tty || !nilp(record_flag)) {
    Value values = Qnil;
    for (size_t i = args.size(); i-- > 0;) {
      Value v;
      switch (varies[i]) {
        case 1: v = list1(Q<"point">); break;
        case 2: v = list1(Q<"mark">); break;
        case 3: v = list1(Q<"region-beginning">); break;
        case 4: v = list1(Q<"region-end">); break;
        default: v = quotify(args[i]);
      }
      values = cons(v, values);
    }
    record_history(function, values);
  }
  restore_commands();
  return funcall_vec(function, args);
}

EL_INIT(init_callint) {
  defvar_lisp("current-prefix-arg", Qnil);
  defvar_lisp("prefix-arg", Qnil);
  defvar_lisp("last-prefix-arg", Qnil);
  defvar_lisp("command-history", Qnil);
  defvar_lisp("command-debug-status", Qnil);
  defvar_lisp("mark-even-if-inactive", Qt);
  defvar_lisp("mouse-leave-buffer-hook", Qnil);
  defvar_lisp("this-original-command", Qnil);
  defvar_lisp("real-this-command", Qnil);

  DEFUN("prefix-numeric-value", (Value raw) -> Value { return prefix_numeric(raw); });
  DEFUN("funcall-interactively", (Value fn, Rest r) -> Value {
    // The frame records the call as Emacs does: (funcall-interactively FN . ARGS).
    Value* base = vm_sp;
    vm_reserve(size_t(r.n + 1));
    base[0] = fn;
    for (int64_t i = 0; i < r.n; ++i) base[i + 1] = r[i];
    vm_sp = base + r.n + 1;
    BtScope bt(Q<"funcall-interactively">, base, r.n + 1);
    Value v = funcall(fn, base + 1, r.n);
    vm_sp = base;
    return v;
  });
  DEFUN("call-interactively", (Value fn, Opt<Value> record, Opt<Value> keys) -> Value {
    Value a[3] = {fn, record.value_or(Qnil), keys.value_or(Qnil)};
    BtScope bt(Q<"call-interactively">, a, 3);
    return call_interactively(fn, a[1], a[2]);
  });
}

}  // namespace el
