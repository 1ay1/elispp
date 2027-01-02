// editor/insdel.cpp — modification protocol (insdel.c / undo.c semantics).
//
// Every buffer change goes through modify_begin / modify_end:
//   read-only checks (buffer-read-only, `read-only' text property),
//   before-change-functions / after-change-functions / first-change-hook,
//   undo records exactly as GNU Emacs writes them, and modification ticks.
#include <algorithm>
#include "editor/insdel.hpp"
#include "editor/buffer.hpp"
#include "editor/textprop.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value current_buffer_value();
static Value last_boundary_buffer = Qnil;
static int64_t last_boundary_position = 0;

// keyboard.c command_loop_1: point_before_last_command_or_undo.
void note_point_before_command() {
  last_boundary_buffer = current_buffer_value();
  last_boundary_position = current_buffer()->pt;
}

struct CurrentBuffer {
  Value saved;
  explicit CurrentBuffer(BufferObj* b) : saved(current_buffer_value()) {
    if (!(native_of<BufferObj>(saved) == b)) funcall_lisp(Q<"set-buffer">, {buffer_value_of(b)});
  }
  ~CurrentBuffer() {
    if (pvecp(saved, PVec::Buffer) && native_of<BufferObj>(saved)->live && !(current_buffer_value() == saved))
      funcall_lisp(Q<"set-buffer">, {saved});
  }
};

static bool truthy(Value v) { return !nilp(v) && !(v == Qunbound); }

// ------------------------------------------------------------ read-only
static bool inhibit_read_only_for(Value prop_value) {
  Value inh = find_symbol_value(Q<"inhibit-read-only">);
  if (inh == Qt) return true;
  if (consp(inh)) return !nilp(memq_value(prop_value, inh));
  return false;
}

// Fbarf_if_buffer_read_only: POS (1-based) may carry an inhibit-read-only property.
static void barf_if_read_only(BufferObj* b, int64_t pos = 0) {
  if (truthy(find_symbol_value(Q<"buffer-read-only">)) && !truthy(find_symbol_value(Q<"inhibit-read-only">))) {
    if (pos >= 1 && pos < b->z() && !b->props.empty() &&
        !nilp(textget(b->props.plist_at(pos - 1), Q<"inhibit-read-only">)))
      return;
    xsignal1(Q<"buffer-read-only">, buffer_value_of(b));
  }
}

static void check_text_read_only(BufferObj* b, int64_t start, int64_t end) {
  if (b->props.empty()) return;
  Value inh = find_symbol_value(Q<"inhibit-read-only">);
  if (start == end && !(nilp(inh) || consp(inh))) return;
  if (start == end) {
    // Insertion: blocked by sticky read-only text on either side.
    if (start > 1) {
      Value left = b->props.plist_at(start - 2);
      Value ro = textget(left, Q<"read-only">);
      if (!nilp(ro)) {
        Value rns = textget(left, Q<"rear-nonsticky">);
        bool sticky = !(rns == Qt) && !(consp(rns) && !nilp(memq_value(Q<"read-only">, rns)));
        if (sticky && !inhibit_read_only_for(ro)) xsignal0(Q<"text-read-only">);
      }
    }
    if (start < b->z()) {
      Value right = b->props.plist_at(start - 1);
      Value ro = textget(right, Q<"read-only">);
      Value fs = textget(right, Q<"front-sticky">);
      bool sticky = fs == Qt || (consp(fs) && !nilp(memq_value(Q<"read-only">, fs)));
      if (!nilp(ro) && sticky && !inhibit_read_only_for(ro)) xsignal0(Q<"text-read-only">);
    }
    return;
  }
  // verify_interval_modification, deletion/replacement case.
  bool buffer_ro = !nilp(find_symbol_value(Q<"buffer-read-only">)) && nilp(inh);
  int64_t p = start - 1;
  const auto& rs = b->props.runs;
  auto ri = rs.begin() + ptrdiff_t(rs.first_end_after(start - 1));
  for (; ri != rs.end() && ri->start < end - 1; ++ri) {
    const PropRun& r = *ri;
    if (r.end <= start - 1) continue;
    if (r.start > p) break;  // gap (shouldn't happen: runs partition the text)
    Value ro = textget(r.plist, Q<"read-only">);
    bool implied = nilp(ro) || (!nilp(inh) && !consp(inh));
    bool express = !nilp(textget(r.plist, Q<"inhibit-read-only">)) ||
                   (!nilp(ro) && consp(inh) && !nilp(memq_value(ro, inh)));
    if (!implied && !express) xsignal(Q<"text-read-only">, stringp(ro) ? list1(ro) : Qnil);
    else if (!express && buffer_ro) xsignal1(Q<"buffer-read-only">, buffer_value_of(b));
    p = r.end;
  }
  if (p < end - 1 && buffer_ro) xsignal1(Q<"buffer-read-only">, buffer_value_of(b));
}

// ------------------------------------------------------------ undo
static Value undo_list() { return find_symbol_value(Q<"buffer-undo-list">); }
static void set_undo_list(Value v) { set_internal(Q<"buffer-undo-list">, v); }
static bool undo_enabled() { return !(undo_list() == Qt); }
bool undo_recording() { return undo_enabled(); }
static bool at_boundary() {
  Value l = undo_list();
  return !consp(l) || nilp(XCAR(l));
}

static void record_point(BufferObj* b, int64_t beg) {
  if (!at_boundary()) return;
  if (pvecp(last_boundary_buffer, PVec::Buffer) && native_of<BufferObj>(last_boundary_buffer) == b &&
      last_boundary_position != beg)
    set_undo_list(cons(make_fixnum(last_boundary_position), undo_list()));
}

static void record_first_change(BufferObj* b) {
  if (b->modiff > b->save_modiff) return;
  set_undo_list(cons(cons(Qt, funcall_lisp(Q<"visited-file-modtime">, {})), undo_list()));
}

void record_many_begin(BufferObj* b, int64_t beg) {
  if (!undo_enabled()) return;
  record_point(b, beg);
  record_first_change(b);
}

void record_insert(BufferObj* b, int64_t beg, int64_t len) {
  if (!undo_enabled() || len <= 0) return;
  record_point(b, beg);
  record_first_change(b);
  Value l = undo_list();
  if (consp(l)) {
    Value e = XCAR(l);
    if (consp(e) && fixnump(XCAR(e)) && fixnump(XCDR(e)) && xfixnum(XCDR(e)) == beg) {
      xcons(e)->cdr = make_fixnum(beg + len);
      return;
    }
  }
  set_undo_list(cons(cons(make_fixnum(beg), make_fixnum(beg + len)), l));
}

void record_delete(BufferObj* b, int64_t beg, Value text) {
  if (!undo_enabled()) return;
  int64_t len = xstring(text)->size;
  if (b->pt == beg + len) record_point(b, beg + len);
  else record_point(b, beg);
  record_first_change(b);
  // Marker adjustments for markers inside the deleted region, newest first
  // like BUF_MARKERS.
  b->markers.each_in(beg, beg + len, [&](MarkerObj* m, int64_t p) {
    int64_t adj = m->insertion_type ? (beg + len) - p : beg - p;
    if (adj == 0) return;
    Value mv = marker_value_of(m);
    if (nilp(mv)) return;
    set_undo_list(cons(cons(mv, make_fixnum(adj)), undo_list()));
  });
  Value pos = make_fixnum(b->pt == beg + len ? -beg : beg);
  set_undo_list(cons(cons(text, pos), undo_list()));
}

void record_property_change(BufferObj* b, int64_t beg, int64_t len, Value prop, Value oldval) {
  if (!undo_enabled()) return;
  record_first_change(b);
  set_undo_list(cons(cons(Qnil, cons(prop, cons(oldval, cons(make_fixnum(beg), make_fixnum(beg + len))))),
                     undo_list()));
}

// ------------------------------------------------------------ hooks
static void run_change_hook(Value hook, std::initializer_list<Value> args) {
  Value v = find_symbol_value(hook);
  if (nilp(v) || v == Qunbound) return;
  size_t depth = specpdl.size();
  specbind(Q<"inhibit-modification-hooks">, Qt);
  try {
    Value buf[4];
    int64_t n = 0;
    buf[n++] = hook;
    for (Value a : args) buf[n++] = a;
    funcall(Q<"run-hook-with-args">, buf, n);
  } catch (...) {
    unbind_to(depth);
    // Like Emacs: a hook that signals is disabled so the error doesn't recur.
    set_internal(hook, Qnil);
    throw;
  }
  unbind_to(depth);
}

static bool hooks_inhibited() { return truthy(find_symbol_value(Q<"inhibit-modification-hooks">)); }

// report_overlay_modification: hooks collected before the change are called
// again after it, even if their overlay got deleted meanwhile.
static Value pending_ov_hooks = Qnil;   // list of (FN . OVERLAY), in call order
static BufferObj* pending_ov_buf = nullptr;

static void call_ov_hooks(Value list, std::initializer_list<Value> args) {
  size_t depth = specpdl.size();
  specbind(Q<"inhibit-modification-hooks">, Qt);
  GcRoot keep(list);
  for (Value l = list; consp(l); l = XCDR(l)) {
    Value buf[6];
    int64_t n = 0;
    buf[n++] = XCAR(XCAR(l));
    buf[n++] = XCDR(XCAR(l));
    for (Value a : args) buf[n++] = a;
    funcall(buf[0], buf + 1, n - 1);
  }
  unbind_to(depth);
}

static void overlay_hooks_before(BufferObj* b, int64_t start, int64_t end) {
  pending_ov_hooks = Qnil;
  pending_ov_buf = nullptr;
  if (b->overlays.empty() || !b->overlay_hooks) return;
  bool insertion = start == end;
  Value out = Qnil;
  auto add = [&](Value prop, Value ov) {
    for (Value l = prop; consp(l); l = XCDR(l)) out = cons(cons(XCAR(l), ov), out);
  };
  // (those the change is in or beside, found by where they are: a buffer of ten
  // thousand overlays had a copy of the whole list made for every key)
  std::vector<Value> ovs = overlays_touching(b, start, end, insertion);
  for (Value v : ovs) {
    OverlayObj* o = native_of<OverlayObj>(v);
    int64_t ob = o->start, oe = o->end;
    if (insertion ? (oe < start || ob > end) : (oe <= start || ob >= end)) continue;
    if (insertion && (start == ob || end == ob)) add(textget(o->plist, Q<"insert-in-front-hooks">), v);
    if (insertion && (start == oe || end == oe)) add(textget(o->plist, Q<"insert-behind-hooks">), v);
    if (!insertion || (end > ob && start < oe)) add(textget(o->plist, Q<"modification-hooks">), v);
  }
  if (nilp(out)) return;
  out = nreverse_list(out);
  call_ov_hooks(out, {Qnil, make_fixnum(start), make_fixnum(end)});
  pending_ov_hooks = out;
  pending_ov_buf = b;
}

static void overlay_hooks_after(BufferObj* b, int64_t start, int64_t end, int64_t oldlen) {
  if (pending_ov_buf != b || nilp(pending_ov_hooks)) return;
  Value list = pending_ov_hooks;
  pending_ov_hooks = Qnil;
  pending_ov_buf = nullptr;
  Value live = Qnil;
  for (Value l = list; consp(l); l = XCDR(l))
    if (native_of<OverlayObj>(XCDR(XCAR(l)))->buf) live = cons(XCAR(l), live);
  call_ov_hooks(nreverse_list(live), {Qt, make_fixnum(start), make_fixnum(end), make_fixnum(oldlen)});
}

// The three markers of a change whose hooks changed nothing: nobody has seen
// them (only an undo entry made meanwhile could), so the next change takes them.
static Value spare_markers[3] = {Qnil, Qnil, Qnil};

void modify_begin(BufferObj* b, int64_t start, int64_t end, bool text_change, int64_t* preserve) {
  CurrentBuffer cb(b);
  barf_if_read_only(b, start);
  // insdel.c prepare_to_modify_buffer_1: a change ends the selection when
  // the command finishes (transient-mark-mode); without it an undo right
  // after select-all-and-type acts on the whole buffer as "undo in region"
  if (!nilp(find_symbol_value(Q<"transient-mark-mode">))) set_internal(Q<"deactivate-mark">, Qt);
  // run_undoable_change: undo-auto tracks changed buffers and boundaries.
  if (undo_enabled()) {
    static Value fn = intern("undo-auto--undoable-change");
    if (!nilp(xsymbol(fn)->function)) funcall_lisp(fn, {});
  }
  check_text_read_only(b, start, end);
  if (hooks_inhibited()) return;
  lock_buffer_file_if_unmodified(b);
  // signal_before_change: temporary markers track the region while hooks
  // run, since they may change the buffer (they show up in undo entries).
  Value pm = Qnil, sm = Qnil, em = Qnil;
  GcRoot kpm(pm), ksm(sm), kem(em);
  if (preserve) {
    auto live = [](Value h) { Value v = find_symbol_value(h); return !nilp(v) && !(v == Qunbound); };
    bool any = live(Q<"before-change-functions">) || (b->modiff <= b->save_modiff && live(Q<"first-change-hook">));
    if (!any) preserve = nullptr;
  }
  if (preserve) {
    auto at = [&](int i, int64_t pos) -> Value {
      Value v = std::exchange(spare_markers[i], Qnil);
      if (nilp(v)) return funcall_lisp(Q<"copy-marker">, {make_fixnum(pos)});
      native_of<MarkerObj>(v)->attach(b, buffer_value_of(b), pos);
      return v;
    };
    pm = at(0, *preserve);
    sm = at(1, start);
    em = at(2, end);
  }
  struct Detach {
    Value &p, &s, &e;
    BufferObj* b;
    int64_t modiff;
    ~Detach() {
      int i = 0;
      for (Value v : {p, s, e}) {
        const int k = i++;
        if (nilp(v)) continue;
        native_of<MarkerObj>(v)->detach();
        if (b->modiff == modiff) spare_markers[k] = v;
      }
    }
  } detach{pm, sm, em, b, b->modiff};
  if (b->modiff <= b->save_modiff) run_change_hook(Q<"first-change-hook">, {});
  run_change_hook(Q<"before-change-functions">, {make_fixnum(start), make_fixnum(end)});
  overlay_hooks_before(b, start, end);
  if (preserve) *preserve = xfixnum(funcall_lisp(Q<"marker-position">, {pm}));
  (void)text_change;
}

void modify_end(BufferObj* b, int64_t start, int64_t end, int64_t oldlen, bool text_change) {
  ++b->modiff;
  if (text_change) b->chars_modiff = b->modiff;
  b->modified = true;
  signal_after_change(b, start, end, oldlen);
}

// insdel.c signal_after_change: after-change-functions and overlay hooks only.
void signal_after_change(BufferObj* b, int64_t start, int64_t end, int64_t oldlen) {
  if (hooks_inhibited()) { if (pending_ov_buf == b) { pending_ov_hooks = Qnil; pending_ov_buf = nullptr; } return; }
  CurrentBuffer cb(b);
  run_change_hook(Q<"after-change-functions">, {make_fixnum(start), make_fixnum(end), make_fixnum(oldlen)});
  overlay_hooks_after(b, start, end, oldlen);
}

EL_INIT(init_insdel) {
  staticpro(&last_boundary_buffer);
  for (Value& v : spare_markers) staticpro(&v);
  staticpro(&pending_ov_hooks);
  defvar_lisp("before-change-functions", Qnil);
  defvar_lisp("after-change-functions", Qnil);
  defvar_lisp("first-change-hook", Qnil);
  defvar_lisp("inhibit-modification-hooks", Qnil);
  defvar_lisp("inhibit-read-only", Qnil);
  defvar_lisp("undo-outer-limit", make_fixnum(24000000));
  defvar_lisp("undo-limit", make_fixnum(160000));
  defvar_lisp("undo-strong-limit", make_fixnum(240000));
  defvar_lisp("undo-inhibit-record-point", Qnil);
  defvar_lisp("undo-auto-current-boundary-timer", Qnil);
  for (const char* h : {"before-change-functions", "after-change-functions", "first-change-hook"})
    make_hook_buffer_local(intern(h));

  DEFUN("undo-boundary", () -> Value {
    Value l = undo_list();
    if (l == Qt) return Qnil;
    if (consp(l) && !nilp(XCAR(l))) set_undo_list(cons(Qnil, l));
    last_boundary_buffer = current_buffer_value();
    last_boundary_position = current_buffer()->pt;
    return Qnil;
  });
  DEFUN("barf-if-buffer-read-only", (Opt<Value> pos) -> Value {
    BufferObj* b = current_buffer();
    barf_if_read_only(b);
    if (pos) {
      int64_t p = position_arg(*pos);
      if (p >= 1 && p < b->z() && !nilp(textget(b->props.plist_at(p - 1), Q<"read-only">)) &&
          !inhibit_read_only_for(textget(b->props.plist_at(p - 1), Q<"read-only">)))
        xsignal0(Q<"text-read-only">);
    }
    return Qnil;
  });
  DEFUN("buffer-modified-tick", (Opt<Value> buf) -> int64_t {
    return (buf && !nilp(*buf) ? as<BufferObj>(*buf).ptr() : current_buffer())->modiff;
  });
  DEFUN("buffer-chars-modified-tick", (Opt<Value> buf) -> int64_t {
    return (buf && !nilp(*buf) ? as<BufferObj>(*buf).ptr() : current_buffer())->chars_modiff;
  });
  DEFUN("internal--set-buffer-modified-tick", (Int64 tick, Opt<Value> buf) -> Value {
    (buf && !nilp(*buf) ? as<BufferObj>(*buf).ptr() : current_buffer())->modiff = tick.get();
    return Qnil;
  });
  DEFUN("buffer-modified-p", (Opt<Value> buf) -> Value {
    BufferObj* b = buf && !nilp(*buf) ? as<BufferObj>(*buf).ptr() : current_buffer();
    if (b->save_modiff >= b->modiff) return Qnil;
    return b->autosave_modiff >= b->modiff ? Q<"autosaved"> : Qt;
  });
  DEFUN("set-buffer-modified-p", (Value flag) -> Value {
    BufferObj* b = current_buffer();
    // Becoming modified locks the visited file, becoming unmodified unlocks it.
    if (!hooks_inhibited()) {
      BufferObj* base = b->base ? b->base : b;
      bool already = base->save_modiff < base->modiff;
      if (!already && !nilp(flag)) lock_buffer_file_if_unmodified(b);
      else if (already && nilp(flag)) unlock_buffer_file(base, buffer_value_of(base));
    }
    if (nilp(flag)) b->save_modiff = b->modiff;
    else {
      if (b->save_modiff >= b->modiff) ++b->modiff;
      if (flag == Q<"autosaved">) b->autosave_modiff = b->modiff;
    }
    b->modified = !nilp(flag);
    return flag;
  });
  DEFUN("restore-buffer-modified-p", (Value flag) -> Value {
    // buffer.c: like set-buffer-modified-p without the mode-line update;
    // it also locks or unlocks the visited file.
    BufferObj* b = current_buffer();
    if (!hooks_inhibited()) {
      BufferObj* base = b->base ? b->base : b;
      bool already = base->save_modiff < base->modiff;
      if (!already && !nilp(flag)) lock_buffer_file_if_unmodified(b);
      else if (already && nilp(flag)) unlock_buffer_file(base, buffer_value_of(base));
    }
    if (nilp(flag)) b->save_modiff = b->modiff;
    else {
      if (b->save_modiff >= b->modiff) ++b->modiff;
      if (flag == Q<"autosaved">) b->autosave_modiff = b->modiff;
    }
    b->modified = !nilp(flag);
    return flag;
  });
  DEFUN("buffer-enable-undo", (Opt<Value> buf) -> Value {
    Value saved = current_buffer_value();
    if (buf && !nilp(*buf)) funcall_lisp(Q<"set-buffer">, {funcall_lisp(Q<"get-buffer">, {*buf})});
    if (undo_list() == Qt) set_undo_list(Qnil);
    funcall_lisp(Q<"set-buffer">, {saved});
    return Qnil;
  });
  DEFUN("buffer-disable-undo", (Opt<Value> buf) -> Value {
    Value saved = current_buffer_value();
    if (buf && !nilp(*buf)) funcall_lisp(Q<"set-buffer">, {funcall_lisp(Q<"get-buffer">, {*buf})});
    set_undo_list(Qt);
    funcall_lisp(Q<"set-buffer">, {saved});
    return Qnil;
  });
}

}  // namespace el
