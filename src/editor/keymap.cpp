// editor/keymap.cpp — keymaps: (keymap [CHAR-TABLE] [PROMPT] (EVENT . DEF)... . PARENT).
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static Value global_map = Qnil;
static Value local_map = Qnil;

static bool keymapp(Value m) {
  for (int guard = 0; symbolp(m) && !nilp(m) && guard < 20; ++guard) m = xsymbol(m)->function;
  return consp(m) && XCAR(m) == Q<"keymap">;
}

static Value get_keymap(Value m, bool error_if_not) {
  Value orig = m;
  for (int guard = 0; symbolp(m) && !nilp(m) && guard < 20; ++guard) {
    Value f = xsymbol(m)->function;
    if (consp(f) && XCAR(f) == Qautoload) {
      funcall_lisp(Q<"autoload-do-load">, {f, m});
      f = xsymbol(m)->function;
    }
    m = f;
  }
  if (consp(m) && XCAR(m) == Q<"keymap">) return m;
  if (error_if_not) wrong_type(Q<"keymapp">, orig);
  return Qnil;
}

// Convert KEY (string or vector) to a vector of events. Meta-modified
// characters become ESC + char (meta-prefix-char), exactly as define-key
// and lookup-key store them in Emacs.
static std::vector<Value> key_events(Value key) {
  std::vector<Value> raw;
  if (stringp(key)) {
    String* s = xstring(key);
    for (int64_t c : string_to_chars(key)) {
      if (!s->multibyte() && c >= 0x80) c = (c - 0x80) | 0x8000000;
      raw.push_back(make_fixnum(c));
    }
  } else if (vectorp(key)) {
    for (uint64_t i = 0; i < xvector(key)->size; ++i) raw.push_back(xvector(key)->items()[i]);
  } else wrong_type(Qarrayp, key);
  Value mpc = find_symbol_value(Q<"meta-prefix-char">);
  std::vector<Value> ev;
  for (Value e : raw) {
    if (fixnump(e) && (xfixnum(e) & 0x8000000) && fixnump(mpc) && xfixnum(mpc) >= 0) {
      ev.push_back(mpc);
      ev.push_back(make_fixnum(xfixnum(e) & ~int64_t(0x8000000)));
    } else {
      ev.push_back(e);
    }
  }
  return ev;
}

static Value keymap_parent(Value map) {
  for (Value l = XCDR(map); consp(l); l = XCDR(l))
    if (XCAR(l) == Q<"keymap">) return l;
  return Qnil;
}

// Look up a single event in MAP (one level, with inheritance). Default
// bindings (t . DEF) only count when T_OK (lookup-key's ACCEPT-DEFAULT).
static Value access_keymap(Value map, Value ev, bool noinherit, bool t_ok = false) {
  Value dflt = Qunbound;
  for (Value l = XCDR(map); consp(l); l = XCDR(l)) {
    Value b = XCAR(l);
    if (b == Q<"keymap">) {
      if (noinherit) return dflt;
      Value r = access_keymap(l, ev, false, t_ok);
      return r == Qunbound ? dflt : r;
    }
    if (consp(b)) {
      if (XCAR(b) == ev || (fixnump(ev) && eql(XCAR(b), ev))) return XCDR(b);
      if (t_ok && XCAR(b) == Qt && dflt == Qunbound) dflt = XCDR(b);
    } else if (pvecp(b, PVec::CharTable) && fixnump(ev) && xfixnum(ev) >= 0 && xfixnum(ev) <= 0x3FFFFF) {
      Value v = aref_value(b, ev);
      if (!nilp(v)) return v;
    } else if (vectorp(b) && fixnump(ev) && xfixnum(ev) >= 0 && uint64_t(xfixnum(ev)) < xvector(b)->size) {
      Value v = xvector(b)->items()[xfixnum(ev)];
      if (!nilp(v)) return v;
    }
  }
  return dflt;
}

// Strip menu-item wrappers: (STRING . DEF), (menu-item NAME DEF ...).
static Value get_keyelt(Value def) {
  for (;;) {
    if (!consp(def)) return def;
    if (XCAR(def) == Q<"keymap">) return def;
    if (stringp(XCAR(def))) { def = XCDR(def); if (consp(def) && stringp(XCAR(def))) def = XCDR(def); continue; }
    if (XCAR(def) == Q<"menu-item">) { def = car(cdr(cdr(def))); continue; }
    return def;
  }
}

static void store_in_keymap(Value map, Value ev, Value def, bool remove) {
  // Char-table slot for plain chars in full keymaps.
  Value tail = map;
  for (Value l = XCDR(map); consp(l); l = XCDR(l)) {
    Value b = XCAR(l);
    if (b == Q<"keymap">) break;   // don't modify parents
    if (pvecp(b, PVec::CharTable) && fixnump(ev) && xfixnum(ev) >= 0 && xfixnum(ev) < 0x400000) {
      aset_value(b, ev, remove ? Qnil : def);
      return;
    }
    if (consp(b) && (XCAR(b) == ev || eql(XCAR(b), ev))) {
      if (remove) xcons(tail)->cdr = XCDR(l);
      else xcons(b)->cdr = def;
      return;
    }
    tail = l;
  }
  if (remove) return;
  // Insert after the keymap symbol, char-table and prompt string.
  Value ins = map;
  while (consp(XCDR(ins)) && (pvecp(XCAR(XCDR(ins)), PVec::CharTable) || stringp(XCAR(XCDR(ins))))) ins = XCDR(ins);
  xcons(ins)->cdr = cons(cons(ev, def), XCDR(ins));
}

static Value lookup_key(Value map, Value key, bool accept_default) {
  map = get_keymap(map, true);
  std::vector<Value> ev = key_events(key);
  if (ev.empty()) return map;
  Value cur = map;
  for (size_t i = 0; i < ev.size(); ++i) {
    Value e = ev[i];
    Value d = access_keymap(cur, e, false, accept_default);
    if (d == Qunbound) d = Qnil;
    d = get_keyelt(d);
    if (i + 1 == ev.size()) return d;
    Value km = get_keymap(d, false);
    if (nilp(km)) return nilp(d) ? Qnil : make_fixnum(int64_t(i + 1));
    cur = km;
  }
  return Qnil;
}

static Value define_key(Value map, Value key, Value def, bool remove) {
  map = get_keymap(map, true);
  std::vector<Value> ev = key_events(key);
  if (ev.empty()) xsignal2(Qargs_out_of_range, key, make_fixnum(0));
  Value cur = map;
  for (size_t i = 0; i + 1 < ev.size(); ++i) {
    Value d = access_keymap(cur, ev[i], true);
    if (d == Qunbound) d = Qnil;
    d = get_keyelt(d);
    Value km = get_keymap(d, false);
    if (nilp(km)) {
      if (!nilp(d)) {
        Value prefix = make_vector(int64_t(i + 1), Qnil);
        for (size_t k = 0; k <= i; ++k) xvector(prefix)->items()[k] = ev[k];
        Value full = make_vector(int64_t(ev.size()), Qnil);
        for (size_t k = 0; k < ev.size(); ++k) xvector(full)->items()[k] = ev[k];
        Value d1 = funcall_lisp(Q<"key-description">, {full});
        Value d2 = funcall_lisp(Q<"key-description">, {prefix});
        xsignal1(Qerror, funcall_lisp(Q<"format-message">, {make_string_auto("Key sequence %s starts with non-prefix key %s"), d1, d2}));
      }
      km = list1(Q<"keymap">);
      store_in_keymap(cur, ev[i], km, false);
    }
    cur = km;
  }
  store_in_keymap(cur, ev.back(), def, remove);
  return def;
}

static std::string single_key_desc(Value ev, bool no_angles) {
  if (fixnump(ev)) {
    int64_t c = xfixnum(ev);
    std::string out;
    if (c & 0x0400000) out += "A-";
    if (c & 0x4000000) out += "C-";
    if (c & 0x1000000) out += "H-";
    if (c & 0x8000000) out += "M-";
    if (c & 0x2000000) out += "S-";
    if (c & 0x0800000) out += "s-";
    c &= 0x3FFFFF;
    if (c < 32) {
      if (c == 27) out += "ESC";
      else if (c == '\t') out += "TAB";
      else if (c == '\r') out += "RET";
      else { out += "C-"; out.push_back(char(c + 96)); }
    } else if (c == 127) out += "DEL";
    else if (c == ' ') out += "SPC";
    else append_char(out, c);
    return out;
  }
  if (symbolp(ev)) {
    std::string n(symbol_name(ev));
    return no_angles ? n : "<" + n + ">";
  }
  if (consp(ev)) return single_key_desc(XCAR(ev), no_angles);
  return "?";
}

EL_INIT(init_keymap) {
  staticpro(&global_map);
  staticpro(&local_map);
  defvar_lisp("meta-prefix-char", make_fixnum(27));
  defvar_lisp("minor-mode-map-alist", Qnil);
  defvar_lisp("minor-mode-overriding-map-alist", Qnil);
  defvar_lisp("emulation-mode-map-alists", Qnil);
  defvar_lisp("overriding-local-map", Qnil);
  defvar_lisp("overriding-terminal-local-map", Qnil);
  {
    // keys_of_keyboard: same entries and order as Emacs.
    Value m = Qnil;
    for (auto [k, f] : std::initializer_list<std::pair<const char*, const char*>>{
             {"delete-frame", "handle-delete-frame"}, {"iconify-frame", "ignore"},
             {"make-frame-visible", "ignore"}, {"save-session", "handle-save-session"},
             {"dbus-event", "dbus-handle-event"}, {"thread-event", "thread-handle-event"},
             {"file-notify", "file-notify-handle-event"},
             {"config-changed-event", "dynamic-setting-handle-config-changed-event"},
             {"focus-in", "handle-focus-in"}, {"focus-out", "handle-focus-out"},
             {"move-frame", "handle-move-frame"}, {"sleep-event", "ignore"}, {"sigusr1", "ignore"},
             {"sigusr2", "ignore"}, {"drag-n-drop", "x-dnd-handle-drag-n-drop-event"},
             {"preedit-text", "x-preedit-text"}})
      m = cons(cons(intern(k), intern(f)), m);
    defvar_lisp("special-event-map", cons(Q<"keymap">, m));
  }
  defvar_lisp("where-is-preferred-modifier", Qnil);
  for (const char* v : {"minibuffer-local-map", "minibuffer-local-ns-map", "minibuffer-local-completion-map",
                        "minibuffer-local-must-match-map", "function-key-map", "local-function-key-map",
                        "input-decode-map", "key-translation-map", "esc-map-placeholder"})
    defvar_lisp(v, list1(Q<"keymap">));
  defvar_lisp("minibuffer-mode-map-placeholder", Qnil);

  DEFUN("make-sparse-keymap", (Opt<Value> prompt) -> Value {
    return prompt ? list2(Q<"keymap">, *prompt) : list1(Q<"keymap">);
  });
  DEFUN("make-keymap", (Opt<Value> prompt) -> Value {
    Value ct = funcall_lisp(Q<"make-char-table">, {Q<"keymap">, Qnil});
    Value tail = prompt ? list1(*prompt) : Qnil;
    return cons(Q<"keymap">, cons(ct, tail));
  });
  DEFUN("keymapp", (Value m) -> bool { return keymapp(m); });
  DEFUN("keymap-parent", (Value m) -> Value { return keymap_parent(get_keymap(m, true)); });
  DEFUN("set-keymap-parent", (Value m, Value parent) -> Value {
    Value map = get_keymap(m, true);
    if (!nilp(parent)) parent = get_keymap(parent, true);
    Value prev = map;
    for (Value l = XCDR(map);; l = XCDR(l)) {
      if (!consp(l) || XCAR(l) == Q<"keymap">) { xcons(prev)->cdr = parent; break; }
      prev = l;
    }
    return parent;
  });
  DEFUN("keymap-prompt", (Value m) -> Value {
    for (Value l = XCDR(get_keymap(m, true)); consp(l); l = XCDR(l)) {
      if (stringp(XCAR(l))) return XCAR(l);
      if (XCAR(l) == Q<"keymap">) break;
    }
    return Qnil;
  });
  DEFUN("define-key", (Value map, Value key, Value def, Opt<Value> remove) -> Value {
    return define_key(map, key, def, bool(remove));
  });
  DEFUN("lookup-key", (Value map, Value key, Opt<Value> accept) -> Value {
    if (consp(map) && !(XCAR(map) == Q<"keymap">)) {
      for (Value l = map; consp(l); l = XCDR(l)) {
        Value r = lookup_key(XCAR(l), key, bool(accept));
        if (!nilp(r) && !fixnump(r)) return r;
      }
      return Qnil;
    }
    return lookup_key(map, key, bool(accept));
  });
  DEFUN("copy-keymap", (Value m) -> Value {
    Value map = get_keymap(m, true);
    Value out = Qnil;
    for (Value l = map; consp(l); l = XCDR(l)) {
      if (!(l == map) && XCAR(l) == Q<"keymap">) {
        Value r = nreverse_list(out);
        Value t = r;
        while (consp(XCDR(t))) t = XCDR(t);
        xcons(t)->cdr = l;
        return r;
      }
      Value b = XCAR(l);
      if (consp(b) && keymapp(XCDR(b)) && consp(XCDR(b))) b = cons(XCAR(b), funcall_lisp(Q<"copy-keymap">, {XCDR(b)}));
      else if (consp(b)) b = cons(XCAR(b), XCDR(b));
      out = cons(b, out);
    }
    return nreverse_list(out);
  });
  DEFUN("map-keymap-internal", (Value fn, Value m) -> Value {
    Value map = get_keymap(m, true);
    for (Value l = XCDR(map); consp(l); l = XCDR(l)) {
      Value b = XCAR(l);
      if (b == Q<"keymap">) return l;
      if (consp(b)) funcall_lisp(fn, {XCAR(b), XCDR(b)});
    }
    return Qnil;
  });
  DEFUN("map-keymap", (Value fn, Value m, Opt<Value> sort) -> Value {
    for (Value map = get_keymap(m, true); consp(map); map = keymap_parent(map)) {
      for (Value l = XCDR(map); consp(l); l = XCDR(l)) {
        Value b = XCAR(l);
        if (b == Q<"keymap">) break;
        if (consp(b)) funcall_lisp(fn, {XCAR(b), XCDR(b)});
        else if (pvecp(b, PVec::CharTable)) funcall_lisp(Q<"map-char-table">, {fn, b});
      }
    }
    return Qnil;
  });
  DEFUN("use-global-map", (Value m) -> Value { global_map = get_keymap(m, true); return Qnil; });
  DEFUN("current-global-map", () -> Value { return global_map; });
  DEFUN("use-local-map", (Value m) -> Value { local_map = nilp(m) ? Qnil : get_keymap(m, true); return Qnil; });
  DEFUN("current-local-map", () -> Value { return local_map; });
  DEFUN("current-minor-mode-maps", () -> Value { return Qnil; });
  DEFUN("current-active-maps", (Opt<Value> olp, Opt<Value> pos) -> Value {
    Value r = nilp(global_map) ? Qnil : list1(global_map);
    if (!nilp(local_map)) r = cons(local_map, r);
    return r;
  });
  DEFUN("key-binding", (Value key, Opt<Value> accept, Opt<Value> nr, Opt<Value> pos) -> Value {
    for (Value m : {local_map, global_map}) {
      if (nilp(m)) continue;
      Value r = lookup_key(m, key, bool(accept));
      if (!nilp(r) && !fixnump(r)) return r;
    }
    return Qnil;
  });
  DEFUN("define-prefix-command", (Sym cmd, Opt<Value> mapvar, Opt<Value> name) -> Value {
    Value map = name ? list2(Q<"keymap">, *name) : list1(Q<"keymap">);
    cmd->function = map;
    if (!mapvar) set_internal(cmd, map);
    else if (!nilp(*mapvar)) set_internal(*mapvar, map);
    return cmd;
  });
  DEFUN("where-is-internal", (Value def, Opt<Value> maps, Opt<Value> first, Opt<Value> noind, Opt<Value> noremap) -> Value {
    return Qnil;
  });
  DEFUN("command-remapping", (Value cmd, Opt<Value> pos, Opt<Value> maps) -> Value { return Qnil; });
  DEFUN("single-key-description", (Value ev, Opt<Value> noangles) -> Value {
    return make_string_auto(single_key_desc(ev, bool(noangles)));
  });
  DEFUN("key-description", (Value keys, Opt<Value> prefix) -> Value {
    std::string out;
    for (Value k : {prefix.value_or(Qnil), keys}) {
      if (nilp(k)) continue;
      std::vector<Value> ev = listp(k) ? std::vector<Value>{} : key_events(k);
      if (consp(k)) for (Value l = k; consp(l); l = XCDR(l)) ev.push_back(XCAR(l));
      for (Value e : ev) {
        if (!out.empty()) out += ' ';
        out += single_key_desc(e, false);
      }
    }
    return make_string_auto(out);
  });
  DEFUN("text-char-description", (Char c) -> Value {
    std::string out;
    if (c.get() < 32) { out = "^"; out.push_back(char(c.get() + 64)); }
    else if (c.get() == 127) out = "^?";
    else append_char(out, c.get());
    return make_string_auto(out);
  });
  DEFUN("event-convert-list", (Value l) -> Value {
    int64_t mods = 0;
    Value base = Qnil;
    for (Value x = l; consp(x); x = XCDR(x)) {
      Value e = XCAR(x);
      if (!consp(XCDR(x))) { base = e; break; }
      if (e == Q<"control">) mods |= 0x4000000;
      else if (e == Q<"meta">) mods |= 0x8000000;
      else if (e == Q<"shift">) mods |= 0x2000000;
      else if (e == Q<"super">) mods |= 0x0800000;
      else if (e == Q<"hyper">) mods |= 0x1000000;
      else if (e == Q<"alt">) mods |= 0x0400000;
    }
    if (fixnump(base)) {
      int64_t c = xfixnum(base);
      if ((mods & 0x4000000) && c >= '@' && c <= '_') { c &= 31; mods &= ~0x4000000; }
      else if ((mods & 0x4000000) && c >= 'a' && c <= 'z') { c &= 31; mods &= ~0x4000000; }
      return make_fixnum(c | mods);
    }
    return base;
  });
  DEFUN("internal-event-symbol-parse-modifiers", (Value s) -> Value { return list1(s); });
  DEFUN("event-symbol-parse-modifiers-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
