// editor/cmds.cpp — simple editing commands (cmds.c): delete-char and
// self-insert-command with overwrite mode, abbrevs, auto-fill and
// post-self-insert-hook.
#include <algorithm>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"

namespace el {

int syntax_class_of(int64_t c);   // editor/syntax.cpp (2 = word)
int64_t char_width(int64_t c);    // prims/unidata.cpp
void replace_range_string(BufferObj* b, int64_t from, int64_t to, Value ins_s, bool run_hooks, bool inherit);

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static Value var(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}
static void call0_if_bound(Value f) {
  if (!nilp(call(Q<"fboundp">, {f}))) call(f, {});
}

static void insert_and_inherit_chars(int64_t c, int64_t n) {
  if (n <= 0) return;
  Value s = call(Q<"make-string">, {make_fixnum(n), make_fixnum(c)});
  call(Q<"insert-and-inherit">, {s});
}

// Insert N copies of C. 0: simple; 1: maybe not; 2: wants an undo boundary.
static int internal_self_insert(int64_t c, int64_t n) {
  BufferObj* b = current_buffer();
  int hairy = 0;
  Value overwrite = var(Q<"overwrite-mode">);
  if (!nilp(var(Q<"before-change-functions">)) || !nilp(var(Q<"after-change-functions">))) hairy = 1;
  if (!b->multibyte) {
    if (c >= 0x80 && c < 0x100) {}
    else if (c >= 0x3FFF80) c -= 0x3FFF00;
  }
  int64_t chars_to_delete = 0, spaces_to_insert = 0;
  if (!nilp(overwrite) && b->pt < b->zv) {
    int64_t c2 = int64_t(b->text[size_t(b->pt - 1)]);
    int64_t cwidth;
    if (overwrite == Q<"overwrite-mode-binary">) {
      chars_to_delete = n;
    } else if (c != '\n' && c2 != '\n' && (cwidth = char_width(c)) != 0) {
      int64_t pos = b->pt;
      int64_t curcol = xfixnum(call(Q<"current-column">, {}));
      if (n <= (MOST_POSITIVE_FIXNUM - curcol) / cwidth) {
        int64_t target_clm = curcol + n * cwidth;
        int64_t actual_clm = xfixnum(call(Q<"move-to-column">, {make_fixnum(target_clm), Qnil}));
        chars_to_delete = b->pt - pos;
        if (actual_clm > target_clm) {
          if (b->pt > b->begv && b->text[size_t(b->pt - 2)] == U'\t') chars_to_delete--;
          else spaces_to_insert = actual_clm - target_clm;
        }
        b->pt = pos;
      }
    }
    hairy = 2;
  }

  int synt = syntax_class_of(c);
  if (!nilp(var(Q<"abbrev-mode">)) && synt != 2 && nilp(var(Q<"buffer-read-only">)) && b->pt > b->begv &&
      syntax_class_of(int64_t(b->text[size_t(b->pt - 2)])) == 2) {
    int64_t modiff = b->modiff;
    Value sym = call(Q<"expand-abbrev">, {});
    // An abbrev whose hook has a non-nil `no-self-insert' property inserts nothing.
    if (symbolp(sym) && !nilp(sym)) {
      Value fn = xsymbol(sym)->function;
      if (symbolp(fn) && !nilp(fn) && !nilp(get(fn, Q<"no-self-insert">))) return 1;
    }
    if (b->modiff != modiff) hairy = 2;
  }

  if (chars_to_delete) {
    Value str = call(Q<"make-string">, {make_fixnum(n), make_fixnum(c), Qnil});
    if (spaces_to_insert)
      str = call(Q<"concat">, {str, call(Q<"make-string">, {make_fixnum(spaces_to_insert), make_fixnum(' ')})});
    GcRoot keep(str);
    replace_range_string(b, b->pt, std::min(b->pt + chars_to_delete, b->zv), str, true, true);
    call(Q<"forward-char">, {make_fixnum(n)});
  } else {
    insert_and_inherit_chars(c, n);
  }

  Value afc = var(Q<"auto-fill-chars">);
  bool fill_char = pvecp(afc, PVec::CharTable) ? !nilp(aref_value(afc, make_fixnum(c))) : (c == ' ' || c == '\n');
  if (fill_char && !nilp(var(Q<"auto-fill-function">)) && n > 0) {
    if (c == '\n') b->pt -= 1;
    Value r = call(Q<"internal-auto-fill">, {});
    if (c == '\n' && b->pt < b->zv && b->text[size_t(b->pt - 1)] == U'\n') b->pt += 1;
    if (!nilp(r)) hairy = 2;
  }
  call(Q<"run-hooks">, {Q<"post-self-insert-hook">});
  return hairy;
}

EL_INIT(init_cmds) {
  defvar_lisp("post-self-insert-hook", Qnil);
  DEFUN("delete-char", (Value n, Opt<Value> killflag) -> Value {
    if (!fixnump(n)) wrong_type(Q<"fixnump">, n);
    int64_t k = xfixnum(n);
    if (k > -2 && k < 2) call0_if_bound(Q<"undo-auto-amalgamate">);
    BufferObj* b = current_buffer();
    int64_t pos = b->pt + k;
    if (!killflag || nilp(*killflag)) {
      if (k < 0) {
        if (pos < b->begv) xsignal0(Q<"beginning-of-buffer">);
        call(Q<"delete-region">, {make_fixnum(pos), make_fixnum(b->pt)});
      } else {
        if (pos > b->zv) xsignal0(Q<"end-of-buffer">);
        call(Q<"delete-region">, {make_fixnum(b->pt), make_fixnum(pos)});
      }
    } else {
      call(Q<"kill-forward-chars">, {n});
    }
    return Qnil;
  });
  DEFUN("self-insert-command", (Value n, Opt<Value> c) -> Value {
    if (!fixnump(n)) wrong_type(Q<"fixnump">, n);
    Value ch = c.value_or(Qnil);
    if (nilp(ch)) ch = var(Q<"last-command-event">);
    else set_internal(Q<"last-command-event">, ch);
    if (xfixnum(n) < 0) error("Negative repetition argument %lld", (long long)xfixnum(n));
    if (xfixnum(n) < 2) call0_if_bound(Q<"undo-auto-amalgamate">);
    if (!(fixnump(ch) && xfixnum(ch) >= 0 && xfixnum(ch) <= 0x3FFFFF)) {
      call(Q<"ding">, {});   // bitch_at_user
    } else {
      int64_t character = xfixnum(ch);
      Value tt = var(Q<"translation-table-for-input">);
      if (pvecp(tt, PVec::CharTable)) {
        Value tr = aref_value(tt, ch);
        if (fixnump(tr)) character = xfixnum(tr);
      }
      if (internal_self_insert(character, xfixnum(n)) == 2)
        call(Q<"set">, {Q<"undo-auto--this-command-amalgamating">, Qnil});
    }
    return Qnil;
  });
}

}  // namespace el
