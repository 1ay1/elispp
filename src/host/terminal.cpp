// host/terminal.cpp — terminal.c: terminal objects. The batch engine has the
// initial terminal ("initial_terminal", id 0) that the initial frame lives
// on; hosts that create real displays add terminals with make_terminal.
#include <cstdio>
#include "host/frame.hpp"
#include "libs/libobj.hpp"
#include "prims/defun.hpp"

namespace el {

struct TerminalObj final : LibObj {
  int id = 0;
  std::string name;   // empty once deleted (terminal->name == NULL)
  Value type = Qt;    // what terminal-live-p returns: t, x, pgtk, ...
  Value param_alist = Qnil;
  bool initial = false;
  std::string print_desc() const override {
    std::string s = "#<terminal " + std::to_string(id);
    if (!name.empty()) s += " on " + name;
    return s + ">";
  }
  Value type_symbol() const override { return intern("terminal"); }
  void trace(Tracer& t) override { t.mark(type); t.mark(param_alist); }
};

namespace {
std::vector<Value> terminals;   // terminal_list, newest first
int next_terminal_id = 0;

TerminalObj* xterm(Value v) { return lib_cast<TerminalObj>(v); }

Value initial_terminal() {
  static Value t = Qnil;
  if (nilp(t)) {
    staticpro(&t);
    auto* o = new TerminalObj;
    o->id = next_terminal_id++;
    o->name = "initial_terminal";
    o->initial = true;
    o->param_alist = list2(cons(Q<"normal-erase-is-backspace">, make_fixnum(0)),
                           list2(Q<"keyboard-coding-saved-meta-mode">, Qt));
    t = make_lib(o);
    terminals.insert(terminals.begin(), t);
  }
  return t;
}

// terminal.c decode_terminal: a terminal, a frame, or nil (selected frame).
TerminalObj* decode_terminal(Value terminal) {
  if (nilp(terminal)) terminal = funcall_lisp(Q<"selected-frame">, {});
  TerminalObj* t = nullptr;
  if (TerminalObj* o = xterm(terminal)) t = o;
  else if (pvecp(terminal, PVec::Frame)) {
    FrameObj* f = native_of<FrameObj>(terminal);
    Value tv = f->terminal;
    if (nilp(tv)) tv = initial_terminal();
    t = xterm(tv);
  }
  return t && !t->name.empty() ? t : nullptr;
}
TerminalObj* decode_live_terminal(Value terminal) {
  TerminalObj* t = decode_terminal(terminal);
  if (!t) wrong_type(Q<"terminal-live-p">, terminal);
  return t;
}
}  // namespace

Value frame_terminal_value(FrameObj* f) { return nilp(f->terminal) ? initial_terminal() : f->terminal; }

EL_INIT(init_terminal) {
  initial_terminal();
  defvar_lisp("delete-terminal-functions", Qnil);
  DEFUN("frame-terminal", (Opt<Value> f) -> Value {
    FrameObj* fr = live_frame(f.value_or(Qnil));
    return frame_terminal_value(fr);
  });
  DEFUN("terminal-live-p", (Value object) -> Value {
    TerminalObj* t = decode_terminal(object);
    return t ? t->type : Qnil;
  });
  DEFUN("frame-initial-p", (Opt<Value> frame) -> Value {
    Value f = frame.value_or(Qnil);
    if (nilp(f)) f = funcall_lisp(Q<"selected-frame">, {});
    if (pvecp(f, PVec::Frame)) {
      FrameObj* fr = native_of<FrameObj>(f);
      TerminalObj* t = xterm(frame_terminal_value(fr));
      return fr->live && t && t->initial ? Qt : Qnil;
    }
    TerminalObj* t = decode_terminal(f);
    return t && t->initial ? Qt : Qnil;
  });
  DEFUN("terminal-list", () -> Value {
    Value out = Qnil;
    for (auto it = terminals.rbegin(); it != terminals.rend(); ++it) out = cons(*it, out);
    return out;
  });
  DEFUN("terminal-name", (Opt<Value> terminal) -> Value {
    TerminalObj* t = decode_live_terminal(terminal.value_or(Qnil));
    return t->name.empty() ? Qnil : make_string_auto(t->name);
  });
  DEFUN("terminal-parameters", (Opt<Value> terminal) -> Value {
    return funcall_lisp(Q<"copy-alist">, {decode_live_terminal(terminal.value_or(Qnil))->param_alist});
  });
  DEFUN("terminal-parameter", (Value terminal, Value parameter) -> Value {
    if (!symbolp(parameter)) wrong_type(Qsymbolp, parameter);
    return funcall_lisp(Q<"cdr">, {funcall_lisp(Q<"assq">, {parameter, decode_live_terminal(terminal)->param_alist})});
  });
  DEFUN("set-terminal-parameter", (Value terminal, Value parameter, Value value) -> Value {
    TerminalObj* t = decode_live_terminal(terminal);
    Value old = funcall_lisp(Q<"assq">, {parameter, t->param_alist});
    if (nilp(old)) {
      t->param_alist = cons(cons(parameter, value), t->param_alist);
      return Qnil;
    }
    Value prev = XCDR(old);
    xcons(old)->cdr = value;
    return prev;
  });
  DEFUN("delete-terminal", (Opt<Value> terminal, Opt<Value> force) -> Value {
    Value tv = terminal.value_or(Qnil);
    TerminalObj* t = decode_terminal(tv);
    if (!t) return Qnil;
    if (nilp(force.value_or(Qnil))) {
      bool other = false;
      for (Value v : terminals)
        if (xterm(v) != t && !xterm(v)->name.empty()) other = true;
      if (!other) error("Attempt to delete the sole active display terminal");
    }
    funcall_lisp(Q<"run-hook-with-args">, {Q<"delete-terminal-functions">, tv});
    t->name.clear();
    return Qnil;
  });
}

}  // namespace el
