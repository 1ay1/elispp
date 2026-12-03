// editor/minibuf.cpp — minibuffer input (minibuf.c) and recursive editing
// (keyboard.c recursive-edit, command_loop).
//
// read_minibuf creates ` *Minibuf-N*', inserts the prompt as a read-only
// field, shows it in the frame's minibuffer window and runs a recursive
// command loop until `exit-minibuffer' throws to `exit'. In batch Emacs
// without an executing keyboard macro, input is read from stdin instead
// (read_minibuf_noninteractive) — exactly the two code paths of minibuf.c.
#include <algorithm>
#include <cstdio>
#include <string>
#include "editor/buffer.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

void command_loop_level_run();   // forward
Value read_stdin_line();         // io/load.cpp: nil at EOF
int64_t downcase_char(int64_t c);

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static Value var(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}

static Value minibuffer_list = Qnil;        // index = depth
static Value command_loop_level_list = Qnil;
static int64_t minibuf_level = 0;
Value minibuf_selected_window = Qnil;   // staticpro'd in init_minibuf
int64_t command_loop_level = 0;
static Value minibuf_prompt = Qnil;
static int64_t minibuf_prompt_width = 0;
static Value minibuf_save_list = Qnil;

static Value nthcdr(int64_t n, Value l) {
  for (; n > 0 && consp(l); --n) l = XCDR(l);
  return n > 0 ? Qnil : l;
}
static Value nth_minibuffer(int64_t depth) { return car(nthcdr(depth, minibuffer_list)); }

static void set_minibuffer_mode(Value buf, int64_t depth) {
  Value saved = current_buffer_value();
  GcRoot ks(saved);
  call(Q<"set-buffer">, {buf});
  try {
    if (depth > 0) {
      if (!nilp(call(Q<"fboundp">, {Q<"minibuffer-mode">}))) call(Q<"minibuffer-mode">, {});
    } else {
      if (!nilp(call(Q<"fboundp">, {Q<"minibuffer-inactive-mode">}))) call(Q<"minibuffer-inactive-mode">, {});
      else call(Q<"kill-all-local-variables">, {});
    }
  } catch (...) {
    if (native_of<BufferObj>(saved)->live) call(Q<"set-buffer">, {saved});
    throw;
  }
  if (native_of<BufferObj>(saved)->live) call(Q<"set-buffer">, {saved});
}

static Value nconc_one(Value list, Value tail) {
  if (!consp(list)) return tail;
  Value t = list;
  while (consp(XCDR(t))) t = XCDR(t);
  xcons(t)->cdr = tail;
  return list;
}

static Value get_minibuffer(int64_t depth) {
  Value tail = nthcdr(depth, minibuffer_list);
  Value cll_tail = nthcdr(depth, command_loop_level_list);
  if (nilp(tail)) {
    tail = list1(Qnil);
    minibuffer_list = nconc_one(minibuffer_list, tail);
    cll_tail = list1(Qnil);
    command_loop_level_list = nconc_one(command_loop_level_list, cll_tail);
  }
  xcons(cll_tail)->car = make_fixnum(depth ? command_loop_level : 0);
  Value buf = XCAR(tail);
  if (nilp(buf) || !native_of<BufferObj>(buf)->live) {
    std::string name = " *Minibuf-" + std::to_string(depth) + "*";
    buf = call(Q<"get-buffer-create">, {make_string_auto(name), Qnil});
    xcons(tail)->car = buf;
    call(Q<"buffer-enable-undo">, {buf});
  } else {
    Value saved = current_buffer_value();
    GcRoot ks(saved);
    call(Q<"set-buffer">, {buf});
    call(Q<"delete-all-overlays">, {});
    call(Q<"kill-all-local-variables">, {});
    call(Q<"set-buffer">, {saved});
  }
  return buf;
}

static bool live_minibuffer_p(Value buffer) {
  if (buffer == car(minibuffer_list)) return false;
  Value tem = cdr(minibuffer_list);
  for (int64_t i = 1; i <= minibuf_level; i++, tem = cdr(tem))
    if (car(tem) == buffer) return true;
  return false;
}

static int64_t this_minibuffer_depth(Value buffer) {
  if (nilp(buffer)) buffer = current_buffer_value();
  Value bufs = cdr(minibuffer_list);
  for (int64_t i = 1; i <= minibuf_level; i++, bufs = cdr(bufs))
    if (car(bufs) == buffer) return i;
  return 0;
}

static int64_t minibuf_c_loop_level(int64_t depth) {
  Value cll = car(nthcdr(depth, command_loop_level_list));
  return fixnump(cll) ? xfixnum(cll) : 0;
}

static Value minibuffer_prompt_end() {
  BufferObj* b = current_buffer();
  Value beg = make_fixnum(b->begv);
  if (nilp(memq_value(current_buffer_value(), minibuffer_list))) return beg;
  Value end = call(Q<"field-end">, {beg, Qnil, Qnil});
  if (xfixnum(end) == b->zv && nilp(call(Q<"get-char-property">, {beg, Q<"field">, Qnil}))) return beg;
  return end;
}

static Value string_to_object(Value val, Value defalt) {
  if (stringp(val) && xstring(val)->size == 0) {
    if (stringp(defalt)) val = defalt;
    else if (consp(defalt) && stringp(XCAR(defalt))) val = XCAR(defalt);
  }
  Value expr_and_pos = call(Q<"read-from-string">, {val, Qnil, Qnil});
  int64_t pos = xfixnum(cdr(expr_and_pos));
  std::vector<int64_t> cs = string_to_chars(val);
  for (size_t i = size_t(pos); i < cs.size(); ++i)
    if (cs[i] != ' ' && cs[i] != '\t' && cs[i] != '\n')
      xsignal1(Qinvalid_read_syntax, make_string_auto("Trailing garbage following expression"));
  return car(expr_and_pos);
}

static Value read_minibuf_noninteractive(Value prompt, bool expflag, Value defalt) {
  std::fwrite(xstring(prompt)->data, 1, size_t(xstring(prompt)->nbytes()), stdout);
  std::fflush(stdout);
  Value line = read_stdin_line();
  if (nilp(line)) xsignal1(Q<"end-of-file">, make_string_auto("Error reading from stdin"));
  if (expflag) line = string_to_object(line, consp(defalt) ? XCAR(defalt) : defalt);
  return line;
}

// keyboard.c recursive_edit_1 / command_loop at command_loop_level > 0:
// run the command loop until something throws to `exit'.
static Value recursive_edit_1() {
  size_t depth = specpdl_depth();
  if (command_loop_level > 0) {
    specbind(Q<"standard-output">, Qt);
    specbind(Q<"standard-input">, Qt);
    specbind(Q<"symbols-with-pos-enabled">, Qnil);
    specbind(Q<"print-symbols-bare">, Qnil);
  }
  specbind(Q<"inhibit-redisplay">, Qnil);
  // Changes in the recursive edit must not add undo boundaries to buffers
  // changed before it (bug#23632).
  specbind(Q<"undo-auto--undoably-changed-buffers">, Qnil);
  Value val = Qnil;
  HandlerState st;
  handlers.push_back({Handler::Catch, Q<"exit">, Qnil});
  try {
    command_loop_level_run();
    handlers.resize(st.hand);
  } catch (LispThrow& t) {
    if (!(t.tag == Q<"exit">)) throw;
    st.restore();
    val = t.value;
  }
  unbind_to(depth);
  // A string thrown to `exit' is an error message; t means quit.
  if (stringp(val)) xsignal1(Qerror, val);
  if (!nilp(val)) xsignal0(Q<"quit">);
  return Qnil;
}

static Value read_minibuf(Value map, Value initial, Value prompt, bool expflag, Value histvar, Value histpos,
                          Value defalt, bool allow_props, bool inherit_input_method) {
  size_t count = specpdl_depth();
  int64_t pos = 0;
  specbind(Q<"minibuffer-default">, defalt);
  specbind(Q<"inhibit-read-only">, Qnil);
  specbind(Q<"current-minibuffer-command">, var(Q<"this-command">));
  specbind(Q<"minibuffer-completing-file-name">, var(Q<"minibuffer-completing-file-name">));
  if (var(Q<"minibuffer-completing-file-name">) == Q<"lambda">) set_internal(Q<"minibuffer-completing-file-name">, Qnil);

  if (!nilp(initial)) {
    if (consp(initial)) {
      Value backup_n = XCDR(initial);
      initial = XCAR(initial);
      if (!stringp(initial)) wrong_type(Qstringp, initial);
      if (!nilp(backup_n)) {
        if (!fixnump(backup_n)) wrong_type(Q<"fixnump">, backup_n);
        int64_t len = xstring(initial)->size;
        pos = xfixnum(backup_n) < 1 ? -len : xfixnum(backup_n) - 1 - len;
      }
    } else if (!stringp(initial)) {
      wrong_type(Qstringp, initial);
    }
  }
  Value ambient_dir = var(Q<"default-directory">);
  Value input_method = Qnil, enable_multibyte = Qnil;
  if (!stringp(prompt)) prompt = make_unibyte_string("");
  GcRoot k1(map), k2(initial), k3(prompt), k4(histvar), k5(histpos), k6(defalt), k7(ambient_dir);

  if (nilp(var(Q<"enable-recursive-minibuffers">)) && minibuf_level > 0) {
    Value str = make_string_auto("Command attempted to use minibuffer while in minibuffer");
    if (call(Q<"selected-window">, {}) == call(Q<"minibuffer-window">, {}))
      xsignal1(Quser_error, str);
    lisp_throw(Q<"exit">, str);
  }

  if (!nilp(var(Q<"noninteractive">)) && nilp(var(Q<"executing-kbd-macro">))) {
    Value v = read_minibuf_noninteractive(prompt, expflag, defalt);
    unbind_to(count);
    return v;
  }

  Value calling_frame = call(Q<"selected-frame">, {});
  Value calling_window = call(Q<"selected-window">, {});
  GcRoot k8(calling_frame), k9(calling_window);
  // minibuf.c: the window the outermost minibuffer was entered from
  // (minibuffer-selected-window), kept through nested minibuffers
  if (minibuf_level == 0 && nilp(call(Q<"window-minibuffer-p">, {calling_window}))) minibuf_selected_window = calling_window;
  Value minibuffer = get_minibuffer(minibuf_level + 1);
  GcRoot k10(minibuffer);
  minibuf_level++;
  Value minibuf_window = call(Q<"minibuffer-window">, {});
  GcRoot k11(minibuf_window);

  // Save state restored by read_minibuf_unwind.
  minibuf_save_list = cons(var(Q<"overriding-local-map">),
                           cons(minibuf_window, cons(calling_frame, cons(calling_window, minibuf_save_list))));
  minibuf_save_list =
      cons(minibuf_prompt,
           cons(make_fixnum(minibuf_prompt_width),
                cons(var(Q<"help-form">), cons(var(Q<"current-prefix-arg">),
                                               cons(var(Q<"minibuffer-history-position">),
                                                    cons(var(Q<"minibuffer-history-variable">), minibuf_save_list))))));
  minibuf_save_list = cons(call(Q<"this-command-keys-vector">, {}), minibuf_save_list);

  Value saved_buffer = current_buffer_value();
  Value wconfig = !nilp(var(Q<"read-minibuffer-restore-windows">)) ? call(Q<"current-window-configuration">, {}) : Qnil;
  GcRoot k12(saved_buffer), k13(wconfig);

  auto unwind = [&] {
    // run_exit_minibuf_hook
    try {
      Value sb = current_buffer_value();
      GcRoot ksb(sb);
      if (native_of<BufferObj>(minibuffer)->live) call(Q<"set-buffer">, {minibuffer});
      call(Q<"run-hooks">, {Q<"minibuffer-exit-hook">});
      if (native_of<BufferObj>(sb)->live) call(Q<"set-buffer">, {sb});
    } catch (LispSignal&) {
    }
    // read_minibuf_unwind
    Value expired = nth_minibuffer(minibuf_level);
    if (native_of<BufferObj>(expired)->live) call(Q<"set-buffer">, {expired});
    minibuf_level--;
    if (minibuf_level == 0) minibuf_selected_window = Qnil;
    extern int64_t this_command_key_count;
    Value key_vec = car(minibuf_save_list);
    minibuf_save_list = cdr(minibuf_save_list);
    minibuf_prompt = car(minibuf_save_list);
    minibuf_save_list = cdr(minibuf_save_list);
    minibuf_prompt_width = xfixnum(car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    set_internal(Q<"help-form">, car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    set_internal(Q<"current-prefix-arg">, car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    set_internal(Q<"minibuffer-history-position">, car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    set_internal(Q<"minibuffer-history-variable">, car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    set_internal(Q<"overriding-local-map">, car(minibuf_save_list));
    minibuf_save_list = cdr(minibuf_save_list);
    minibuf_save_list = cdr(minibuf_save_list);   // mini window
    Value cframe = car(minibuf_save_list);
    minibuf_save_list = cdr(minibuf_save_list);
    Value cwindow = car(minibuf_save_list);
    minibuf_save_list = cdr(minibuf_save_list);
    extern void add_command_key(Value key);
    this_command_key_count = 0;
    for (int64_t i = 0; vectorp(key_vec) && i < int64_t(xvector(key_vec)->size); ++i) add_command_key(xvector(key_vec)->items()[i]);
    {
      size_t d2 = specpdl_depth();
      specbind(Q<"inhibit-read-only">, Qt);
      specbind(Q<"inhibit-modification-hooks">, Qt);
      Value old_dm = var(Q<"deactivate-mark">);
      if (native_of<BufferObj>(expired)->live) call(Q<"erase-buffer">, {});
      set_internal(Q<"deactivate-mark">, old_dm);
      unbind_to(d2);
    }
    if (!nilp(call(Q<"fboundp">, {Q<"minibuffer-inactive-mode">}))) call(Q<"minibuffer-inactive-mode">, {});
    // minibuffer_unwind: show the next less nested minibuffer (or Minibuf-0).
    Value mw = call(Q<"minibuffer-window">, {});
    if (!nilp(call(Q<"window-live-p">, {mw}))) {
      Value next = minibuf_level > 0 ? nth_minibuffer(minibuf_level) : nth_minibuffer(0);
      if (pvecp(next, PVec::Buffer) && native_of<BufferObj>(next)->live) call(Q<"set-window-buffer">, {mw, next});
    }
    if (!nilp(wconfig)) call(Q<"set-window-configuration">, {wconfig, Qt, Qt});
    else if (!nilp(call(Q<"window-live-p">, {cwindow}))) call(Q<"select-window">, {cwindow});
    (void)cframe;
    if (native_of<BufferObj>(saved_buffer)->live) call(Q<"set-buffer">, {saved_buffer});
  };

  Value val;
  Value histstring;
  GcRoot k14(val), k15(histstring);
  try {
    minibuf_prompt_width = 0;
    minibuf_prompt = call(Q<"copy-sequence">, {prompt});
    set_internal(Q<"minibuffer-history-position">, histpos);
    set_internal(Q<"minibuffer-history-variable">, histvar);
    set_internal(Q<"help-form">, var(Q<"minibuffer-help-form">));
    if (!nilp(var(Q<"minibuffer-completing-file-name">))) set_internal(Q<"minibuffer-completing-file-name">, Q<"lambda">);
    if (find_symbol_value(histvar) == Qunbound) call(Q<"set">, {histvar, Qnil});
    if (inherit_input_method) {
      input_method = var(Q<"current-input-method">);
      enable_multibyte = var(Q<"enable-multibyte-characters">);
    }
    set_minibuffer_mode(minibuffer, minibuf_level);
    call(Q<"set-buffer">, {minibuffer});
    call(Q<"set">, {Q<"truncate-lines">, Qnil});
    if (stringp(ambient_dir)) call(Q<"set">, {Q<"default-directory">, ambient_dir});
    set_internal(Q<"minibuffer-scroll-window">, calling_window);
    set_minibuffer_mode(nth_minibuffer(0), 0);
    if (!nilp(call(Q<"window-live-p">, {minibuf_window}))) {
      call(Q<"set-window-buffer">, {minibuf_window, minibuffer});
      call(Q<"select-window">, {minibuf_window, Qnil});
    }
    {
      size_t d1 = specpdl_depth();
      specbind(Q<"inhibit-read-only">, Qt);
      specbind(Q<"inhibit-modification-hooks">, Qt);
      call(Q<"erase-buffer">, {});
      call(Q<"set-buffer-multibyte">, {inherit_input_method ? enable_multibyte : Qt});
      call(Q<"insert">, {minibuf_prompt});
      BufferObj* b = current_buffer();
      if (b->pt > 1) {
        Value beg = make_fixnum(1), end = make_fixnum(b->pt);
        call(Q<"put-text-property">, {beg, end, Q<"front-sticky">, Qt, Qnil});
        call(Q<"put-text-property">, {beg, end, Q<"rear-nonsticky">, Qt, Qnil});
        call(Q<"put-text-property">, {beg, end, Q<"field">, Qt, Qnil});
        for (Value l = var(Q<"minibuffer-prompt-properties">); consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
          Value key = XCAR(l), v = XCAR(XCDR(l));
          if (key == Q<"face">) call(Q<"add-face-text-property">, {beg, end, v, Qt, Qnil});
          else call(Q<"put-text-property">, {beg, end, key, v, Qnil});
        }
      }
      unbind_to(d1);
    }
    minibuf_prompt_width = xfixnum(call(Q<"current-column">, {}));
    if (!nilp(initial)) {
      call(Q<"insert">, {initial});
      call(Q<"forward-char">, {make_fixnum(pos)});
    }
    current_buffer()->keymap = map;
    if (stringp(input_method) && !nilp(call(Q<"fboundp">, {Q<"activate-input-method">})))
      call(Q<"activate-input-method">, {input_method});
    call(Q<"run-hooks">, {Q<"minibuffer-setup-hook">});
    call(Q<"set">, {Q<"buffer-undo-list">, Qnil});
    recursive_edit_1();
    call(Q<"set-buffer">, {minibuffer});
    if (allow_props || !nilp(var(Q<"minibuffer-allow-text-properties">)))
      val = call(Q<"minibuffer-contents">, {});
    else
      val = call(Q<"minibuffer-contents-no-properties">, {});
    if (xstring(val)->size != 0) histstring = val;
    else if (stringp(defalt)) histstring = defalt;
    else if (consp(defalt) && stringp(XCAR(defalt))) histstring = XCAR(defalt);
    else histstring = Qnil;
  } catch (...) {
    unwind();
    unbind_to(count);
    throw;
  }
  unwind();
  unbind_to(count);
  if (!nilp(var(Q<"history-add-new-input">)) && !nilp(histstring)) call(Q<"add-to-history">, {histvar, histstring});
  if (expflag) val = string_to_object(val, defalt);
  return val;
}

static void barf_if_interaction_inhibited() {
  if (!nilp(var(Q<"inhibit-interaction">))) xsignal0(Q<"inhibited-interaction">);
}

EL_INIT_PRIO(init_minibuf, 300) {
  // minibuf.c / fileio.c / coding.c set these with Fset (bound, not
  // special).
  for (const char* v : {"coding-system-history", "yes-or-no-p-history", "custom-variable-history",
                        "buffer-name-history"})
    if (find_symbol_value(intern(v)) == Qunbound) set_default(intern(v), Qnil);
  staticpro(&minibuffer_list);
  staticpro(&command_loop_level_list);
  staticpro(&minibuf_prompt);
  staticpro(&minibuf_save_list);
  defvar_lisp("minibuffer-scroll-window", Qnil);
  defvar_lisp("minibuffer-default", Qnil);
  defvar_lisp("current-minibuffer-command", Qnil);
  defvar_lisp("minibuffer-completing-file-name", Qnil);
  defvar_lisp("minibuffer-prompt-properties", list2(Q<"read-only">, Qt));
  get_minibuffer(0);

  DEFUN("recursive-edit", () -> Value {
    command_loop_level++;
    struct Dec { ~Dec() { --command_loop_level; } } dec;
    Value buf = current_buffer_value();
    GcRoot kb(buf);
    Value sw = call(Q<"selected-window">, {});
    Value wb = call(Q<"window-buffer">, {sw});
    // If the current buffer isn't the selected window's, restore it after.
    bool restore = !(wb == buf);
    try {
      recursive_edit_1();
    } catch (...) {
      if (restore && native_of<BufferObj>(buf)->live) call(Q<"set-buffer">, {buf});
      throw;
    }
    if (restore && native_of<BufferObj>(buf)->live) call(Q<"set-buffer">, {buf});
    return Qnil;
  });
  DEFUN("recursion-depth", () -> int64_t { return command_loop_level + minibuf_level; });
  DEFUN("exit-recursive-edit", () -> Value {
    if (command_loop_level > 0 || minibuf_level > 0) lisp_throw(Q<"exit">, Qnil);
    xsignal1(Quser_error, make_string_auto("No recursive edit is in progress"));
  });
  DEFUN("abort-recursive-edit", () -> Value {
    if (command_loop_level > 0 || minibuf_level > 0) lisp_throw(Q<"exit">, Qt);
    xsignal1(Quser_error, make_string_auto("No recursive edit is in progress"));
  });
  DEFUN("minibufferp", (Opt<Value> buffer, Opt<Value> live) -> bool {
    Value b = buffer.value_or(Qnil);
    if (nilp(b)) b = current_buffer_value();
    else if (stringp(b)) b = call(Q<"get-buffer">, {b});
    else if (!pvecp(b, PVec::Buffer)) wrong_type(Q<"bufferp">, b);
    return (!live || nilp(*live)) ? !nilp(memq_value(b, minibuffer_list)) : live_minibuffer_p(b);
  });
  DEFUN("innermost-minibuffer-p", (Opt<Value> buffer) -> bool {
    Value b = buffer && !nilp(*buffer) ? *buffer : current_buffer_value();
    return b == car(nthcdr(minibuf_level, minibuffer_list));
  });
  DEFUN("minibuffer-innermost-command-loop-p", (Opt<Value> buffer) -> bool {
    Value b = buffer && !nilp(*buffer) ? *buffer : current_buffer_value();
    int64_t depth = this_minibuffer_depth(b);
    return depth && minibuf_c_loop_level(depth) == command_loop_level;
  });
  DEFUN("abort-minibuffers", () -> Value {
    int64_t depth = this_minibuffer_depth(Qnil);
    if (!depth) error("Not in a minibuffer");
    if (!(minibuf_c_loop_level(depth) == command_loop_level)) error("Not in most nested command loop");
    if (depth < minibuf_level) {
      Value n = make_fixnum(minibuf_level - depth + 1);
      if (!nilp(call(Q<"yes-or-no-p">, {call(Q<"format">, {make_string_auto("Abort %s minibuffer levels? "), n})})))
        call(Q<"minibuffer-quit-recursive-edit">, {n});
    } else {
      call(Q<"minibuffer-quit-recursive-edit">, {});
    }
    return Qnil;
  });
  DEFUN("minibuffer-prompt-end", () -> Value { return minibuffer_prompt_end(); });
  DEFUN("minibuffer-contents", () -> Value {
    return call(Q<"buffer-substring">, {minibuffer_prompt_end(), make_fixnum(current_buffer()->zv)});
  });
  DEFUN("minibuffer-contents-no-properties", () -> Value {
    return call(Q<"buffer-substring-no-properties">, {minibuffer_prompt_end(), make_fixnum(current_buffer()->zv)});
  });
  DEFUN("minibuffer-depth", () -> int64_t { return minibuf_level; });
  staticpro(&minibuf_selected_window);
  DEFUN("minibuffer-selected-window", () -> Value {
    return minibuf_level > 0 && !nilp(call(Q<"window-live-p">, {minibuf_selected_window})) ? minibuf_selected_window : Qnil;
  });
  DEFUN("minibuffer-prompt", () -> Value { return nilp(minibuf_prompt) ? Qnil : call(Q<"copy-sequence">, {minibuf_prompt}); });
  DEFUN("active-minibuffer-window", () -> Value {
    if (!minibuf_level) return Qnil;
    return call(Q<"minibuffer-window">, {});
  });
  DEFUN("set-minibuffer-window", (Value window) -> Value {
    if (nilp(call(Q<"windowp">, {window}))) wrong_type(Q<"windowp">, window);
    if (nilp(call(Q<"window-minibuffer-p">, {window}))) error("Window is not a minibuffer window");
    return window;
  });
  DEFUN("read-from-minibuffer", (Value prompt, Opt<Value> initial_contents, Opt<Value> keymap, Opt<Value> read,
                                 Opt<Value> hist, Opt<Value> default_value, Opt<Value> inherit_input_method) -> Value {
    barf_if_interaction_inhibited();
    if (!stringp(prompt)) wrong_type(Qstringp, prompt);
    Value map = keymap && !nilp(*keymap) ? call(Q<"keymap--get-keyelt">, {*keymap, Qnil}) : var(Q<"minibuffer-local-map">);
    if (keymap && !nilp(*keymap) && nilp(call(Q<"keymapp">, {map}))) wrong_type(Q<"keymapp">, *keymap);
    Value h = hist.value_or(Qnil);
    Value histvar, histpos;
    if (symbolp(h)) {
      histvar = h;
      histpos = Qnil;
    } else {
      histvar = car(h);
      histpos = cdr(h);
    }
    if (nilp(histvar)) histvar = Q<"minibuffer-history">;
    if (nilp(histpos)) histpos = make_fixnum(0);
    return read_minibuf(map, initial_contents.value_or(Qnil), prompt, read && !nilp(*read), histvar, histpos,
                        default_value.value_or(Qnil), !nilp(var(Q<"minibuffer-allow-text-properties">)),
                        inherit_input_method && !nilp(*inherit_input_method));
  });
  DEFUN("read-string", (Value prompt, Opt<Value> initial_input, Opt<Value> history, Opt<Value> default_value,
                        Opt<Value> inherit_input_method) -> Value {
    size_t depth = specpdl_depth();
    specbind(Q<"minibuffer-completion-table">, Qnil);
    Value dv = default_value.value_or(Qnil);
    Value val;
    try {
      val = call(Q<"read-from-minibuffer">, {prompt, initial_input.value_or(Qnil), Qnil, Qnil, history.value_or(Qnil),
                                             dv, inherit_input_method.value_or(Qnil)});
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    if (stringp(val) && xstring(val)->size == 0 && !nilp(dv)) val = consp(dv) ? XCAR(dv) : dv;
    return val;
  });
  DEFUN("read-command", (Value prompt, Opt<Value> default_value) -> Value {
    Value d = default_value.value_or(Qnil);
    Value ds = nilp(d) ? Qnil : symbolp(d) ? xsymbol(d)->name : d;
    Value name = call(Q<"completing-read">, {prompt, var(Q<"obarray">), Q<"commandp">, Qt, Qnil, Qnil, ds, Qnil});
    return nilp(name) ? name : call(Q<"intern">, {name});
  });
  DEFUN("read-variable", (Value prompt, Opt<Value> default_value) -> Value {
    Value d = default_value.value_or(Qnil);
    Value ds = nilp(d) ? Qnil : symbolp(d) ? xsymbol(d)->name : d;
    Value name = call(Q<"completing-read">, {prompt, var(Q<"obarray">), Q<"custom-variable-p">, Qt, Qnil,
                                            Q<"custom-variable-history">, ds, Qnil});
    return nilp(name) ? name : call(Q<"intern">, {name});
  });
  DEFUN("read-buffer", (Value prompt, Opt<Value> def, Opt<Value> require_match, Opt<Value> predicate) -> Value {
    Value d = def.value_or(Qnil);
    if (pvecp(d, PVec::Buffer)) d = native_of<BufferObj>(d)->name;
    size_t depth = specpdl_depth();
    specbind(Q<"completion-ignore-case">, nilp(var(Q<"read-buffer-completion-ignore-case">)) ? Qnil : Qt);
    Value result;
    try {
      Value rbf = var(Q<"read-buffer-function">);
      if (nilp(rbf)) {
        if (!nilp(d)) {
          if (stringp(prompt)) {
            std::string s(xstring(prompt)->sv());
            if (s.size() >= 2 && s[s.size() - 2] == ':' && s.back() == ' ') s.resize(s.size() - 2);
            else if (!s.empty() && (s.back() == ':' || s.back() == ' ')) s.pop_back();
            prompt = make_string(s, xstring(prompt)->multibyte());
          }
          prompt = call(Q<"format-prompt">, {prompt, consp(d) ? XCAR(d) : d});
        }
        result = call(Q<"completing-read">, {prompt, Q<"internal-complete-buffer">, predicate.value_or(Qnil),
                                             require_match.value_or(Qnil), Qnil, Q<"buffer-name-history">, d, Qnil});
      } else {
        result = nilp(predicate.value_or(Qnil))
                     ? call(rbf, {prompt, d, require_match.value_or(Qnil)})
                     : call(rbf, {prompt, d, require_match.value_or(Qnil), *predicate});
      }
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    return result;
  });
  DEFUN("completion--flex-cost-gotoh", (Value pat, Value str) -> Value {
    // minibuf.c: modified Gotoh alignment cost of PAT within STR.
    if (!stringp(pat)) wrong_type(Qstringp, pat);
    if (!stringp(str)) wrong_type(Qstringp, str);
    constexpr int64_t FLEX_MAX_MATRIX_SIZE = 128 * 512;
    std::vector<int64_t> pc = string_to_chars(pat), sc = string_to_chars(str);
    int64_t patlen = int64_t(pc.size()), slen = int64_t(sc.size());
    int64_t width = slen + 1, size = (patlen + 1) * width;
    const int gap_open_cost = 10, gap_extend_cost = 1;
    const int pos_inf = INT32_MAX / 2;
    if (patlen == 0 || slen == 0 || size > FLEX_MAX_MATRIX_SIZE) return Qnil;
    bool ic = !nilp(var(Q<"completion-ignore-case">));
    if (!ic) {
      // Byte-wise subsequence check, as Emacs does.
      std::string_view p = xstring(pat)->sv(), s = xstring(str)->sv();
      size_t pi = 0;
      for (size_t si = 0; si < size_t(slen) && si < s.size() && pi < size_t(patlen) && pi < p.size(); si++)
        if (s[si] == p[pi]) pi++;
      if (int64_t(pi) < patlen) return Qnil;
    }
    std::vector<int> M(size_t(size), pos_inf), D(size_t(size), pos_inf);
    auto mat = [&](std::vector<int>& m, int64_t i, int64_t j) -> int& { return m[size_t((i + 1) * width + (j + 1))]; };
    for (int64_t j = 0; j < width; j++) D[size_t(j)] = gap_open_cost / 2;
    D[0] = 0;
    int64_t prev_match = 0;
    for (int64_t i = 0; i < patlen; i++) {
      int64_t pat_char = pc[size_t(i)];
      bool match_seen = false;
      for (int64_t j = prev_match; j < slen; j++) {
        int64_t str_char = sc[size_t(j)];
        bool cmatch = ic ? downcase_char(pat_char) == downcase_char(str_char) : pat_char == str_char;
        if (cmatch) {
          if (!match_seen) {
            match_seen = true;
            prev_match = j;
          }
          mat(M, i, j) = std::min(mat(M, i - 1, j - 1), mat(D, i - 1, j - 1));
        }
        mat(D, i, j) = std::min(mat(M, i, j - 1) + gap_open_cost, mat(D, i, j - 1) + gap_extend_cost);
      }
    }
    int best_cost = pos_inf;
    int64_t lastcol = -1;
    for (int64_t j = 0; j < slen; j++) {
      int cost = mat(M, patlen - 1, j);
      if (cost < best_cost) {
        best_cost = cost;
        lastcol = j;
      }
    }
    if (lastcol < 0 || best_cost >= pos_inf) return Qnil;
    Value matches = list1(make_fixnum(lastcol));
    for (int64_t i = patlen - 2, l = lastcol; i >= 0; --i) {
      do --l;
      while (l >= 0 && mat(M, i, l) >= mat(D, i, l));
      matches = cons(make_fixnum(l), matches);
    }
    return cons(make_fixnum(best_cost), matches);
  });
  DEFUN("completing-read", (Value prompt, Value collection, Opt<Value> predicate, Opt<Value> require_match,
                            Opt<Value> initial_input, Opt<Value> hist, Opt<Value> def,
                            Opt<Value> inherit_input_method) -> Value {
    GcVec args;
    args.assign({prompt, collection, predicate.value_or(Qnil), require_match.value_or(Qnil),
                 initial_input.value_or(Qnil), hist.value_or(Qnil), def.value_or(Qnil),
                 inherit_input_method.value_or(Qnil)});
    return funcall(var(Q<"completing-read-function">), args.data(), int64_t(args.size()));
  });

  // fns.c Fyes_or_no_p.
  defvar_lisp("yes-or-no-prompt", make_string_auto("(yes or no) "));
  defvar_lisp("use-short-answers", Qnil);
  defvar_lisp("use-dialog-box", Qt);
  DEFUN("yes-or-no-p", (Value prompt) -> Value {
    if (!stringp(prompt)) wrong_type(Qstringp, prompt);
    Value lie = var(Q<"last-input-event">), lne = var(Q<"last-nonmenu-event">);
    if (!nilp(lie) && (consp(lne) || (nilp(lne) && consp(lie)) || !nilp(var(Q<"from--tty-menu-p">))) &&
        !nilp(var(Q<"use-dialog-box">)) && !nilp(call(Q<"fboundp">, {Q<"x-popup-dialog">}))) {
      Value pane = list2(cons(make_string_auto("Yes"), Qt), cons(make_string_auto("No"), Qnil));
      return call(Q<"x-popup-dialog">, {Qt, cons(prompt, pane), Qnil});
    }
    if (!nilp(var(Q<"use-short-answers">))) return call(Q<"y-or-n-p">, {prompt});
    int64_t len = xfixnum(call(Q<"length">, {prompt}));
    bool nonspace = false;
    if (len > 0) {
      int64_t c = xfixnum(call(Q<"aref">, {prompt, make_fixnum(len - 1)}));
      nonspace = !(c == ' ' || c == '\t' || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
                   c == 0x202f || c == 0x205f || c == 0x3000);
    }
    Value full = call(Q<"concat">, {prompt, make_string_auto(nonspace ? " " : ""), var(Q<"yes-or-no-prompt">)});
    GcRoot k(full);
    size_t depth = specpdl.size();
    specbind(Q<"enable-recursive-minibuffers">, Qt);
    specbind(Q<"real-this-command">, var(Q<"real-this-command">));
    try {
      for (;;) {
        Value ans = call(Q<"downcase">, {call(Q<"read-from-minibuffer">,
                                             {full, Qnil, Qnil, Qnil, Q<"yes-or-no-p-history">, Qnil, Qnil})});
        std::string_view a = xstring(ans)->sv();
        if (a == "yes") { unbind_to(depth); return Qt; }
        if (a == "no") { unbind_to(depth); return Qnil; }
        call(Q<"ding">, {});
        call(Q<"discard-input">, {});
        call(Q<"message">, {make_string_auto("Please answer yes or no.")});
        call(Q<"sleep-for">, {make_fixnum(2)});
      }
    } catch (...) {
      unbind_to(depth);
      throw;
    }
  });
}

}  // namespace el
