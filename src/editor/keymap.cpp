// editor/keymap.cpp — keymaps, a port of keymap.c.
//
// A keymap is (keymap [CHAR-TABLE] [VECTOR] [PROMPT] (EVENT . DEF)... . PARENT).
// Lookups of a single event (access_keymap) compose sub-keymaps found in
// several maps into (keymap MAP1 MAP2 ...), exactly like Emacs, so prefix
// keys bound in both a map and its parent merge.
#include <memory>
#include <string>
#include "editor/buffer.hpp"
#include "editor/events.hpp"
#include "gc/heap.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value aset_value(Value a, Value i, Value v);

static Value current_global_map = Qnil;
static Value mouse_events = Qnil;
static Value exclude_keys = Qnil;
static int64_t where_is_preferred_modifier = 0;

static bool charp(Value v) { return fixnump(v) && xfixnum(v) >= 0 && xfixnum(v) <= MAX_CHAR; }
static bool chartabp(Value v) { return pvecp(v, PVec::CharTable); }
static Value sym_val(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}
static Value meta_prefix_char() {
  Value m = find_symbol_value(Q<"meta-prefix-char">);
  if (fixnump(m) && (xfixnum(m) & meta_modifier)) m = make_fixnum(27);
  return m;
}
static int64_t seq_length(Value s) { return xfixnum(length_value(s)); }
static Value aref(Value a, int64_t i) { return aref_value(a, make_fixnum(i)); }
static Value event_head(Value e) { return consp(e) ? XCAR(e) : e; }
static Value Lcall(Value fn, std::initializer_list<Value> args) { return funcall_lisp(fn, args); }
static Value copy_sequence(Value s) { return Lcall(Q<"copy-sequence">, {s}); }
static Value nconc2(Value a, Value b) {
  if (!consp(a)) return b;
  Value t = a;
  while (consp(XCDR(t))) t = XCDR(t);
  xcons(t)->cdr = b;
  return a;
}
static Value rassq(Value key, Value l) {
  for (; consp(l); l = XCDR(l))
    if (consp(XCAR(l)) && XCDR(XCAR(l)) == key) return XCAR(l);
  return Qnil;
}
// Every element of a string or vector, as Faref sees them (unibyte strings
// give bytes, multibyte strings give characters).
static int64_t check_vector_or_string(Value x) {
  if (vectorp(x)) return int64_t(xvector(x)->size);
  if (stringp(x)) return xstring(x)->size;
  wrong_type(Qarrayp, x);
}

// ------------------------------------------------------------ get_keymap
static Value get_keymap(Value object, bool error_if_not_keymap, bool autoload) {
  for (;;) {
    if (nilp(object)) break;
    if (consp(object) && XCAR(object) == Q<"keymap">) return object;
    Value tem = indirect_function(object);
    if (consp(tem)) {
      if (XCAR(tem) == Q<"keymap">) return tem;
      // Autoload forms for keymaps have `keymap' as their fifth element.
      if ((autoload || !error_if_not_keymap) && XCAR(tem) == Qautoload && symbolp(object)) {
        Value tail = Lcall(Q<"nth">, {make_fixnum(4), tem});
        if (tail == Q<"keymap">) {
          if (autoload) {
            Lcall(Q<"autoload-do-load">, {tem, object, Qnil});
            continue;
          }
          return object;
        }
      }
    }
    break;
  }
  if (error_if_not_keymap) wrong_type(Q<"keymapp">, object);
  return Qnil;
}
static bool keymapp(Value m) { return !nilp(get_keymap(m, false, false)); }

static Value keymap_parent(Value keymap, bool autoload) {
  keymap = get_keymap(keymap, true, autoload);
  Value list = XCDR(keymap);
  for (; consp(list); list = XCDR(list))
    if (keymapp(list)) return list;
  return get_keymap(list, false, autoload);
}

static bool keymap_memberp(Value map, Value maps) {
  if (nilp(map)) return false;
  while (keymapp(maps) && !(map == maps)) maps = keymap_parent(maps, false);
  return map == maps;
}

static Value keymap_prompt(Value map) {
  map = get_keymap(map, false, false);
  while (consp(map)) {
    Value tem = XCAR(map);
    if (stringp(tem)) return tem;
    if (keymapp(tem)) {
      tem = keymap_prompt(tem);
      if (!nilp(tem)) return tem;
    }
    map = XCDR(map);
  }
  return Qnil;
}

// ------------------------------------------------------------ get_keyelt
// Evaluate a menu-item property form; errors give nil (keyboard.c).
static Value menu_item_eval_property(Value sexpr) {
  size_t d = specpdl_depth();
  specbind(Q<"inhibit-redisplay">, Qt);
  Value form = list(
      {Q<"condition-case">, Qnil, sexpr, list2(Qerror, Qnil)});
  Value v;
  try {
    v = Lcall(Q<"eval">, {form, Qnil});
  } catch (...) {
    unbind_to(d);
    throw;
  }
  unbind_to(d);
  return v;
}

// Strip (STRING . DEFN), (menu-item NAME DEFN . PROPS) wrappers. With
// AUTOLOAD, a menu item's :filter is applied to its definition.
static Value get_keyelt(Value object, bool autoload) {
  for (;;) {
    if (!consp(object)) return object;
    if (XCAR(object) == Q<"menu-item">) {
      if (!consp(XCDR(object))) return object;
      object = XCDR(XCDR(object));
      Value tem = object;
      if (consp(object)) object = XCAR(object);
      for (; consp(tem) && consp(XCDR(tem)); tem = XCDR(tem))
        if (XCAR(tem) == Q<":filter"> && autoload) {
          Value filter = XCAR(XCDR(tem));
          object = menu_item_eval_property(list2(filter, list2(Qquote, object)));
          break;
        }
    } else if (stringp(XCAR(object))) {
      object = XCDR(object);
    } else {
      return object;
    }
  }
}

// ------------------------------------------------------------ access_keymap
// Look up a single event IDX in MAP (a keymap or a list of keymaps).
// Returns Qunbound if there is no binding at all, nil for a nil binding.
static Value access_keymap_1(Value map, Value idx, bool t_ok, bool noinherit) {
  idx = event_head(idx);
  if (symbolp(idx)) idx = reorder_modifiers(idx);
  else if (fixnump(idx)) idx = make_fixnum(xfixnum(idx) & (meta_modifier | (meta_modifier - 1)));

  // Meta characters live in the ESC map.
  if (fixnump(idx) && (xfixnum(idx) & meta_modifier)) {
    Value mpc = meta_prefix_char();
    Value event_meta_binding = access_keymap_1(map, mpc, t_ok, noinherit);
    Value event_meta_map = get_keymap(event_meta_binding, false, true);
    if (consp(event_meta_map)) {
      map = event_meta_map;
      idx = make_fixnum(xfixnum(idx) & ~meta_modifier);
    } else if (t_ok) {
      idx = Qt;   // only a default binding can match
    } else {
      return nilp(event_meta_binding) ? Qnil : Qunbound;
    }
  }

  Value t_binding = Qunbound;
  Value retval = Qunbound;
  Value retval_tail = Qnil;
  Value tail = (consp(map) && XCAR(map) == Q<"keymap">) ? XCDR(map) : map;
  for (; consp(tail) || (tail = get_keymap(tail, false, true), consp(tail)); tail = XCDR(tail)) {
    Value val = Qunbound;
    Value binding = XCAR(tail);
    Value submap = get_keymap(binding, false, true);
    if (binding == Q<"keymap">) {
      if (noinherit || nilp(retval)) break;   // the rest is inherited
      if (!(retval == Qunbound)) {
        Value parent_entry = get_keymap(access_keymap_1(tail, idx, t_ok, false), false, true);
        if (keymapp(parent_entry)) {
          if (consp(retval_tail)) {
            xcons(retval_tail)->cdr = parent_entry;
          } else {
            retval_tail = cons(retval, parent_entry);
            retval = cons(Q<"keymap">, retval_tail);
          }
        }
        break;
      }
    } else if (consp(submap)) {
      val = access_keymap_1(submap, idx, t_ok, false);
    } else if (consp(binding)) {
      Value key = XCAR(binding);
      if (key == idx) val = XCDR(binding);
      else if (t_ok && key == Qt) {
        t_binding = XCDR(binding);
        t_ok = false;
      }
    } else if (vectorp(binding)) {
      if (fixnump(idx) && uint64_t(xfixnum(idx)) < xvector(binding)->size)
        val = xvector(binding)->items()[xfixnum(idx)];
    } else if (chartabp(binding)) {
      // Characters with modifiers are not in a char-table; nil there means
      // unbound (t records an explicit nil binding).
      if (fixnump(idx) && xfixnum(idx) >= 0 && (xfixnum(idx) & CHAR_MODIFIER_BITS) == 0) {
        val = aref_value(binding, idx);
        if (nilp(val)) val = Qunbound;
      }
    }

    if (!(val == Qunbound)) {
      if (val == Qt) val = Qnil;   // shadows parents, not lower-precedence maps
      val = get_keyelt(val, true);
      if (!keymapp(val)) {
        if (nilp(retval) || retval == Qunbound) retval = val;
        if (!nilp(val)) break;   // shadows everything that follows
      } else if (nilp(retval) || retval == Qunbound) {
        retval = val;
      } else if (consp(retval_tail)) {
        xcons(retval_tail)->cdr = list1(val);
        retval_tail = XCDR(retval_tail);
      } else {
        retval_tail = list1(val);
        retval = cons(Q<"keymap">, cons(retval, retval_tail));
      }
    }
  }
  return retval == Qunbound ? get_keyelt(t_binding, true) : retval;
}

static Value access_keymap(Value map, Value idx, bool t_ok, bool noinherit) {
  Value val = access_keymap_1(map, idx, t_ok, noinherit);
  return val == Qunbound ? Qnil : val;
}

// ------------------------------------------------------------ map_keymap
// Calls f(key, binding) for every binding of one keymap level; returns the
// tail where the parent starts. Char-table ranges come as (FROM . TO).
template <class F>
static void map_char_table_runs(Value ct, F&& f) {
  CharTableObj* t = xchartab(ct);
  GcVec runs;   // triples: from, to, value
  Value dflt = t->dflt;
  t->for_each_run([&](int64_t a, int64_t b, Value v) {
    Value eff = nilp(v) ? dflt : v;
    if (nilp(eff)) return;
    runs.push_back(make_fixnum(a));
    runs.push_back(make_fixnum(b));
    runs.push_back(eff);
  });
  for (size_t i = 0; i + 2 < runs.size(); i += 3) {
    Value a = runs[i], b = runs[i + 1];
    Value key = a == b ? a : cons(a, b);
    f(key, runs[i + 2]);
  }
}

template <class F>
static Value map_keymap_internal(Value map, F&& fun) {
  auto item = [&](Value key, Value val) {
    if (val == Qt) val = Qnil;
    fun(key, val);
  };
  Value tail = (consp(map) && XCAR(map) == Q<"keymap">) ? XCDR(map) : map;
  for (; consp(tail) && !(XCAR(tail) == Q<"keymap">); tail = XCDR(tail)) {
    Value binding = XCAR(tail);
    if (keymapp(binding)) break;   // an embedded parent
    if (consp(binding)) {
      item(XCAR(binding), XCDR(binding));
    } else if (vectorp(binding)) {
      int64_t len = int64_t(xvector(binding)->size);
      for (int64_t c = 0; c < len; ++c) item(make_fixnum(c), xvector(binding)->items()[c]);
    } else if (chartabp(binding)) {
      map_char_table_runs(binding, item);
    }
  }
  return tail;
}

template <class F>
static void map_keymap(Value map, F&& fun, bool autoload) {
  map = get_keymap(map, true, autoload);
  while (consp(map)) {
    if (keymapp(XCAR(map))) {
      map_keymap(XCAR(map), fun, autoload);
      map = XCDR(map);
    } else {
      map = map_keymap_internal(map, fun);
    }
    if (!consp(map)) map = get_keymap(map, false, autoload);
  }
}

// ------------------------------------------------------------ store_in_keymap
static Value store_in_keymap(Value keymap, Value idx, Value def, bool remove) {
  if (idx == Q<"keymap">) error("`keymap' is reserved for embedded parent maps");
  if (consp(def) && (XCAR(def) == Q<"menu-item"> || stringp(XCAR(def)))) def = cons(XCAR(def), XCDR(def));
  if (!consp(keymap) || !(XCAR(keymap) == Q<"keymap">)) error("Attempt to define a key in a non-keymap");

  if (consp(idx) && charp(XCAR(idx))) {
    if (!charp(XCDR(idx))) wrong_type(Q<"characterp">, XCDR(idx));
  } else {
    idx = event_head(idx);
  }
  if (symbolp(idx)) idx = reorder_modifiers(idx);
  else if (fixnump(idx)) idx = make_fixnum(xfixnum(idx) & (meta_modifier | (meta_modifier - 1)));

  // Insert new bindings after any vector or char-table, so dense lookups
  // stay fast; otherwise right after the `keymap' symbol.
  Value insertion_point = keymap;
  for (Value tail = XCDR(keymap); consp(tail); tail = XCDR(tail)) {
    Value elt = XCAR(tail);
    if (vectorp(elt)) {
      int64_t size = int64_t(xvector(elt)->size);
      if (fixnump(idx) && xfixnum(idx) >= 0 && xfixnum(idx) < size) {
        xvector(elt)->items()[xfixnum(idx)] = def;
        return def;
      } else if (consp(idx) && charp(XCAR(idx))) {
        int64_t from = xfixnum(XCAR(idx)), to = xfixnum(XCDR(idx));
        if (to >= size) to = size - 1;
        for (; from <= to; ++from) xvector(elt)->items()[from] = def;
        if (to == xfixnum(XCDR(idx))) return def;
      }
      insertion_point = tail;
    } else if (chartabp(elt)) {
      Value sdef = remove ? Qnil : nilp(def) ? Qt : def;
      if (fixnump(idx) && xfixnum(idx) >= 0 && !(xfixnum(idx) & CHAR_MODIFIER_BITS)) {
        aset_value(elt, idx, sdef);
        return def;
      } else if (consp(idx) && charp(XCAR(idx))) {
        xchartab(elt)->set_range(xfixnum(XCAR(idx)), xfixnum(XCDR(idx)), sdef);
        return def;
      }
      insertion_point = tail;
    } else if (consp(elt)) {
      if (XCAR(elt) == Q<"keymap">) {
        // A sub keymap built by a lookup that found two bindings: update it.
        tail = insertion_point = elt;
      } else if (idx == XCAR(elt)) {
        if (remove) insertion_point = Lcall(Q<"delq">, {elt, insertion_point});
        else xcons(elt)->cdr = def;
        return def;
      } else if (consp(idx) && charp(XCAR(idx)) && charp(XCAR(elt))) {
        int64_t from = xfixnum(XCAR(idx)), to = xfixnum(XCDR(idx));
        if (from <= xfixnum(XCAR(elt)) && to >= xfixnum(XCAR(elt))) {
          if (remove) insertion_point = Lcall(Q<"delq">, {elt, insertion_point});
          else xcons(elt)->cdr = def;
          if (from == to) return def;
        }
      }
    } else if (elt == Q<"keymap">) {
      break;   // start of an inherited keymap: insert before it
    }
  }
  if (!remove) {
    Value elt;
    if (consp(idx) && charp(XCAR(idx))) {
      elt = make_char_table(Q<"keymap">, Qnil);
      xchartab(elt)->set_range(xfixnum(XCAR(idx)), xfixnum(XCDR(idx)), nilp(def) ? Qt : def);
    } else {
      elt = cons(idx, def);
    }
    xcons(insertion_point)->cdr = cons(elt, XCDR(insertion_point));
  }
  return def;
}

// ------------------------------------------------------------ copy-keymap
static Value copy_keymap_1(Value keymap, int depth);

static Value copy_keymap_item(Value elt, int depth) {
  if (!consp(elt)) return elt;
  Value res = elt, tem = elt;
  if (XCAR(tem) == Q<"menu-item">) {
    res = elt = cons(XCAR(tem), XCDR(tem));
    tem = XCDR(elt);
    if (consp(tem)) {
      xcons(elt)->cdr = cons(XCAR(tem), XCDR(tem));
      elt = XCDR(elt);
      tem = XCDR(elt);
    }
    if (consp(tem)) {
      xcons(elt)->cdr = cons(XCAR(tem), XCDR(tem));
      elt = XCDR(elt);
      tem = XCAR(elt);
      if (consp(tem) && XCAR(tem) == Q<"keymap">) xcons(elt)->car = copy_keymap_1(tem, depth);
    }
  } else if (stringp(XCAR(tem))) {
    res = elt = cons(XCAR(tem), XCDR(tem));
    tem = XCDR(elt);
    if (consp(tem) && stringp(XCAR(tem))) {
      xcons(elt)->cdr = cons(XCAR(tem), XCDR(tem));
      elt = XCDR(elt);
      tem = XCDR(elt);
    }
    if (consp(tem) && XCAR(tem) == Q<"keymap">) xcons(elt)->cdr = copy_keymap_1(tem, depth);
  } else if (XCAR(tem) == Q<"keymap">) {
    res = copy_keymap_1(elt, depth);
  }
  return res;
}

static Value copy_keymap_1(Value keymap, int depth) {
  if (depth > 100) error("Possible infinite recursion when copying keymap");
  keymap = get_keymap(keymap, true, false);
  Value copy = list1(Q<"keymap">), tail = copy;
  keymap = XCDR(keymap);
  while (consp(keymap) && !(XCAR(keymap) == Q<"keymap">)) {
    Value elt = XCAR(keymap);
    if (chartabp(elt)) {
      elt = copy_char_table(elt);
      Value ct = elt;
      map_char_table_runs(ct, [&](Value key, Value v) {
        Value nv = copy_keymap_item(v, depth + 1);
        if (consp(key)) xchartab(ct)->set_range(xfixnum(XCAR(key)), xfixnum(XCDR(key)), nv);
        else xchartab(ct)->set(xfixnum(key), nv);
      });
    } else if (vectorp(elt)) {
      elt = copy_sequence(elt);
      for (uint64_t i = 0; i < xvector(elt)->size; ++i)
        xvector(elt)->items()[i] = copy_keymap_item(xvector(elt)->items()[i], depth + 1);
    } else if (consp(elt)) {
      if (XCAR(elt) == Q<"keymap">) elt = copy_keymap_1(elt, depth + 1);
      else elt = cons(XCAR(elt), copy_keymap_item(XCDR(elt), depth + 1));
    }
    xcons(tail)->cdr = list1(elt);
    tail = XCDR(tail);
    keymap = XCDR(keymap);
  }
  xcons(tail)->cdr = keymap;
  return copy;
}

// ------------------------------------------------------------ key descriptions
static void push_key_description(int64_t ch, std::string& p) {
  // Clear the meaningless bits above the meta bit.
  int64_t c = ch & (meta_modifier | (meta_modifier - 1));
  int64_t c2 = c & ~CHAR_MODIFIER_BITS;
  if (!(c2 >= 0 && c2 <= MAX_CHAR)) {
    p += "[" + std::to_string(int32_t(c)) + "]";
    return;
  }
  bool tab_as_ci = c2 == '\t' && (c & meta_modifier);
  if (c & alt_modifier) { p += "A-"; c -= alt_modifier; }
  if ((c & ctrl_modifier) || (c2 < ' ' && c2 != 27 && c2 != '\t' && c2 != '\r') || tab_as_ci) {
    p += "C-";
    c &= ~ctrl_modifier;
  }
  if (c & hyper_modifier) { p += "H-"; c -= hyper_modifier; }
  if (c & meta_modifier) { p += "M-"; c -= meta_modifier; }
  if (c & shift_modifier) { p += "S-"; c -= shift_modifier; }
  if (c & super_modifier) { p += "s-"; c -= super_modifier; }
  if (c < 040) {
    if (c == 033) p += "ESC";
    else if (tab_as_ci) p += "i";
    else if (c == '\t') p += "TAB";
    else if (c == '\r') p += "RET";
    else if (c > 0 && c <= 26) p.push_back(char(c + 0140));
    else p.push_back(char(c + 0100));
  } else if (c == 0177) {
    p += "DEL";
  } else if (c == ' ') {
    p += "SPC";
  } else if (c < 128) {
    p.push_back(char(c));
  } else {
    append_char(p, c);
  }
}

static Value single_key_description(Value key, bool no_angles) {
  if (consp(key) && lucid_event_type_list_p(key)) key = event_convert_list(key);
  if (consp(key) && fixnump(XCAR(key)) && fixnump(XCDR(key))) {
    // An interval from a map-char-table.
    Value parts[3] = {single_key_description(XCAR(key), no_angles), make_unibyte_string(".."),
                      single_key_description(XCDR(key), no_angles)};
    return Fconcat(parts, 3);
  }
  key = event_head(key);
  if (fixnump(key)) {
    std::string s;
    push_key_description(xfixnum(key), s);
    return make_string(s, true);
  }
  if (symbolp(key)) {
    if (no_angles) return xsymbol(key)->name;
    std::string_view sym = symbol_name(key);
    size_t len = sym.size(), i = 0;
    // The modifier prefix ("C-M-") stays outside the angle brackets.
    while (len >= 3 && i < len - 3 && sym[i + 1] == '-' && std::string_view("CMSsHA").find(sym[i]) != std::string_view::npos)
      i += 2;
    std::string out(sym.substr(0, i));
    out += '<';
    out += sym.substr(i);
    out += '>';
    return make_string_auto(out);
  }
  if (stringp(key)) return copy_sequence(key);
  error("KEY must be an integer, cons, symbol, or string");
}

static Value key_description(Value keys, Value prefix) {
  Value mpc = meta_prefix_char();
  bool add_meta = false;
  GcVec args;
  Value sep = make_unibyte_string(" ");
  for (Value list : {prefix, keys}) {
    if (!(nilp(list) || stringp(list) || vectorp(list) || consp(list))) wrong_type(Qarrayp, list);
    GcVec elts;
    if (stringp(list)) {
      bool mb = xstring(list)->multibyte();
      for (int64_t c : string_to_chars(list)) {
        if (!mb && (c & 0200)) c ^= 0200 | meta_modifier;
        elts.push_back(make_fixnum(c));
      }
    } else if (vectorp(list)) {
      for (uint64_t i = 0; i < xvector(list)->size; ++i) elts.push_back(xvector(list)->items()[i]);
    } else {
      for (Value l = list; consp(l); l = XCDR(l)) elts.push_back(XCAR(l));
    }
    for (Value key : elts) {
      if (add_meta) {
        if (!fixnump(key) || key == mpc || (xfixnum(key) & meta_modifier)) {
          args.push_back(single_key_description(mpc, false));
          args.push_back(sep);
          if (key == mpc) continue;
        } else {
          key = make_fixnum(xfixnum(key) | meta_modifier);
        }
        add_meta = false;
      } else if (key == mpc) {
        add_meta = true;
        continue;
      }
      args.push_back(single_key_description(key, false));
      args.push_back(sep);
    }
  }
  if (add_meta) {
    args.push_back(single_key_description(mpc, false));
    return Fconcat(args.data(), int64_t(args.size()));
  }
  if (args.empty()) return make_unibyte_string("");
  return Fconcat(args.data(), int64_t(args.size()) - 1);
}

// ------------------------------------------------------------ define-key / lookup-key
static Value possibly_translate_key_sequence(Value key) {
  if (vectorp(key) && xvector(key)->size == 1 && stringp(xvector(key)->items()[0])) {
    // KEY is on the ["C-c"] format.
    Value s = xvector(key)->items()[0];
    if (nilp(Lcall(Q<"fboundp">, {Q<"key-valid-p">})))
      xsignal2(Qerror, make_string_auto("`key-valid-p' is not defined, so this syntax can't be used: %s"), key);
    if (nilp(Lcall(Q<"key-valid-p">, {s}))) return key;
    key = Lcall(Q<"key-parse">, {s});
    if (check_vector_or_string(key) == 0) xsignal2(Qerror, make_string_auto("Invalid `key-parse' syntax: %S"), key);
  }
  return key;
}

static void silly_event_symbol_error(Value c) {
  Value parsed = parse_modifiers(c);
  int64_t modifiers = xfixnum(XCAR(XCDR(parsed)));
  Value base = XCAR(parsed);
  Value assoc = Lcall(Q<"assoc">, {xsymbol(base)->name, exclude_keys});
  if (nilp(assoc)) return;
  std::string new_mods;
  if (modifiers & alt_modifier) new_mods += "\\A-";
  if (modifiers & ctrl_modifier) new_mods += "\\C-";
  if (modifiers & hyper_modifier) new_mods += "\\H-";
  if (modifiers & meta_modifier) new_mods += "\\M-";
  if (modifiers & shift_modifier) new_mods += "\\S-";
  if (modifiers & super_modifier) new_mods += "\\s-";
  c = reorder_modifiers(c);
  std::string keystring = new_mods + std::string(xstring(XCDR(assoc))->sv());
  std::string name(symbol_name(c));
  error("To bind the key %s, use [?%s], not [%s]", name.c_str(), keystring.c_str(), name.c_str());
}

static Value define_as_prefix(Value keymap, Value c) {
  Value cmd = list1(Q<"keymap">);
  store_in_keymap(keymap, c, cmd, false);
  return cmd;
}

static Value define_key(Value keymap, Value key, Value def, bool remove) {
  keymap = get_keymap(keymap, true, true);
  int64_t length = check_vector_or_string(key);
  if (length == 0) return Qnil;
  int64_t meta_bit = (vectorp(key) || (stringp(key) && xstring(key)->multibyte())) ? meta_modifier : 0x80;

  if (vectorp(def) && xvector(def)->size > 0 && consp(xvector(def)->items()[0])) {
    // An XEmacs-style keyboard macro.
    int64_t n = int64_t(xvector(def)->size);
    Value tmp = make_vector(n, Qnil);
    for (int64_t i = n - 1; i >= 0; --i) {
      Value defi = xvector(def)->items()[i];
      if (consp(defi) && lucid_event_type_list_p(defi)) defi = event_convert_list(defi);
      xvector(tmp)->items()[i] = defi;
    }
    def = tmp;
  }

  key = possibly_translate_key_sequence(key);
  length = check_vector_or_string(key);
  Value mpc = meta_prefix_char();
  bool metized = false;
  int64_t idx = 0;
  for (;;) {
    Value c = aref(key, idx);
    if (consp(c)) {
      if (lucid_event_type_list_p(c)) c = event_convert_list(c);
      else if (charp(XCAR(c)) && !charp(XCDR(c))) wrong_type(Q<"characterp">, XCDR(c));
    }
    if (symbolp(c)) silly_event_symbol_error(c);
    if (fixnump(c) && (xfixnum(c) & meta_bit) && !metized) {
      c = mpc;
      metized = true;
    } else {
      if (fixnump(c)) c = make_fixnum(xfixnum(c) & ~meta_bit);
      metized = false;
      ++idx;
    }
    if (!fixnump(c) && !symbolp(c) && (!consp(c) || (fixnump(XCAR(c)) && idx != length)))
      Lcall(Q<"message">, {make_string_auto("Key sequence contains invalid event %S"), c});
    if (idx == length) return store_in_keymap(keymap, c, def, remove);

    Value cmd = access_keymap(keymap, c, false, true);
    if (nilp(cmd)) cmd = define_as_prefix(keymap, c);   // undefined: make it a prefix
    keymap = get_keymap(cmd, false, true);
    if (!consp(keymap)) {
      const char* trailing_esc = (c == mpc && metized) ? (idx == 0 ? "ESC" : " ESC") : "";
      Value d1 = key_description(key, Qnil);
      Value d2 = key_description(Lcall(Q<"substring">, {key, make_fixnum(0), make_fixnum(idx)}), Qnil);
      std::string s1(xstring(d1)->sv()), s2(xstring(d2)->sv());
      error("Key sequence %s starts with non-prefix key %s%s", s1.c_str(), s2.c_str(), trailing_esc);
    }
  }
}

static Value lookup_key_1(Value keymap, Value key, Value accept_default) {
  bool t_ok = !nilp(accept_default);
  if (!consp(keymap) && !nilp(keymap)) keymap = get_keymap(keymap, true, true);
  int64_t length = check_vector_or_string(key);
  if (length == 0) return keymap;
  key = possibly_translate_key_sequence(key);
  length = check_vector_or_string(key);
  bool unibyte_string = stringp(key) && !xstring(key)->multibyte();
  int64_t idx = 0;
  for (;;) {
    Value c = aref(key, idx++);
    if (consp(c) && lucid_event_type_list_p(c)) c = event_convert_list(c);
    // The 8th bit of unibyte string chars is the meta modifier.
    if (unibyte_string && fixnump(c) && (xfixnum(c) & 0x80))
      c = make_fixnum((xfixnum(c) | meta_modifier) & ~int64_t(0x80));
    if (!fixnump(c) && !symbolp(c) && !consp(c) && !stringp(c))
      Lcall(Q<"message">, {make_string_auto("Key sequence contains invalid event %S"), c});
    Value cmd = access_keymap(keymap, c, t_ok, false);
    if (idx == length) return cmd;
    keymap = get_keymap(cmd, false, true);
    if (!consp(keymap)) return make_fixnum(idx);
  }
}

// Menu definitions may use mixed-case symbols or spaces instead of dashes
// (old easy-menu-define); lookup-key accepts both (Bug#50752).
static Value lookup_key(Value keymap, Value key, Value accept_default) {
  Value found = lookup_key_1(keymap, key, accept_default);
  if (!nilp(found) && !fixnump(found)) return found;
  if (!vectorp(key) || xvector(key)->size == 0 || !(xvector(key)->items()[0] == Q<"menu-bar">)) return found;

  int64_t key_len = int64_t(xvector(key)->size);
  Value new_key = make_vector(key_len, Qnil);
  for (int tbl_num = 0; tbl_num < 2; ++tbl_num) {
    Value table = tbl_num == 1 ? Lcall(Q<"current-case-table">, {}) : Qnil;
    for (int64_t i = 0; i < key_len; ++i) {
      Value item = xvector(key)->items()[i];
      if (!symbolp(item)) {
        xvector(new_key)->items()[i] = item;
        continue;
      }
      Value key_item = xsymbol(item)->name;
      Value new_item;
      if (!xstring(key_item)->multibyte()) {
        new_item = Lcall(Q<"downcase">, {key_item});
      } else {
        std::string out;
        for (int64_t ch : string_to_chars(key_item)) {
          Value conv = tbl_num == 0 ? Lcall(Q<"get-char-code-property">, {make_fixnum(ch), Q<"lowercase">})
                                    : aref_value(table, make_fixnum(ch));
          append_char(out, fixnump(conv) ? xfixnum(conv) : ch);
        }
        new_item = make_string(out, true);
      }
      xvector(new_key)->items()[i] = Lcall(Q<"intern">, {new_item});
    }
    found = lookup_key_1(keymap, new_key, accept_default);
    if (!nilp(found) && !fixnump(found)) break;

    // Then "foo bar baz" -> "foo-bar-baz".
    for (int64_t i = 0; i < key_len; ++i) {
      Value it = xvector(new_key)->items()[i];
      if (!symbolp(it)) continue;
      String* lc = xstring(xsymbol(it)->name);
      std::string bytes(lc->sv());
      if (bytes.find(' ') == std::string::npos) continue;
      for (char& ch : bytes)
        if (ch == ' ') ch = '-';
      xvector(new_key)->items()[i] = Lcall(Q<"intern">, {make_string(bytes, lc->multibyte())});
    }
    found = lookup_key_1(keymap, new_key, accept_default);
    if (!nilp(found) && !fixnump(found)) break;
  }
  return found;
}

// ------------------------------------------------------------ active maps
static void current_minor_maps(GcVec& modes, GcVec& maps) {
  Value emulation_alists = sym_val(Q<"emulation-mode-map-alists">);
  Value lists[2] = {sym_val(Q<"minor-mode-overriding-map-alist">), sym_val(Q<"minor-mode-map-alist">)};
  for (int list_number = 0; list_number < 2; ++list_number) {
    Value alist;
    if (consp(emulation_alists)) {
      alist = XCAR(emulation_alists);
      emulation_alists = XCDR(emulation_alists);
      if (symbolp(alist)) alist = find_symbol_value(alist);
      list_number = -1;
    } else {
      alist = lists[list_number];
    }
    for (; consp(alist); alist = XCDR(alist)) {
      Value assoc = XCAR(alist);
      if (!consp(assoc)) continue;
      Value var = XCAR(assoc);
      if (!symbolp(var)) continue;
      Value val = find_symbol_value(var);
      if (val == Qunbound || nilp(val)) continue;
      // An entry in minor-mode-overriding-map-alist hides the normal one.
      if (list_number == 1 && !nilp(assq_value(var, lists[0]))) continue;
      Value temp = indirect_function(XCDR(assoc));
      if (!nilp(temp)) {
        modes.push_back(var);
        maps.push_back(temp);
      }
    }
  }
}

static Value get_local_map(int64_t position, BufferObj* b, Value bufv, Value type) {
  if (position < b->begv) position = b->begv;
  if (position > b->zv) position = b->zv;
  // Ignore narrowing, so a local map stays valid in an empty visible region.
  int64_t ob = b->begv, oz = b->zv;
  b->begv = 1;
  b->zv = b->z();
  Value prop;
  try {
    // The char at POSITION first (what a mouse click is "on"), then
    // what text inserted there would inherit.
    prop = Lcall(Q<"get-char-property">, {make_fixnum(position), type, bufv});
    if (nilp(prop)) prop = Lcall(Q<"get-pos-property">, {make_fixnum(position), type, bufv});
  } catch (...) {
    b->begv = ob;
    b->zv = oz;
    throw;
  }
  b->begv = ob;
  b->zv = oz;
  prop = get_keymap(prop, false, false);
  if (consp(prop)) return prop;
  if (type == Q<"keymap">) return Qnil;
  return b->keymap;
}

static Value current_active_maps(Value olp, Value position) {
  Value keymaps = list1(current_global_map);
  Value saved = current_buffer_value();
  auto switch_to_window_buffer = [&](Value window) {
    Value wb = Lcall(Q<"window-buffer">, {window});
    if (pvecp(wb, PVec::Buffer) && !(wb == saved)) Lcall(Q<"set-buffer">, {wb});
  };
  try {
    if (consp(position)) {
      Value window = XCAR(position);
      if (!nilp(Lcall(Q<"windowp">, {window}))) switch_to_window_buffer(window);
    } else if (!nilp(Lcall(Q<"window-live-p">, {position}))) {
      switch_to_window_buffer(position);
    }

    Value otlp = sym_val(Q<"overriding-terminal-local-map">);
    Value olm = sym_val(Q<"overriding-local-map">);
    if (!nilp(olp) && nilp(otlp) && !nilp(olm)) keymaps = cons(olm, keymaps);

    if (nilp(XCDR(keymaps))) {
      BufferObj* b = current_buffer();
      Value bv = current_buffer_value();
      int64_t pt = fixnump(position) ? xfixnum(position)
                   : pvecp(position, PVec::Marker) ? xfixnum(Lcall(Q<"marker-position">, {position}))
                                                   : b->pt;
      if (!(b->begv <= pt && pt <= b->zv)) args_out_of_range(bv, position);
      // Usually the buffer's local map, unless a `local-map' property says otherwise.
      Value local_map = get_local_map(pt, b, bv, Q<"local-map">);
      Value keymap = get_local_map(pt, b, bv, Q<"keymap">);

      if (consp(position)) {
        Value string = Lcall(Q<"nth">, {make_fixnum(4), position});
        local_map = Qnil;
        keymap = Qnil;
        // A click on a string (mode line, overlay or display string):
        // its own `local-map' and `keymap' properties come first.
        if (consp(string) && stringp(XCAR(string))) {
          Value pos = XCDR(string);
          string = XCAR(string);
          if (fixnump(pos) && xfixnum(pos) >= 0 && xfixnum(pos) < xstring(string)->size) {
            local_map = Lcall(Q<"get-text-property">, {pos, Q<"local-map">, string});
            keymap = Lcall(Q<"get-text-property">, {pos, Q<"keymap">, string});
          }
        }
        Value buffer_posn = Lcall(Q<"posn-point">, {position});
        if (fixnump(buffer_posn) && xfixnum(buffer_posn) >= 1 && xfixnum(buffer_posn) <= b->z()) {
          if (nilp(local_map)) local_map = get_local_map(xfixnum(buffer_posn), b, bv, Q<"local-map">);
          if (nilp(keymap)) keymap = get_local_map(xfixnum(buffer_posn), b, bv, Q<"keymap">);
        }
        if (nilp(local_map)) local_map = b->keymap;
      }

      if (!nilp(local_map)) keymaps = cons(local_map, keymaps);
      GcVec modes, maps;
      current_minor_maps(modes, maps);
      for (size_t i = maps.size(); i-- > 0;)
        if (!nilp(maps[i])) keymaps = cons(maps[i], keymaps);
      if (!nilp(keymap)) keymaps = cons(keymap, keymaps);
      if (!nilp(olp) && !nilp(otlp)) keymaps = cons(otlp, keymaps);
    }
  } catch (...) {
    if (!(current_buffer_value() == saved)) Lcall(Q<"set-buffer">, {saved});
    throw;
  }
  if (!(current_buffer_value() == saved)) Lcall(Q<"set-buffer">, {saved});
  return keymaps;
}

static Value key_binding(Value key, Value accept_default, Value no_remap, Value position);

static Value command_remapping(Value command, Value position, Value keymaps) {
  if (!symbolp(command)) return Qnil;
  Value vec = make_vector(2, Q<"remap">);
  xvector(vec)->items()[1] = command;
  Value r = nilp(keymaps) ? key_binding(vec, Qnil, Qt, position) : lookup_key(keymaps, vec, Qnil);
  return fixnump(r) ? Qnil : r;
}

static Value key_binding(Value key, Value accept_default, Value no_remap, Value position) {
  if (nilp(position) && vectorp(key)) {
    int64_t n = int64_t(xvector(key)->size);
    if (n == 0) return Qnil;
    // Mouse events may have a symbolic prefix (mode-line, scroll-bar...).
    Value event = xvector(key)->items()[symbolp(xvector(key)->items()[0]) && n > 1 ? 1 : 0];
    if (consp(event) && consp(XCDR(event))) {
      Value kind = get(event_head(event), Q<"event-kind">);
      if (kind == Q<"mouse-click">) position = XCAR(XCDR(event));
    }
  }
  Value value = lookup_key(current_active_maps(Qt, position), key, accept_default);
  if (nilp(value) || fixnump(value)) return Qnil;
  // An interactive command found by the ordinary lookup may be remapped.
  if (nilp(no_remap) && symbolp(value)) {
    Value value1 = command_remapping(value, position, Qnil);
    if (!nilp(value1)) value = value1;
  }
  return value;
}

// ------------------------------------------------------------ accessible-keymaps
static Value append_key(Value key_sequence, Value key) {
  return Lcall(Q<"vconcat">, {key_sequence, list1(key)});
}

static Value accessible_keymaps(Value keymap, Value prefix) {
  Value maps;
  int64_t prefixlen = nilp(prefix) ? 0 : seq_length(prefix);
  if (!nilp(prefix)) {
    // Start with the keymap for PREFIX, so no time is spent on other prefixes.
    Value tem = lookup_key(keymap, prefix, Qt);
    tem = get_keymap(tem, false, false);
    if (nilp(tem)) return Qnil;
    if (stringp(prefix)) {
      std::vector<int64_t> cs = string_to_chars(prefix);
      Value copy = make_vector(int64_t(cs.size()), Qnil);
      for (size_t i = 0; i < cs.size(); ++i) {
        int64_t c = cs[i];
        if (c < 256 && (c & 0200)) c ^= 0200 | meta_modifier;
        xvector(copy)->items()[i] = make_fixnum(c);
      }
      prefix = copy;
    }
    maps = list1(cons(prefix, tem));
  } else {
    maps = list1(cons(make_vector(0, Qnil), get_keymap(keymap, true, false)));
  }

  // Breadth-first: TAIL is the queue, MAPS every node visited.
  Value mpc = meta_prefix_char();
  for (Value tail = maps; consp(tail); tail = XCDR(tail)) {
    Value thismap = cdr(XCAR(tail));
    Value thisseq = car(XCAR(tail));
    int64_t last = seq_length(thisseq) - 1;
    bool is_metized_seq = last >= 0 && last >= prefixlen && aref(thisseq, last) == mpc;
    if (!consp(thismap)) continue;
    map_keymap(
        thismap,
        [&](Value key, Value cmd) {
          bool is_metized = is_metized_seq && fixnump(key);
          cmd = get_keymap(get_keyelt(cmd, false), false, false);
          if (nilp(cmd)) return;
          // Look for and break cycles.
          Value m = maps, tem;
          while (!nilp(tem = rassq(cmd, m))) {
            Value pfx = XCAR(tem);
            int64_t lim = seq_length(pfx);
            if (lim <= seq_length(thisseq)) {
              int64_t i = 0;
              while (i < lim && aref(pfx, i) == aref(thisseq, i)) ++i;
              if (i >= lim) return;   // pfx is a prefix of thisseq: a cycle
            }
            m = XCDR(memq_value(tem, m));
          }
          if (is_metized) {
            // ESC followed by a char from a keymap table: fold into M-char.
            Value seq = copy_sequence(thisseq);
            aset_value(seq, make_fixnum(last), make_fixnum(xfixnum(key) | meta_modifier));
            xcons(tail)->cdr = cons(cons(seq, cmd), XCDR(tail));
          } else {
            nconc2(tail, list1(cons(append_key(thisseq, key), cmd)));
          }
        },
        false);
  }
  return maps;
}

// ------------------------------------------------------------ where-is-internal
static Value shadow_lookup(Value keymap, Value key, Value accept_default, bool remap) {
  Value value = lookup_key(keymap, key, accept_default);
  if (fixnump(value) && xfixnum(value) >= 0) return Qnil;   // KEY is too long
  if (!nilp(value) && remap && symbolp(value)) {
    Value remapping = command_remapping(value, Qnil, keymap);
    return !nilp(remapping) ? remapping : value;
  }
  return value;
}

// 0 if SEQ uses non-preferred modifiers or non-char events; 2 if it uses
// where_is_preferred_modifier; 1 otherwise.
static int preferred_sequence_p(Value seq) {
  int64_t len = seq_length(seq);
  int result = 1;
  for (int64_t i = 0; i < len; ++i) {
    Value elt = aref(seq, i);
    if (!fixnump(elt)) return 0;
    int64_t modifiers = xfixnum(elt) & (CHAR_MODIFIER_BITS & ~meta_modifier);
    if (modifiers == where_is_preferred_modifier) result = 2;
    else if (modifiers) return 0;
  }
  return result;
}

// Bindings of DEFINITION in KEYMAPS, "longest to shortest", including
// shadowed, duplicate and remapping bindings.
static Value where_is_internal(Value definition, Value keymaps, bool noindirect, bool nomenus) {
  // Emacs caches the menu-bar case (NOMENUS && !NOINDIRECT) in a hash
  // table keyed with `eql'; matching with eql here gives the same answers.
  bool eql_match = nomenus && !noindirect;
  Value maps = Qnil;
  for (Value f = keymaps; consp(f); f = XCDR(f))
    maps = nconc2(maps, accessible_keymaps(get_keymap(XCAR(f), true, false), Qnil));
  Value sequences = Qnil;
  Value mpc = meta_prefix_char();
  for (; consp(maps); maps = XCDR(maps)) {
    Value thisseq = car(XCAR(maps));
    Value map = cdr(XCAR(maps));
    int64_t last = seq_length(thisseq) - 1;
    bool last_is_meta = last >= 0 && aref(thisseq, last) == mpc;
    Value tem;
    // Without menus, skip menu-bar, tool-bar, mouse prefixes and the like.
    if (nomenus && last >= 0 && symbolp(tem = aref(thisseq, 0)) &&
        !nilp(memq_value(XCAR(parse_modifiers(tem)), mouse_events)))
      continue;
    if (!consp(map)) continue;
    map_keymap(
        map,
        [&](Value key, Value binding) {
          if (!noindirect) binding = get_keyelt(binding, false);
          bool match = eql_match ? eql(binding, definition)
                                 : (binding == definition || (consp(definition) && equal(binding, definition)));
          if (!match) return;
          Value sequence;
          if (fixnump(key) && last_is_meta) {
            sequence = copy_sequence(thisseq);
            aset_value(sequence, make_fixnum(last), make_fixnum(xfixnum(key) | meta_modifier));
          } else {
            if (consp(key)) key = cons(XCAR(key), XCDR(key));
            sequence = append_key(thisseq, key);
          }
          sequences = cons(sequence, sequences);
        },
        false);
  }
  return sequences;
}

static Value where_is_internal_f(Value definition, Value keymap, Value firstonly, Value noindirect, Value no_remap) {
  bool nomenus = !nilp(firstonly) && !(firstonly == Q<"non-ascii">);
  where_is_preferred_modifier = parse_solitary_modifier(sym_val(Q<"where-is-preferred-modifier">));

  Value keymaps;
  if (consp(keymap) && keymapp(XCAR(keymap))) keymaps = keymap;
  else if (!nilp(keymap)) keymaps = list2(keymap, current_global_map);
  else keymaps = current_active_maps(Qnil, Qnil);

  // If DEFINITION is remapped to TEM, report the keys that run TEM (what
  // menu shortcuts want).
  Value tem = command_remapping(definition, Qnil, keymaps);
  if (nilp(no_remap) && !nilp(tem)) definition = tem;

  if (symbolp(definition) && !nilp(firstonly) && !nilp(tem = get(definition, Q<":advertised-binding">))) {
    while (consp(tem)) {
      if (shadow_lookup(keymaps, XCAR(tem), Qnil, false) == definition) return XCAR(tem);
      tem = XCDR(tem);
    }
    if (shadow_lookup(keymaps, tem, Qnil, false) == definition) return tem;
  }

  Value sequences = Lcall(Q<"reverse">, {where_is_internal(definition, keymaps, !nilp(noindirect), nomenus)});
  Value found = Qnil;
  Value remapped_sequences = Qnil;
  bool remapped = false;
  while (consp(sequences) || (!remapped && (sequences = remapped_sequences, remapped = true, consp(sequences)))) {
    Value sequence = XCAR(sequences);
    sequences = XCDR(sequences);
    // Skip bindings shadowed by another binding of the same key.
    if (!equal(shadow_lookup(keymaps, sequence, Qnil, remapped), definition)) continue;
    // [remap COMMAND]: report the sequences that run COMMAND instead.
    Value function;
    if (nilp(no_remap) && !remapped && vectorp(sequence) && xvector(sequence)->size == 2 &&
        xvector(sequence)->items()[0] == Q<"remap"> && (function = xvector(sequence)->items()[1], symbolp(function))) {
      Value seqs = where_is_internal(function, keymaps, !nilp(noindirect), nomenus);
      remapped_sequences = nconc2(Lcall(Q<"reverse">, {seqs}), remapped_sequences);
      continue;
    }
    // Strings from a menu (Edit => Paste from Kill Menu) all become one.
    if (!nilp(sequence)) {
      int64_t n = seq_length(sequence);
      if (stringp(aref(sequence, n - 1))) aset_value(sequence, make_fixnum(n - 1), make_string_auto("(any string)"));
    }
    if (nilp(Lcall(Q<"member">, {sequence, found})) &&
        !(vectorp(sequence) && xvector(sequence)->size == 1 && symbolp(xvector(sequence)->items()[0]) &&
          !nilp(get(xvector(sequence)->items()[0], Q<"non-key-event">))))
      found = cons(sequence, found);
    if (firstonly == Q<"non-ascii">) return sequence;
    if (!nilp(firstonly) && preferred_sequence_p(sequence) == 2) return sequence;
  }
  found = nreverse_list(found);
  if (nilp(firstonly)) return found;
  if (where_is_preferred_modifier == 0) return car(found);
  for (Value b = found; consp(b); b = XCDR(b))
    if (preferred_sequence_p(XCAR(b))) return XCAR(b);
  return car(found);
}

// ------------------------------------------------------------ describe
static void insert_str(Value s) { Lcall(Q<"insert">, {s}); }
static void insert_c(std::string_view s) { insert_str(make_string_auto(s)); }

static Value describe_key_maybe_fontify(Value str, Value prefix, bool keymap_p) {
  Value key_desc = key_description(str, prefix);
  if (keymap_p)
    Lcall(Q<"add-text-properties">, {make_fixnum(0), make_fixnum(xstring(key_desc)->size),
                                     list2(Q<"font-lock-face">, Q<"help-key-binding">), key_desc});
  return key_desc;
}

// Maximal runs of `eq' effective values (default filled in) of a
// char-table, for char_table_ref_and_range-style scanning.
struct CharTableRuns {
  std::vector<int64_t> from, to;
  GcVec vals;
  size_t cur = 0;
  explicit CharTableRuns(Value ct) {
    CharTableObj* t = xchartab(ct);
    t->for_each_run([&](int64_t a, int64_t b, Value v) {
      Value eff = nilp(v) ? t->dflt : v;
      if (!vals.empty() && vals.back() == eff) { to.back() = b; return; }
      from.push_back(a); to.push_back(b); vals.push_back(eff);
    });
  }
  // Value at C; *END is clipped to the end of C's run.
  Value ref_and_range(int64_t c, int64_t* end) {
    while (cur + 1 < from.size() && to[cur] < c) ++cur;
    while (cur > 0 && from[cur] > c) --cur;
    if (cur >= from.size()) return Qnil;
    if (to[cur] < *end) *end = to[cur];
    return vals[cur];
  }
};

static void describe_vector(Value vector, Value prefix, Value args, void (*elt_describer)(Value, Value),
                            bool partial, Value shadow, Value entire_map, bool keymap_p, bool mention_shadow) {
  Value elt_prefix = Qnil;
  Value suppress = Qnil;
  bool first = true;
  if (!keymap_p) {
    if (!nilp(prefix) && seq_length(prefix) > 0) {
      Value parts[2] = {key_description(prefix, Qnil), make_unibyte_string(" ")};
      elt_prefix = Fconcat(parts, 2);
    }
    prefix = Qnil;
  }
  Value kludge = make_vector(1, Qnil);
  if (partial) suppress = Q<"suppress-keymap">;
  bool ct = chartabp(vector);
  std::unique_ptr<CharTableRuns> runs;
  if (ct) runs = std::make_unique<CharTableRuns>(vector);
  int64_t to, stop;
  if (ct) stop = 0x3FFF7F + 1, to = MAX_CHAR + 1;
  else stop = to = int64_t(xvector(vector)->size);
  Value check_ranges = sym_val(Q<"describe-bindings-check-shadowing-in-ranges">);

  for (int64_t i = 0;; ++i) {
    bool this_shadowed = false;
    Value shadowed_by = Qnil;
    int64_t range_beg = i;
    Value val;
    if (i == stop) {
      if (i == to) break;
      stop = to;
    }
    int64_t starting_i = i;
    if (ct) {
      range_beg = i;
      i = stop - 1;
      val = runs->ref_and_range(range_beg, &i);
    } else {
      val = xvector(vector)->items()[i];
    }
    Value definition = get_keyelt(val, false);
    if (nilp(definition)) continue;
    // Don't mention suppressed commands.
    if (symbolp(definition) && partial && !nilp(get(definition, suppress))) continue;

    xvector(kludge)->items()[0] = make_fixnum(starting_i);
    if (!nilp(shadow)) {
      shadowed_by = shadow_lookup(shadow, kludge, Qt, false);
      if (!nilp(shadowed_by) && !(shadowed_by == definition)) {
        if (mention_shadow) this_shadowed = true;
        else continue;
      }
    }
    // Ignore a definition shadowed by an earlier one in the same keymap.
    if (!nilp(entire_map) && !(lookup_key(entire_map, kludge, Qt) == definition)) continue;

    if (first) {
      insert_c("\n");
      first = false;
    }
    if (!nilp(elt_prefix)) insert_str(elt_prefix);
    insert_str(describe_key_maybe_fontify(kludge, prefix, keymap_p));

    // Consecutive characters with the same definition form one range.
    if (!ct) {
      Value tem2;
      while (i + 1 < stop && (tem2 = get_keyelt(xvector(vector)->items()[i + 1], false), !nilp(tem2)) &&
             equal(tem2, definition))
        ++i;
    }
    // Keys in a range must all be unshadowed, or shadowed by the same command.
    if (!nilp(check_ranges) && ct && i != starting_i &&
        (!(check_ranges == Q<"ignore-self-insert">) || !(definition == Q<"self-insert-command">))) {
      Value key = make_vector(1, Qnil);
      for (int64_t j = range_beg + 1; j <= i; ++j) {
        xvector(key)->items()[0] = make_fixnum(j);
        if (!equal(shadow_lookup(shadow, key, Qt, false), shadowed_by)) i = j - 1;
      }
    }
    if (i != starting_i) {
      insert_c(" .. ");
      xvector(kludge)->items()[0] = make_fixnum(i);
      if (!nilp(elt_prefix)) insert_str(elt_prefix);
      insert_str(describe_key_maybe_fontify(kludge, prefix, keymap_p));
    }
    elt_describer(definition, args);
    if (this_shadowed) {
      Value pt = Lcall(Q<"point">, {});
      Lcall(Q<"goto-char">, {make_fixnum(xfixnum(pt) - 1)});
      if (symbolp(shadowed_by))
        insert_c("  (currently shadowed by `" + std::string(symbol_name(shadowed_by)) + "')");
      else
        insert_c("  (currently shadowed)");
      pt = Lcall(Q<"point">, {});
      Lcall(Q<"goto-char">, {make_fixnum(xfixnum(pt) + 1)});
    }
  }
  if (ct && !nilp(xchartab(vector)->dflt)) {
    if (!nilp(elt_prefix)) insert_str(elt_prefix);
    insert_c("default");
    elt_describer(xchartab(vector)->dflt, args);
  }
}

static void describe_vector_princ(Value elt, Value fun) {
  Lcall(Q<"indent-to">, {make_fixnum(16), make_fixnum(1)});
  Lcall(fun, {elt});
  Lcall(Q<"terpri">, {Qnil, Qnil});
}
static void describe_vector_basic(Value elt, Value fun) { Lcall(fun, {elt}); }

static void check_vector_or_char_table(Value v) {
  if (!vectorp(v) && !chartabp(v)) wrong_type(Q<"vector-or-char-table-p">, v);
}

static void describe_map_tree(Value map, Value partial, Value shadow, Value prefix, Value title, Value nomenu,
                              Value transl, Value always_title, Value mention_shadow, Value buffer) {
  funcall_lisp(Q<"help--describe-map-tree">,
               {map, partial, shadow, prefix, title, nomenu, transl, always_title, mention_shadow, buffer});
}

static Value describe_buffer_bindings(Value buffer, Value prefix, Value menus) {
  Value nomenu = nilp(menus) ? Qt : Qnil;
  const char* alternate_heading =
      "Keyboard translations:\n\nYou type        Translation\n--------        -----------\n";
  if (!pvecp(buffer, PVec::Buffer)) wrong_type(Q<"bufferp">, buffer);
  BufferObj* b = native_of<BufferObj>(buffer);
  Value shadow = Qnil;
  Value outbuf = current_buffer_value();

  // Report on alternates for keys.
  Value ktt = sym_val(Q<"keyboard-translate-table">);
  if (stringp(ktt) && !nilp(prefix)) {
    std::vector<int64_t> translate = string_to_chars(ktt);
    for (size_t c = 0; c < translate.size(); ++c)
      if (translate[c] != int64_t(c)) {
        if (alternate_heading) {
          insert_c(alternate_heading);
          alternate_heading = nullptr;
        }
        std::string s;
        push_key_description(translate[c], s);
        insert_c(s);
        Lcall(Q<"indent-to">, {make_fixnum(16), make_fixnum(1)});
        s.clear();
        push_key_description(int64_t(c), s);
        insert_c(s);
        insert_c("\n");
      }
    insert_c("\n");
  }

  Value ktm = sym_val(Q<"key-translation-map">);
  if (!nilp(ktm))
    describe_map_tree(ktm, Qnil, Qnil, prefix, make_unibyte_string("Key translations"), nomenu, Qt, Qnil, Qnil,
                      buffer);

  // The (major mode) local map.
  Value start1 = sym_val(Q<"overriding-terminal-local-map">);
  if (!nilp(start1)) {
    describe_map_tree(start1, Qt, shadow, prefix, make_unibyte_string("\f\nOverriding Bindings"), nomenu, Qnil,
                      Qnil, Qnil, buffer);
    shadow = cons(start1, shadow);
    start1 = Qnil;
  } else if (!nilp(sym_val(Q<"overriding-local-map">))) {
    start1 = sym_val(Q<"overriding-local-map">);
  }

  if (!nilp(start1)) {
    describe_map_tree(start1, Qt, shadow, prefix, make_unibyte_string("\f\nOverriding Bindings"), nomenu, Qnil,
                      Qnil, Qnil, buffer);
    shadow = cons(start1, shadow);
  } else {
    // That buffer's minor modes.
    GcVec modes, maps;
    Lcall(Q<"set-buffer">, {buffer});
    try {
      current_minor_maps(modes, maps);
    } catch (...) {
      Lcall(Q<"set-buffer">, {outbuf});
      throw;
    }
    Lcall(Q<"set-buffer">, {outbuf});

    start1 = get_local_map(b->pt, b, buffer, Q<"keymap">);
    if (!nilp(start1)) {
      describe_map_tree(start1, Qt, shadow, prefix, make_unibyte_string("\f\n`keymap' Property Bindings"),
                        nomenu, Qnil, Qnil, Qnil, buffer);
      shadow = cons(start1, shadow);
    }
    for (size_t i = 0; i < maps.size(); ++i) {
      if (!symbolp(modes[i])) error("Invalid minor mode");
      std::string title = "\f\n`" + std::string(symbol_name(modes[i])) + "' Minor Mode Bindings";
      describe_map_tree(maps[i], Qt, shadow, prefix, make_unibyte_string(title), nomenu, Qnil, Qnil, Qnil, buffer);
      shadow = cons(maps[i], shadow);
    }
    start1 = get_local_map(b->pt, b, buffer, Q<"local-map">);
    if (!nilp(start1)) {
      Value msg;
      if (start1 == b->keymap) {
        Value mode = Lcall(Q<"buffer-local-value">, {Q<"major-mode">, buffer});
        msg = Lcall(Q<"format">, {make_unibyte_string("\f\n`%s' Major Mode Bindings"), mode});
      } else {
        msg = make_unibyte_string("\f\n`local-map' Property Bindings");
      }
      describe_map_tree(start1, Qt, shadow, prefix, msg, nomenu, Qnil, Qnil, Qnil, buffer);
      shadow = cons(start1, shadow);
    }
  }

  describe_map_tree(current_global_map, Qt, shadow, prefix, make_unibyte_string("\f\nGlobal Bindings"), nomenu,
                    Qnil, Qt, Qnil, buffer);

  Value lfkm = sym_val(Q<"local-function-key-map">);
  if (!nilp(lfkm))
    describe_map_tree(lfkm, Qnil, Qnil, prefix, make_unibyte_string("\f\nFunction key map translations"), nomenu,
                      Qt, Qnil, Qnil, buffer);
  Value idm = sym_val(Q<"input-decode-map">);
  if (!nilp(idm))
    describe_map_tree(idm, Qnil, Qnil, prefix, make_unibyte_string("\f\nInput decoding map translations"),
                      nomenu, Qt, Qnil, Qnil, buffer);
  return Qnil;
}

// ------------------------------------------------------------ primitives
// For the command loop (editor/commandloop.cpp): keyboard.c follow_key.
Value follow_key(Value keymap, Value key) { return access_keymap(get_keymap(keymap, false, true), key, true, false); }
bool keymapp_value(Value m) { return keymapp(m); }
Value get_keymap_value(Value m, bool error_if_not, bool autoload) { return get_keymap(m, error_if_not, autoload); }
Value access_keymap_value(Value map, Value idx, bool t_ok, bool noinherit) { return access_keymap(map, idx, t_ok, noinherit); }

EL_INIT(init_keymap) {
  staticpro(&current_global_map);
  staticpro(&mouse_events);
  staticpro(&exclude_keys);
  put(Q<"keymap">, Q<"char-table-extra-slots">, make_fixnum(0));
  exclude_keys = list({cons(make_string_auto("DEL"), make_string_auto("\\d")),
                       cons(make_string_auto("TAB"), make_string_auto("\\t")),
                       cons(make_string_auto("RET"), make_string_auto("\\r")),
                       cons(make_string_auto("ESC"), make_string_auto("\\e")),
                       cons(make_string_auto("SPC"), make_string_auto(" "))});
  mouse_events = list({Q<"menu-bar">, Q<"tab-bar">, Q<"tool-bar">, Q<"tab-line">, Q<"header-line">,
                       Q<"mode-line">, intern("mouse-1"), intern("mouse-2"), intern("mouse-3"), intern("mouse-4"),
                       intern("mouse-5")});

  defvar_lisp("meta-prefix-char", make_fixnum(27));
  defvar_lisp("minibuffer-local-map", list1(Q<"keymap">));
  defvar_lisp("minor-mode-map-alist", Qnil);
  defvar_lisp("minor-mode-overriding-map-alist", Qnil);
  defvar_lisp("emulation-mode-map-alists", Qnil);
  defvar_lisp("overriding-local-map", Qnil);
  defvar_lisp("overriding-terminal-local-map", Qnil);
  defvar_lisp("where-is-preferred-modifier", Qnil);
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
  for (const char* v : {"function-key-map", "input-decode-map", "key-translation-map"})
    defvar_lisp(v, list1(Q<"keymap">));
  // keyboard.c init_kboard: local-function-key-map's parent is
  // function-key-map ((keymap) followed by the parent: (keymap . PARENT)).
  defvar_lisp("local-function-key-map", cons(Q<"keymap">, find_symbol_value(Q<"function-key-map">)));

  DEFUN("make-sparse-keymap", (Opt<Value> prompt) -> Value {
    return prompt ? list2(Q<"keymap">, *prompt) : list1(Q<"keymap">);
  });
  DEFUN("make-keymap", (Opt<Value> prompt) -> Value {
    Value tail = prompt ? list1(*prompt) : Qnil;
    return cons(Q<"keymap">, cons(make_char_table(Q<"keymap">, Qnil), tail));
  });
  DEFUN("keymapp", (Value m) -> bool { return keymapp(m); });
  DEFUN("keymap-parent", (Value m) -> Value { return keymap_parent(m, true); });
  DEFUN("set-keymap-parent", (Value keymap, Value parent) -> Value {
    keymap = get_keymap(keymap, true, true);
    if (!nilp(parent)) {
      parent = get_keymap(parent, true, false);
      if (keymap_memberp(keymap, parent)) error("Cyclic keymap inheritance");
    }
    Value prev = keymap;
    for (;;) {
      Value list = XCDR(prev);
      // Replace an existing parent, or add one at the end.
      if (!consp(list) || keymapp(list)) {
        xcons(prev)->cdr = parent;
        return parent;
      }
      prev = list;
    }
  });
  DEFUN("keymap-prompt", (Value m) -> Value { return keymap_prompt(m); });
  DEFUN("define-key", (Value map, Value key, Value def, Opt<Value> remove) -> Value {
    return define_key(map, key, def, bool(remove));
  });
  DEFUN("lookup-key", (Value map, Value key, Opt<Value> accept) -> Value {
    return lookup_key(map, key, accept.value_or(Qnil));
  });
  DEFUN("copy-keymap", (Value m) -> Value { return copy_keymap_1(m, 0); });
  DEFUN("keymap--get-keyelt", (Value object, Value autoload) -> Value { return get_keyelt(object, !nilp(autoload)); });
  DEFUN("map-keymap-internal", (Value fn, Value m) -> Value {
    Value keymap = get_keymap(m, true, true);
    return map_keymap_internal(keymap, [&](Value k, Value v) { Lcall(fn, {k, v}); });
  });
  DEFUN("map-keymap", (Value fn, Value m, Opt<Value> sort) -> Value {
    if (sort) return Lcall(Q<"map-keymap-sorted">, {fn, m});
    map_keymap(m, [&](Value k, Value v) { Lcall(fn, {k, v}); }, true);
    return Qnil;
  });
  DEFUN("use-global-map", (Value m) -> Value {
    current_global_map = get_keymap(m, true, true);
    return Qnil;
  });
  DEFUN("current-global-map", () -> Value { return current_global_map; });
  DEFUN("use-local-map", (Value m) -> Value {
    if (!nilp(m)) m = get_keymap(m, true, true);
    current_buffer()->keymap = m;
    return Qnil;
  });
  DEFUN("current-local-map", () -> Value { return current_buffer()->keymap; });
  DEFUN("current-minor-mode-maps", () -> Value {
    GcVec modes, maps;
    current_minor_maps(modes, maps);
    Value r = Qnil;
    for (size_t i = maps.size(); i-- > 0;) r = cons(maps[i], r);
    return r;
  });
  DEFUN("current-active-maps", (Opt<Value> olp, Opt<Value> pos) -> Value {
    return current_active_maps(olp.value_or(Qnil), pos.value_or(Qnil));
  });
  DEFUN("key-binding", (Value key, Opt<Value> accept, Opt<Value> nr, Opt<Value> pos) -> Value {
    return key_binding(key, accept.value_or(Qnil), nr.value_or(Qnil), pos.value_or(Qnil));
  });
  DEFUN("minor-mode-key-binding", (Value key, Opt<Value> accept) -> Value {
    GcVec modes, maps, out;
    current_minor_maps(modes, maps);
    for (size_t i = 0; i < maps.size(); ++i) {
      Value binding;
      if (!nilp(maps[i]) && !nilp(binding = lookup_key(maps[i], key, accept.value_or(Qnil))) && !fixnump(binding)) {
        if (keymapp(binding)) out.push_back(cons(modes[i], binding));
        else if (out.empty()) return list1(cons(modes[i], binding));
      }
    }
    Value r = Qnil;
    for (size_t i = out.size(); i-- > 0;) r = cons(out[i], r);
    return r;
  });
  DEFUN("command-remapping", (Value cmd, Opt<Value> pos, Opt<Value> maps) -> Value {
    return command_remapping(cmd, pos.value_or(Qnil), maps.value_or(Qnil));
  });
  DEFUN("accessible-keymaps", (Value keymap, Opt<Value> prefix) -> Value {
    return accessible_keymaps(keymap, prefix.value_or(Qnil));
  });
  DEFUN("where-is-internal",
        (Value def, Opt<Value> keymap, Opt<Value> firstonly, Opt<Value> noindirect, Opt<Value> no_remap) -> Value {
          return where_is_internal_f(def, keymap.value_or(Qnil), firstonly.value_or(Qnil), noindirect.value_or(Qnil),
                                     no_remap.value_or(Qnil));
        });
  DEFUN("single-key-description", (Value ev, Opt<Value> noangles) -> Value {
    return single_key_description(ev, bool(noangles));
  });
  DEFUN("key-description", (Value keys, Opt<Value> prefix) -> Value {
    return key_description(keys, prefix.value_or(Qnil));
  });
  DEFUN("text-char-description", (Char c) -> Value {
    int64_t ch = c.get();
    std::string out;
    if (ch >= 0x80) {
      append_char(out, ch);
      return make_string(out, true);
    }
    if (ch < 040) {
      out = "^";
      out.push_back(char(ch + 64));
    } else if (ch == 0177) {
      out = "^?";
    } else {
      out.push_back(char(ch));
    }
    return make_unibyte_string(out);
  });
  DEFUN("describe-buffer-bindings", (Value buf, Opt<Value> prefix, Opt<Value> menus) -> Value {
    return describe_buffer_bindings(buf, prefix.value_or(Qnil), menus.value_or(Qnil));
  });
  DEFUN("describe-vector", (Value vector, Opt<Value> describer) -> Value {
    Value d = describer.value_or(Q<"princ">);
    size_t depth = specpdl_depth();
    specbind(Q<"standard-output">, current_buffer_value());
    try {
      check_vector_or_char_table(vector);
      describe_vector(vector, Qnil, d, describe_vector_princ, false, Qnil, Qnil, false, false);
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    return Qnil;
  });
  DEFUN("help--describe-vector", (Value vector, Value prefix, Value describer, Value partial, Value shadow,
                                  Value entire_map, Value mention_shadow) -> Value {
    size_t depth = specpdl_depth();
    specbind(Q<"standard-output">, current_buffer_value());
    try {
      check_vector_or_char_table(vector);
      describe_vector(vector, prefix, describer, describe_vector_basic, !nilp(partial), shadow, entire_map, true,
                      !nilp(mention_shadow));
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    return Qnil;
  });
}

}  // namespace el
