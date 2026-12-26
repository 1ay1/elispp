// editor/commandloop.cpp — the command loop and key sequence reading
// (keyboard.c read_key_sequence / command_loop_1) and keyboard macros
// (macros.c). Display-specific parts (echo area, menus, mouse clicks on
// fringes) are left to the host; everything observable from Lisp —
// this-command-keys, key translation maps, shift translation, remapping,
// pre/post-command hooks, undo boundaries, macros — follows Emacs.
#include <algorithm>
#include <vector>
#include "editor/buffer.hpp"
#include "editor/events.hpp"
#include "elispp/elispp.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

// host/host.cpp
Value read_char(bool commandflag, double timeout);
void add_command_key(Value key);
Value this_command_keys_vector(int64_t from, int64_t to);
void record_command_in_lossage(Value cmd);
void finalize_kbd_macro_chars();
void cancel_kbd_macro_events();
void kbd_macro_start(Value initial);
Value kbd_macro_finish();
bool at_end_of_macro_p();
extern int64_t this_command_key_count, this_single_command_key_start, executing_kbd_macro_index;
// editor/keymap.cpp
Value follow_key(Value keymap, Value key);
bool keymapp_value(Value m);
Value get_keymap_value(Value m, bool error_if_not, bool autoload);
Value access_keymap_value(Value map, Value idx, bool t_ok, bool noinherit);
int64_t downcase_char(int64_t c);

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static Value var(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}

static constexpr int READ_KEY_ELTS = 30;
static Value read_key_sequence_cmd = Qnil, read_key_sequence_remapped = Qnil;
int64_t executing_kbd_macro_iterations = 0;
int64_t num_input_keys = 0, num_nonmacro_input_events = 0;

static Value event_head(Value e) { return consp(e) ? XCAR(e) : e; }
static bool event_has_parameters(Value e) { return consp(e); }

static bool help_char_p(Value c) {
  if (c == var(Q<"help-char">)) return true;
  for (Value l = var(Q<"help-event-list">); consp(l); l = XCDR(l))
    if (c == XCAR(l)) return true;
  return false;
}

static bool test_undefined(Value binding) {
  return nilp(binding) || binding == Q<"undefined"> ||
         (symbolp(binding) && call(Q<"command-remapping">, {binding, Qnil, Qnil}) == Q<"undefined">);
}

static Value active_maps(Value first_event, Value second_event) {
  Value position = event_has_parameters(first_event) ? car(cdr(first_event)) : Qnil;
  if (symbolp(first_event) && !nilp(first_event) && event_has_parameters(second_event)) {
    Value start = car(cdr(second_event));
    if (consp(start) && first_event == car(cdr(start))) position = start;
  }
  return cons(Q<"keymap">, call(Q<"current-active-maps">, {Qt, position}));
}

struct KeyRemap {
  Value parent = Qnil, map = Qnil;
  int start = 0, end = 0;
};

static Value access_keymap_keyremap(Value map, Value key, Value prompt, bool do_funcall, int start, int end,
                                    Value* keybuf) {
  Value next = access_keymap_value(map, key, true, false);
  if (symbolp(next) && !nilp(next) && !nilp(call(Q<"fboundp">, {next}))) {
    Value fn = xsymbol(next)->function;
    if (stringp(fn) || vectorp(fn) || keymapp_value(fn)) next = call(Q<"autoload-do-load">, {fn, next, Qnil});
  }
  if (do_funcall && !nilp(call(Q<"functionp">, {next}))) {
    Value tem = next;
    Value remap = make_vector(end - start + 1, Qnil);
    for (int i = start; i <= end; ++i) xvector(remap)->items()[i - start] = keybuf[i];
    size_t depth = specpdl_depth();
    specbind(Q<"current-key-remap-sequence">, remap);
    try {
      next = call(next, {prompt});
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    if (!(nilp(next) || vectorp(next) || stringp(next)))
      xsignal2(Qerror, make_string_auto("Function returns invalid key sequence"), tem);
  }
  return next;
}

static bool keyremap_step(Value* keybuf, KeyRemap* fkey, int input, bool doit, int* diff, Value prompt) {
  int buf_start = fkey->start, buf_end = fkey->end;
  Value key = keybuf[fkey->end++];
  Value next = keymapp_value(fkey->parent)
                   ? access_keymap_keyremap(fkey->map, key, prompt, doit, buf_start, buf_end, keybuf)
                   : Qnil;
  if ((vectorp(next) || stringp(next)) && doit) {
    int len = int(xfixnum(length_value(next)));
    *diff = len - (fkey->end - fkey->start);
    if (READ_KEY_ELTS - input <= *diff) error("Key sequence too long");
    if (*diff < 0)
      for (int i = fkey->end; i < input; i++) keybuf[i + *diff] = keybuf[i];
    else if (*diff > 0)
      for (int i = input - 1; i >= fkey->end; i--) keybuf[i + *diff] = keybuf[i];
    for (int i = 0; i < len; i++) keybuf[fkey->start + i] = aref_value(next, make_fixnum(i));
    fkey->start = fkey->end += *diff;
    fkey->map = fkey->parent;
    return true;
  }
  fkey->map = get_keymap_value(next, false, true);
  if (!consp(fkey->map)) {
    fkey->end = ++fkey->start;
    fkey->map = fkey->parent;
  }
  return false;
}

static bool uppercasep(int64_t c) { return downcase_char(c) != c; }

// keyboard.c read_key_sequence. Returns the length; -1 for quit; 0 at the
// end of an executing macro.
static int read_key_sequence(Value* keybuf, Value prompt, bool dont_downcase_last, bool fix_current_buffer) {
  int t = 0;
  int64_t keys_start = this_command_key_count;
  this_single_command_key_start = keys_start;
  Value current_binding = Qnil;
  int first_unbound;
  int mock_input = 0;
  Value original_uppercase = Qnil;
  int original_uppercase_position = -1;
  bool shift_translated = false;
  GcRoot k1(current_binding), k2(original_uppercase);
  KeyRemap indec, fkey, keytran;
  GcRoot k3(indec.parent), k4(indec.map), k5(fkey.parent), k6(fkey.map), k7(keytran.parent), k8(keytran.map);
  // keyboard.c echo_prompt: what is being asked is in the echo area while the
  // keys are read (query-replace's "Query replacing a with b: (? for help)")
  if (stringp(prompt) && nilp(find_symbol_value(Q<"noninteractive">))) elispp::host().message(xstring(prompt)->sv());
  indec.map = indec.parent = var(Q<"input-decode-map">);
  fkey.map = fkey.parent = var(Q<"local-function-key-map">);
  keytran.map = keytran.parent = var(Q<"key-translation-map">);

  indec.start = indec.end = fkey.start = fkey.end = keytran.start = keytran.end = 0;

replay_sequence:
  first_unbound = READ_KEY_ELTS + 1;
  current_binding = active_maps(mock_input > 0 ? keybuf[0] : Qnil, mock_input > 1 ? keybuf[1] : Qnil);
  t = 0;
  this_command_key_count = keys_start;

  while (!nilp(current_binding) ? keymapp_value(current_binding) : (keytran.start < t)) {
    Value key;
    int64_t keys_local_start = this_command_key_count;
    if (t >= READ_KEY_ELTS) error("Key sequence too long");

    // If the keys we read were not bound but there are translations or
    // remaps in progress, keep going; otherwise restart at first_unbound.
    if (first_unbound < indec.start && first_unbound < fkey.start && first_unbound < keytran.start) {
      // The prefix upto first_unbound has no binding and has no
      // translation left to do either: throw away the rest.
      mock_input = first_unbound;
      goto replay_sequence;
    }

  replay_key:
    this_command_key_count = keys_local_start;
    if (t < mock_input) {
      key = keybuf[t];
      add_command_key(key);
    } else {
      key = read_char(true, -1.0);
      if (key == Qt) {
        // End of an executing keyboard macro.
        if (t == 0) return 0;
        return -1;
      }
      if (nilp(key)) return -1;
      if (fix_current_buffer && !nilp(call(Q<"window-live-p">, {call(Q<"selected-window">, {})}))) {
        Value wb = call(Q<"window-buffer">, {Qnil});
        if (!(wb == current_buffer_value()) && pvecp(wb, PVec::Buffer)) call(Q<"set-buffer">, {wb});
      }
      // The first key is looked up in the keymaps in force when it arrives:
      // a timer, a process filter or the host may have changed them (a mode
      // turned on) while this waited (keyboard.c replays the sequence when
      // the buffer changed under it; the maps can change without that).
      if (t == 0 && mock_input == 0) {
        GcRoot kk(key);
        current_binding = active_maps(key, Qnil);
      }
    }

    // Mouse events on a mode line / header line etc. get a fake prefix.
    if (event_has_parameters(key)) {
      Value kind = get(event_head(key), Q<"event-kind">);
      if (kind == Q<"mouse-click">) {
        Value posn = car(cdr(car(cdr(key))));
        if (symbolp(posn) && !nilp(posn) && t + 1 < READ_KEY_ELTS && !(t > 0 && keybuf[t - 1] == posn)) {
          keybuf[t] = posn;
          keybuf[t + 1] = key;
          mock_input = t + 2;
          goto replay_sequence;
        }
      }
    }

    {
      Value new_binding = follow_key(current_binding, key);
      if (!nilp(new_binding)) {
        first_unbound = std::max(t + 1, first_unbound);
      } else {
        first_unbound = std::min(t, first_unbound);
        Value head = event_head(key);
        if (symbolp(head)) {
          Value breakdown = parse_modifiers(head);
          int64_t modifiers = xfixnum(XCAR(XCDR(breakdown)));
          // Drags/double/triple clicks reduce to clicks; up/down events go.
          if (modifiers & (up_modifier | down_modifier | drag_modifier | double_modifier | triple_modifier)) {
            while (modifiers & (up_modifier | down_modifier | drag_modifier | double_modifier | triple_modifier)) {
              if (modifiers & triple_modifier) modifiers ^= (double_modifier | triple_modifier);
              else if (modifiers & double_modifier) modifiers &= ~double_modifier;
              else if (modifiers & drag_modifier) modifiers &= ~drag_modifier;
              else {
                // Drop this up/down event and read another.
                if (t < mock_input) mock_input = t;
                goto replay_key;
              }
              Value new_head = apply_modifiers(modifiers, XCAR(breakdown));
              Value new_click = cons(new_head, cdr(key));
              new_binding = follow_key(current_binding, new_click);
              if (!nilp(new_binding)) {
                key = new_click;
                break;
              }
            }
          }
        }
      }
      current_binding = new_binding;
    }

    keybuf[t++] = key;
    set_internal(Q<"last-nonmenu-event">, key);
    this_single_command_key_start = std::max<int64_t>(0, this_command_key_count - t);

    // input-decode-map
    while (indec.end < t) {
      int diff;
      if (keyremap_step(keybuf, &indec, std::max(t, mock_input), true, &diff, prompt)) {
        mock_input = diff + std::max(t, mock_input);
        goto replay_sequence;
      }
    }
    if (!keymapp_value(current_binding) && !test_undefined(current_binding) && indec.start >= t) {
      if (fkey.start < t) {
        fkey.start = fkey.end = t;
        fkey.map = fkey.parent;
      }
    } else {
      while (fkey.end < indec.start) {
        int diff;
        if (keyremap_step(keybuf, &fkey, std::max(t, mock_input), fkey.end + 1 == t && test_undefined(current_binding),
                          &diff, prompt)) {
          mock_input = diff + std::max(t, mock_input);
          indec.end += diff;
          indec.start += diff;
          goto replay_sequence;
        }
      }
    }
    while (keytran.end < fkey.start) {
      int diff;
      if (keyremap_step(keybuf, &keytran, std::max(t, mock_input), true, &diff, prompt)) {
        mock_input = diff + std::max(t, mock_input);
        indec.end += diff;
        indec.start += diff;
        fkey.end += diff;
        fkey.start += diff;
        goto replay_sequence;
      }
    }

    bool translate_upper = !nilp(var(Q<"translate-upper-case-key-bindings">));
    // An undefined upper-case letter falls back to its lower-case binding.
    if (nilp(current_binding) && keytran.start >= t && fixnump(key) && translate_upper) {
      int64_t k = xfixnum(key);
      Value new_key = Qnil;
      if (k & shift_modifier) {
        new_key = make_fixnum(k & ~shift_modifier);
      } else {
        int64_t base = k & ~CHAR_MODIFIER_BITS;
        if (base >= 0 && base <= 0x3FFFFF) {
          int64_t dc = downcase_char(base);
          if (dc != base) new_key = make_fixnum(dc | (k & CHAR_MODIFIER_BITS));
        }
      }
      if (!nilp(new_key)) {
        original_uppercase = key;
        original_uppercase_position = t - 1;
        keybuf[t - 1] = new_key;
        mock_input = std::max(t, mock_input);
        shift_translated = true;
        goto replay_sequence;
      }
    }
    if (nilp(current_binding) && help_char_p(event_head(key)) && t > 1) {
      read_key_sequence_cmd = var(Q<"prefix-help-command">);
      goto done;
    }
    if (nilp(current_binding) && keytran.start >= t) {
      Value breakdown = parse_modifiers(key);
      int64_t modifiers = consp(breakdown) ? xfixnum(XCAR(XCDR(breakdown))) : 0;
      if (translate_upper && ((modifiers & shift_modifier) ||
                              (fixnump(key) && uppercasep(xfixnum(key) & 0x3FFFFF)))) {
        Value new_key = (modifiers & shift_modifier)
                            ? apply_modifiers(modifiers & ~shift_modifier, XCAR(breakdown))
                            : make_fixnum(downcase_char(xfixnum(key) & 0x3FFFFF) | modifiers);
        original_uppercase = key;
        original_uppercase_position = t - 1;
        keybuf[t - 1] = new_key;
        mock_input = std::max(t, mock_input);
        fkey.start = fkey.end = 0;
        keytran.start = keytran.end = 0;
        shift_translated = true;
        goto replay_sequence;
      }
    }
  }
  read_key_sequence_cmd = current_binding;

done:
  read_key_sequence_remapped =
      symbolp(read_key_sequence_cmd) ? call(Q<"command-remapping">, {read_key_sequence_cmd, Qnil, Qnil}) : Qnil;
  if ((dont_downcase_last || nilp(current_binding)) && t > 0 && t - 1 == original_uppercase_position) {
    keybuf[t - 1] = original_uppercase;
    shift_translated = false;
  }
  if (shift_translated) set_internal(Q<"this-command-keys-shift-translated">, Qt);
  for (; t < mock_input; t++) add_command_key(keybuf[t]);
  return t;
}

static Value make_event_array(int n, Value* keys) {
  // A string if every event is a character (meta chars as 8-bit bytes).
  for (int i = 0; i < n; ++i) {
    if (!fixnump(keys[i])) goto vec;
    int64_t c = xfixnum(keys[i]);
    if (c & ~(int64_t(0x8000000) | 0x7f)) goto vec;
  }
  {
    std::string s;
    for (int i = 0; i < n; ++i) {
      int64_t c = xfixnum(keys[i]);
      s.push_back(char((c & 0x8000000) ? ((c & 0x7f) | 0x80) : c));
    }
    return make_unibyte_string(s);
  }
vec:
  Value v = make_vector(n, Qnil);
  for (int i = 0; i < n; ++i) xvector(v)->items()[i] = keys[i];
  return v;
}

static Value read_key_sequence_vs(Value prompt, Value continue_echo, Value dont_downcase_last, bool allow_string) {
  if (!nilp(prompt) && !stringp(prompt)) wrong_type(Qstringp, prompt);
  if (nilp(continue_echo)) {
    this_command_key_count = 0;
    this_single_command_key_start = 0;
  }
  Value keybuf[READ_KEY_ELTS];
  for (Value& v : keybuf) v = Qnil;
  GcVec roots;
  roots.assign(keybuf, keybuf + READ_KEY_ELTS);
  int i = read_key_sequence(keybuf, prompt, !nilp(dont_downcase_last), false);
  if (i == -1) xsignal0(Q<"quit">);
  if (allow_string) return make_event_array(i, keybuf);
  Value v = make_vector(i, Qnil);
  for (int k = 0; k < i; ++k) xvector(v)->items()[k] = keybuf[k];
  return v;
}

// ------------------------------------------------------------ command loop
static void safe_run_hooks(Value hook) {
  size_t depth = specpdl_depth();
  specbind(Q<"inhibit-quit">, Qt);
  try {
    // safe_run_hook_funcall: an erring function is removed from the hook.
    Value fns = var(hook);
    if (!nilp(fns)) {
      if (!consp(fns) || XCAR(fns) == Q<"lambda">) fns = list1(fns);
      GcRoot keep(fns);
      for (Value l = fns; consp(l); l = XCDR(l)) {
        Value fn = XCAR(l);
        if (fn == Qt) {
          Value g = default_value(hook);
          if (g == Qunbound || nilp(g)) continue;
          if (!consp(g) || XCAR(g) == Q<"lambda">) g = list1(g);
          for (Value gl = g; consp(gl); gl = XCDR(gl))
            if (!(XCAR(gl) == Qt)) try { call(XCAR(gl), {}); } catch (LispSignal& e) {
                Value err = e.err();
                GcRoot ke(err);
                call(Q<"message">, {make_string_auto("Error in %s (%S): %S"), hook, XCAR(gl), err});
                call(Q<"remove-hook">, {hook, XCAR(gl)});
              }
          continue;
        }
        try {
          call(fn, {});
        } catch (LispSignal& e) {
          Value err = e.err();
          GcRoot ke(err);
          call(Q<"message">, {make_string_auto("Error in %s (%S): %S"), hook, fn, err});
          call(Q<"remove-hook">, {hook, fn, Qt});
          call(Q<"remove-hook">, {hook, fn});
        }
      }
    }
  } catch (...) {
    unbind_to(depth);
    throw;
  }
  unbind_to(depth);
}

// keyboard.c command_loop_1; returns when an executing macro ends.
static void command_loop_1() {
  set_internal(Q<"prefix-arg">, Qnil);
  set_internal(Q<"last-prefix-arg">, Qnil);
  set_internal(Q<"deactivate-mark">, Qnil);
  this_command_key_count = 0;
  this_single_command_key_start = 0;
  if (!nilp(var(Q<"post-command-hook">))) safe_run_hooks(Q<"post-command-hook">);
  set_internal(Q<"last-command">, var(Q<"this-command">));
  set_internal(Q<"real-last-command">, var(Q<"real-this-command">));
  if (!consp(var(Q<"last-command-event">))) set_internal(Q<"last-repeatable-command">, var(Q<"real-this-command">));
  for (;;) {
    Value sw = call(Q<"selected-window">, {});
    Value wb = call(Q<"window-buffer">, {sw});
    if (pvecp(wb, PVec::Buffer) && !(wb == current_buffer_value())) call(Q<"set-buffer">, {wb});
    set_internal(Q<"deactivate-mark">, Qnil);
    set_internal(Q<"this-command">, Qnil);
    set_internal(Q<"real-this-command">, Qnil);
    set_internal(Q<"this-original-command">, Qnil);
    set_internal(Q<"this-command-keys-shift-translated">, Qnil);
    Value keybuf[READ_KEY_ELTS];
    for (Value& v : keybuf) v = Qnil;
    GcVec roots;
    roots.assign(keybuf, keybuf + READ_KEY_ELTS);
    int i = read_key_sequence(keybuf, Qnil, false, true);
    ++num_input_keys;
    if (i == 0) return;   // end of a keyboard macro
    if (i == -1) {
      this_command_key_count = 0;
      this_single_command_key_start = 0;
      continue;
    }
    set_internal(Q<"last-command-event">, keybuf[i - 1]);
    Value cmd = read_key_sequence_cmd;
    GcRoot kc(cmd);
    set_internal(Q<"disable-point-adjustment">, Qnil);
    set_internal(Q<"deactivate-mark">, Qnil);
    set_internal(Q<"this-original-command">, cmd);
    if (!nilp(read_key_sequence_remapped)) cmd = read_key_sequence_remapped;
    record_command_in_lossage(cmd);
    set_internal(Q<"this-command">, cmd);
    set_internal(Q<"real-this-command">, cmd);
    safe_run_hooks(Q<"pre-command-hook">);
    if (nilp(var(Q<"this-command">))) {
      call(Q<"undefined">, {});
    } else {
      // Undo boundaries for the previous command's changes.
      call(Q<"undo-auto--add-boundary">, {});
      // keyboard.c: point_before_last_command_or_undo, so the first change
      // records where point was when the command started (undo.c).
      extern void note_point_before_command();
      note_point_before_command();
      call(Q<"command-execute">, {var(Q<"this-command">)});
    }
    set_internal(Q<"last-prefix-arg">, var(Q<"current-prefix-arg">));
    safe_run_hooks(Q<"post-command-hook">);
    set_internal(Q<"last-command">, var(Q<"this-command">));
    set_internal(Q<"real-last-command">, var(Q<"real-this-command">));
    if (!consp(var(Q<"last-command-event">)))
      set_internal(Q<"last-repeatable-command">, var(Q<"real-this-command">));
    this_command_key_count = 0;
    this_single_command_key_start = 0;
    if (!nilp(var(Q<"deactivate-mark">)) && !nilp(var(Q<"mark-active">))) call(Q<"deactivate-mark">, {});
    finalize_kbd_macro_chars();
  }
}

// command_loop_2 with handlers (minibuffer-quit): errors print and the
// loop continues, unless running a macro, which errors abort.
static void command_loop_2_macro() {
  for (;;) {
    try {
      command_loop_1();
      return;
    } catch (LispSignal& e) {
      Value conds = get(e.sym, Qerror_conditions);
      if (nilp(memq_value(Q<"minibuffer-quit">, conds))) throw;
    }
  }
}

// keyboard.c cmd_error: report the error (command-error-function) and go
// back to reading commands. An error ends any executing keyboard macro.
static void cmd_error(Value data) {
  Value conds = get(car(data), Qerror_conditions);
  std::string macroerror;
  if (!nilp(var(Q<"executing-kbd-macro">))) {
    macroerror = executing_kbd_macro_iterations == 1
                     ? "After 1 kbd macro iteration: "
                     : "After " + std::to_string(executing_kbd_macro_iterations) + " kbd macro iterations: ";
  }
  if (nilp(memq_value(Q<"minibuffer-quit">, conds))) set_internal(Q<"executing-kbd-macro">, Qnil);
  else if (!nilp(var(Q<"defining-kbd-macro">))) finalize_kbd_macro_chars();
  size_t depth = specpdl_depth();
  specbind(Q<"standard-output">, Qt);
  specbind(Q<"standard-input">, Qt);
  Value cef = var(Q<"command-error-function">);
  try {
    if (!nilp(cef)) call(cef, {data, make_string_auto(macroerror), Qnil});
  } catch (...) {
    unbind_to(depth);
    throw;
  }
  unbind_to(depth);
  set_internal(Q<"prefix-arg">, Qnil);
  set_internal(Q<"last-prefix-arg">, Qnil);
}

// The command loop of a recursive edit: runs until a throw to `exit'.
void command_loop_level_run() {
  for (;;) {
    // keyboard.c command_loop_2: internal_condition_case (..., Qerror,
    // cmd_error). Registering the handler matters: handler-bind handlers
    // outside the command loop (ERT's) must not see errors it handles.
    HandlerState hs;
    handlers.push_back({Handler::CondCase, list2(Qerror, Qquit), Qnil});
    Value err = Qnil, eof_data = Qnil;
    bool eof = false;
    GcRoot ke(err), kd(eof_data);
    const auto ours = [](LispSignal& e) {
      Value conds = get(e.sym, Qerror_conditions);
      return !nilp(memq_value(Qerror, conds)) || !nilp(memq_value(Qquit, conds));
    };
    try {
      command_loop_1();
      hs.restore();
      // command_loop_1 returns at the end of a keyboard macro or EOF.
      return;
    } catch (LispSignal& e) {
      if (!ours(e)) {
        handlers.resize(hs.hand);
        throw;
      }
      err = e.err();
      eof = e.sym == Q<"end-of-file">;
      eof_data = e.data;
    } catch (...) {
      handlers.resize(hs.hand);
      throw;
    }
    // Unwind outside the catch clause (eval.c unwind_to_catch): an unwind form
    // that signals in its turn (calc-do's, with no Calculator buffer) is an
    // error of this loop too. Raised inside the clause it left the loop, the
    // recursive edit and every handler above: the editor was gone.
    for (;;) {
      try {
        hs.restore();
        break;
      } catch (LispSignal& e) {
        if (!ours(e)) {
          handlers.resize(hs.hand);
          throw;
        }
        err = e.err();
        eof = e.sym == Q<"end-of-file">;
        eof_data = e.data;
      }
    }
    // EOF on batch stdin can never recover: leave the loop.
    if (eof) xsignal(Q<"end-of-file">, eof_data);
    cmd_error(err);
  }
}

EL_INIT(init_commandloop) {
  staticpro(&read_key_sequence_cmd);
  staticpro(&read_key_sequence_remapped);
  defvar_lisp("executing-kbd-macro", Qnil);
  defvar_int("executing-kbd-macro-index", &executing_kbd_macro_index);
  defvar_int("num-input-keys", &num_input_keys);
  defvar_int("num-nonmacro-input-events", &num_nonmacro_input_events);
  defvar_lisp("last-kbd-macro", Qnil);
  defvar_lisp("defining-kbd-macro", Qnil);
  defvar_lisp("kbd-macro-termination-hook", Qnil);
  defvar_lisp("this-command-keys-shift-translated", Qnil);
  defvar_lisp("translate-upper-case-key-bindings", Qt);
  defvar_lisp("last-nonmenu-event", Qnil);
  defvar_lisp("current-key-remap-sequence", Qnil);
  defvar_lisp("pre-command-hook", Qnil);
  defvar_lisp("post-command-hook", Qnil);
  defvar_lisp("deactivate-mark", Qnil);
  defvar_lisp("disable-point-adjustment", Qnil);
  defvar_lisp("real-last-command", Qnil);
  defvar_lisp("last-repeatable-command", Qnil);
  extern void make_hook_buffer_local(Value sym);
  make_hook_buffer_local(Q<"pre-command-hook">);
  make_hook_buffer_local(Q<"post-command-hook">);

  DEFUN("read-key-sequence", (Value prompt, Opt<Value> continue_echo, Opt<Value> dont_downcase_last,
                              Opt<Value> can_return_switch_frame, Opt<Value> cmd_loop,
                              Opt<Value> disable_text_conversion) -> Value {
    return read_key_sequence_vs(prompt, continue_echo.value_or(Qnil), dont_downcase_last.value_or(Qnil), true);
  });
  DEFUN("read-key-sequence-vector", (Value prompt, Opt<Value> continue_echo, Opt<Value> dont_downcase_last,
                                     Opt<Value> can_return_switch_frame, Opt<Value> cmd_loop,
                                     Opt<Value> disable_text_conversion) -> Value {
    return read_key_sequence_vs(prompt, continue_echo.value_or(Qnil), dont_downcase_last.value_or(Qnil), false);
  });
  DEFUN("this-command-keys", () -> Value {
    Value v = this_command_keys_vector(0, this_command_key_count);
    int n = int(xvector(v)->size);
    return make_event_array(n, xvector(v)->items());
  });
  DEFUN("this-command-keys-vector", () -> Value { return this_command_keys_vector(0, this_command_key_count); });
  DEFUN("this-single-command-keys", () -> Value {
    return this_command_keys_vector(this_single_command_key_start, this_command_key_count);
  });
  DEFUN("this-single-command-raw-keys", () -> Value {
    return this_command_keys_vector(this_single_command_key_start, this_command_key_count);
  });
  DEFUN("set--this-command-keys", (Value keys) -> Value {
    if (!stringp(keys)) wrong_type(Qstringp, keys);
    this_command_key_count = 0;
    this_single_command_key_start = 0;
    std::vector<int64_t> cs = string_to_chars(keys);
    for (size_t k = 0; k < cs.size(); ++k) {
      int64_t c = cs[k];
      if (k == 0 && c == 0xf8 && cs.size() > 1) c = 'x' | meta_modifier;
      add_command_key(make_fixnum(c));
    }
    return Qnil;
  });
  DEFUN("clear-this-command-keys-placeholder", () -> Value { return Qnil; });

  // ---------------------------------------------------------- macros.c
  DEFUN("start-kbd-macro", (Value append, Opt<Value> no_exec) -> Value {
    if (!nilp(var(Q<"defining-kbd-macro">))) error("Already defining kbd macro");
    if (nilp(append)) {
      kbd_macro_start(Qnil);
      set_internal(Q<"last-kbd-macro">, Qnil);
      call(Q<"message">, {make_string_auto("Defining kbd macro...")});
    } else {
      Value last = var(Q<"last-kbd-macro">);
      if (!(nilp(last) || stringp(last) || vectorp(last))) wrong_type(Q<"arrayp">, last);
      kbd_macro_start(last);
      if (!no_exec || nilp(*no_exec)) call(Q<"execute-kbd-macro">, {last, make_fixnum(1), Qnil});
      call(Q<"message">, {make_string_auto("Appending to kbd macro...")});
    }
    set_internal(Q<"defining-kbd-macro">, Qt);
    return Qnil;
  });
  DEFUN("end-kbd-macro", (Opt<Value> repeat, Opt<Value> loopfunc) -> Value {
    if (nilp(var(Q<"defining-kbd-macro">))) error("Not defining kbd macro");
    Value r = repeat ? call(Q<"prefix-numeric-value">, {*repeat}) : make_fixnum(1);
    set_internal(Q<"defining-kbd-macro">, Qnil);
    set_internal(Q<"last-kbd-macro">, kbd_macro_finish());
    call(Q<"message">, {make_string_auto("Keyboard macro defined")});
    int64_t n = xfixnum(r);
    if (n == 0) call(Q<"execute-kbd-macro">, {var(Q<"last-kbd-macro">), r, loopfunc.value_or(Qnil)});
    else if (n > 1) call(Q<"execute-kbd-macro">, {var(Q<"last-kbd-macro">), make_fixnum(n - 1), loopfunc.value_or(Qnil)});
    return Qnil;
  });
  DEFUN("cancel-kbd-macro-events", () -> Value {
    cancel_kbd_macro_events();
    return Qnil;
  });
  DEFUN("store-kbd-macro-event", (Value event) -> Value {
    extern void store_kbd_macro_char(Value c);
    store_kbd_macro_char(event);
    return Qnil;
  });
  DEFUN("call-last-kbd-macro", (Opt<Value> prefix, Opt<Value> loopfunc) -> Value {
    // Don't interfere with recognition of the previous command from
    // before this macro started.
    set_internal(Q<"this-command">, var(Q<"last-command">));
    if (!nilp(var(Q<"defining-kbd-macro">))) error("Can't execute anonymous macro while defining one");
    if (nilp(var(Q<"last-kbd-macro">))) error("No kbd macro has been defined");
    call(Q<"execute-kbd-macro">, {var(Q<"last-kbd-macro">), prefix.value_or(Qnil), loopfunc.value_or(Qnil)});
    set_internal(Q<"this-command">, var(Q<"last-command">));
    return Qnil;
  });
  DEFUN("execute-kbd-macro", (Value macro, Opt<Value> count, Opt<Value> loopfunc) -> Value {
    int64_t repeat = 1;
    executing_kbd_macro_iterations = 0;
    if (count && !nilp(*count)) repeat = xfixnum(call(Q<"prefix-numeric-value">, {*count}));
    Value final = indirect_function(macro);
    if (!stringp(final) && !vectorp(final)) error("Keyboard macros must be strings or vectors");
    GcRoot kf(final);
    Value saved_macro = var(Q<"executing-kbd-macro">);
    int64_t saved_index = executing_kbd_macro_index;
    Value saved_rtc = var(Q<"real-this-command">);
    GcRoot k1(saved_macro), k2(saved_rtc);
    auto pop_kbd_macro = [&] {
      set_internal(Q<"executing-kbd-macro">, saved_macro);
      executing_kbd_macro_index = saved_index;
      set_internal(Q<"real-this-command">, saved_rtc);
      call(Q<"run-hooks">, {Q<"kbd-macro-termination-hook">});
    };
    int64_t success_count = 0;
    try {
      do {
        set_internal(Q<"executing-kbd-macro">, final);
        executing_kbd_macro_index = 0;
        set_internal(Q<"prefix-arg">, Qnil);
        if (loopfunc && !nilp(*loopfunc) && nilp(call(*loopfunc, {}))) break;
        command_loop_2_macro();
        executing_kbd_macro_iterations = ++success_count;
      } while (--repeat && (stringp(var(Q<"executing-kbd-macro">)) || vectorp(var(Q<"executing-kbd-macro">))));
    } catch (...) {
      pop_kbd_macro();
      throw;
    }
    pop_kbd_macro();
    return Qnil;
  });
}

}  // namespace el
