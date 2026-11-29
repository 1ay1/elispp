// io/autosave.cpp — auto-saving (fileio.c do-auto-save and friends).
#include <sys/stat.h>
#include <ctime>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "prims/defun.hpp"

namespace el {

bool auto_saving = false;

static Value blv(Value sym, Value buf) { return funcall_lisp(Q<"buffer-local-value">, {sym, buf}); }
static Value var(Value sym) {
  Value v = find_symbol_value(sym);
  return v == Qunbound ? Qnil : v;
}

static void auto_save_1() {
  Value fn = var(Q<"buffer-file-name">);
  Value asfn = var(Q<"buffer-auto-save-file-name">);
  int mode = 0666;
  struct stat st;
  if (stringp(fn) && stat(std::string(xstring(fn)->sv()).c_str(), &st) == 0) mode = int((st.st_mode | 0600) & 0777);
  Value visit = nilp(var(Q<"auto-save-visited-file-name">)) ? Q<"lambda"> : Qt;
  funcall_lisp(Q<"write-region">, {Qnil, Qnil, asfn, Qnil, visit, Qnil, Qnil});
  if (mode != 0666) chmod(std::string(xstring(asfn)->sv()).c_str(), mode_t(mode));
}

EL_INIT(init_autosave) {
  DEFUN("do-auto-save", (Opt<Value> no_message, Opt<Value> current_only) -> Value {
    Value old = current_buffer_value();
    GcRoot keep_old(old);
    bool quiet = no_message && !nilp(*no_message);
    try {
      funcall_lisp(Q<"run-hooks">, {Q<"auto-save-hook">});
    } catch (LispSignal&) {
    }
    auto_saving = true;
    struct Reset { ~Reset() { auto_saving = false; } } reset;
    bool auto_saved = false;
    Value list = funcall_lisp(Q<"buffer-list">, {});
    GcRoot keep_list(list);
    for (int handled = 0; handled < 2; ++handled)
      for (Value l = list; consp(l); l = XCDR(l)) {
        Value buf = XCAR(l);
        BufferObj* b = native_of<BufferObj>(buf);
        if (!b->live || b->base) continue;
        if (current_only && !nilp(*current_only) && !(buf == old)) continue;
        Value asfn = blv(Q<"buffer-auto-save-file-name">, buf);
        Value save_length = blv(Q<"buffer-saved-size">, buf);
        if (!stringp(asfn) || !(b->save_modiff < b->modiff) || !(b->autosave_modiff < b->modiff)) continue;
        if (!fixnump(save_length) || xfixnum(save_length) < 0) continue;
        bool has_handler = !nilp(funcall_lisp(Q<"find-file-name-handler">, {asfn, Q<"write-region">}));
        if (has_handler != (handled == 1)) continue;
        funcall_lisp(Q<"set-buffer">, {buf});
        if (!quiet && !auto_saved) funcall_lisp(Q<"message">, {make_string_auto("Auto-saving...")});
        try {
          auto_save_1();
        } catch (LispSignal& e) {
          Value err = e.err();
          GcRoot ke(err);
          Value msg = funcall_lisp(Q<"format">, {make_string_auto("Auto-saving %s: %s"), b->name,
                                                funcall_lisp(Q<"error-message-string">, {err})});
          funcall_lisp(Q<"display-warning">, {Q<"auto-save">, msg, Q<":error">});
        }
        auto_saved = true;
        b->autosave_modiff = b->modiff;
        funcall_lisp(Q<"set">, {Q<"buffer-saved-size">, make_fixnum(b->z() - 1)});
        if (native_of<BufferObj>(old)->live) funcall_lisp(Q<"set-buffer">, {old});
      }
    if (auto_saved && !quiet) funcall_lisp(Q<"message">, {make_string_auto("Auto-saving...done")});
    return Qnil;
  });
  DEFUN("recent-auto-save-p", () -> bool {
    BufferObj* b = current_buffer();
    return b->save_modiff < b->autosave_modiff;
  });
  DEFUN("set-buffer-auto-saved", () -> Value {
    BufferObj* b = current_buffer();
    b->autosave_modiff = b->modiff;
    funcall_lisp(Q<"set">, {Q<"buffer-saved-size">, make_fixnum(b->z() - 1)});
    return Qnil;
  });
}

}  // namespace el
