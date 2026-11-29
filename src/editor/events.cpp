// editor/events.cpp — event modifier parsing (keyboard.c): parse_modifiers,
// apply_modifiers, reorder_modifiers, event-convert-list.
#include "editor/events.hpp"
#include <cstring>
#include "gc/heap.hpp"
#include "prims/defun.hpp"

namespace el {

static int64_t parse_modifiers_uncached(std::string_view name, size_t* modifier_end) {
  int64_t modifiers = 0;
  size_t i = 0;
  size_t n = name.size();
  while (n > 0 && i < n - 1) {
    size_t this_mod_end = 0;
    int64_t this_mod = 0;
    auto multi = [&](int64_t bit, std::string_view word) {
      if (i + word.size() + 1 <= n && name.substr(i, word.size()) == word) {
        this_mod_end = i + word.size();
        this_mod = bit;
      }
    };
    switch (name[i]) {
      case 'A': this_mod_end = i + 1; this_mod = alt_modifier; break;
      case 'C': this_mod_end = i + 1; this_mod = ctrl_modifier; break;
      case 'H': this_mod_end = i + 1; this_mod = hyper_modifier; break;
      case 'M': this_mod_end = i + 1; this_mod = meta_modifier; break;
      case 'S': this_mod_end = i + 1; this_mod = shift_modifier; break;
      case 's': this_mod_end = i + 1; this_mod = super_modifier; break;
      case 'd':
        multi(drag_modifier, "drag");
        multi(down_modifier, "down");
        multi(double_modifier, "double");
        break;
      case 't': multi(triple_modifier, "triple"); break;
      case 'u': multi(up_modifier, "up"); break;
    }
    if (this_mod_end == 0) break;
    if (this_mod_end >= n || name[this_mod_end] != '-') break;
    modifiers |= this_mod;
    i = this_mod_end + 1;
  }
  if (!(modifiers & (down_modifier | drag_modifier | double_modifier | triple_modifier)) &&
      i + 7 == n && name.substr(i, 6) == "mouse-" && name[i + 6] >= '0' && name[i + 6] <= '9')
    modifiers |= click_modifier;
  if (!(modifiers & (double_modifier | triple_modifier)) && i + 6 < n && name.substr(i, 6) == "wheel-")
    modifiers |= click_modifier;
  if (modifier_end) *modifier_end = i;
  return modifiers;
}

static Value apply_modifiers_uncached(int64_t modifiers, std::string_view base) {
  std::string s;
  if (modifiers & alt_modifier) s += "A-";
  if (modifiers & ctrl_modifier) s += "C-";
  if (modifiers & hyper_modifier) s += "H-";
  if (modifiers & meta_modifier) s += "M-";
  if (modifiers & shift_modifier) s += "S-";
  if (modifiers & super_modifier) s += "s-";
  if (modifiers & double_modifier) s += "double-";
  if (modifiers & triple_modifier) s += "triple-";
  if (modifiers & up_modifier) s += "up-";
  if (modifiers & down_modifier) s += "down-";
  if (modifiers & drag_modifier) s += "drag-";
  s += base;
  return intern(s);
}

static const char* const modifier_names[28] = {
    "up", "down", "drag", "click", "double", "triple", nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "alt", "super",
    "hyper", "shift", "control", "meta"};

static Value lispy_modifier_list(int64_t modifiers) {
  Value l = Qnil;
  for (int i = 0; (int64_t(1) << i) <= modifiers && i < 28; ++i)
    if ((modifiers & (int64_t(1) << i)) && modifier_names[i]) l = cons(intern(modifier_names[i]), l);
  return l;
}

Value parse_modifiers(Value symbol) {
  if (fixnump(symbol))
    return list2(make_fixnum(xfixnum(symbol) & 0x3FFFFF), make_fixnum(xfixnum(symbol) & CHAR_MODIFIER_BITS));
  if (!symbolp(symbol)) return Qnil;
  Value elements = get(symbol, Q<"event-symbol-element-mask">);
  if (consp(elements)) return elements;
  std::string_view name = symbol_name(symbol);
  size_t end = 0;
  int64_t modifiers = parse_modifiers_uncached(name, &end);
  Value unmodified = intern(name.substr(end));
  elements = list2(unmodified, make_fixnum(modifiers));
  put(symbol, Q<"event-symbol-element-mask">, elements);
  put(symbol, Q<"event-symbol-elements">, cons(unmodified, lispy_modifier_list(modifiers)));
  return elements;
}

Value apply_modifiers(int64_t modifiers, Value base) {
  if (fixnump(base)) return make_fixnum(xfixnum(base) | modifiers);
  Value cache = get(base, Q<"modifier-cache">);
  Value index = make_fixnum(modifiers & ~click_modifier);
  Value entry = assq_value(index, cache);
  Value new_symbol;
  if (consp(entry)) {
    new_symbol = XCDR(entry);
  } else {
    new_symbol = apply_modifiers_uncached(modifiers, symbol_name(base));
    put(base, Q<"modifier-cache">, cons(cons(index, new_symbol), cache));
  }
  if (nilp(get(new_symbol, Q<"event-kind">))) {
    Value kind = get(base, Q<"event-kind">);
    if (!nilp(kind)) put(new_symbol, Q<"event-kind">, kind);
  }
  return new_symbol;
}

Value reorder_modifiers(Value symbol) {
  Value parsed = parse_modifiers(symbol);
  return apply_modifiers(xfixnum(XCAR(XCDR(parsed))), XCAR(parsed));
}

int64_t parse_solitary_modifier(Value symbol) {
  if (!symbolp(symbol)) return 0;
  std::string_view name = symbol_name(symbol);
  if (name.empty()) return 0;
  auto is = [&](std::string_view w) { return name == w; };
  switch (name[0]) {
    case 'A': if (name.size() == 1) return alt_modifier; break;
    case 'a': if (is("alt")) return alt_modifier; break;
    case 'C': if (name.size() == 1) return ctrl_modifier; break;
    case 'c':
      if (is("ctrl") || is("control")) return ctrl_modifier;
      if (is("click")) return click_modifier;
      break;
    case 'H': if (name.size() == 1) return hyper_modifier; break;
    case 'h': if (is("hyper")) return hyper_modifier; break;
    case 'M': if (name.size() == 1) return meta_modifier; break;
    case 'm': if (is("meta")) return meta_modifier; break;
    case 'S': if (name.size() == 1) return shift_modifier; break;
    case 's':
      if (is("shift")) return shift_modifier;
      if (is("super") || name.size() == 1) return super_modifier;
      break;
    case 'd':
      if (is("drag")) return drag_modifier;
      if (is("down")) return down_modifier;
      if (is("double")) return double_modifier;
      break;
    case 't': if (is("triple")) return triple_modifier; break;
    case 'u': if (is("up")) return up_modifier; break;
  }
  return 0;
}

bool lucid_event_type_list_p(Value object) {
  if (!consp(object)) return false;
  Value h = XCAR(object);
  if (h == Q<"help-echo"> || h == Q<"vertical-line"> || h == Q<"mode-line"> || h == Q<"tab-line"> ||
      h == Q<"header-line">)
    return false;
  Value tail = object;
  for (; consp(tail); tail = XCDR(tail)) {
    Value elt = XCAR(tail);
    if (!(fixnump(elt) || symbolp(elt))) return false;
  }
  return nilp(tail);
}

int64_t make_ctrl_char(int64_t c) {
  int64_t upper = c & ~int64_t(0177);
  if (!(c >= 0 && c < 0x80)) return c | ctrl_modifier;
  c &= 0177;
  if (c >= 0100 && c < 0140) {
    int64_t oc = c;
    c &= ~int64_t(0140);
    if (oc >= 'A' && oc <= 'Z') c |= shift_modifier;
  } else if (c >= 'a' && c <= 'z') {
    c &= ~int64_t(0140);
  } else if (c >= ' ') {
    c |= ctrl_modifier;
  }
  c |= (upper & ~ctrl_modifier);
  return c;
}

Value event_convert_list(Value event_desc) {
  Value base = Qnil;
  int64_t modifiers = 0;
  for (Value l = event_desc; consp(l); l = XCDR(l)) {
    Value elt = XCAR(l);
    int64_t bit = 0;
    if (symbolp(elt) && consp(XCDR(l))) bit = parse_solitary_modifier(elt);
    if (bit != 0) modifiers |= bit;
    else if (!nilp(base)) error("Two bases given in one event");
    else base = elt;
  }
  if (symbolp(base) && xstring(xsymbol(base)->name)->size == 1)
    base = make_fixnum(uint8_t(symbol_name(base)[0]));
  if (fixnump(base)) {
    int64_t b = xfixnum(base);
    if ((modifiers & shift_modifier) && b >= 'a' && b <= 'z') {
      b -= 'a' - 'A';
      modifiers &= ~shift_modifier;
    }
    if (modifiers & ctrl_modifier) return make_fixnum((modifiers & ~ctrl_modifier) | make_ctrl_char(b));
    return make_fixnum(modifiers | b);
  }
  if (symbolp(base)) return apply_modifiers(modifiers, base);
  error("Invalid base event");
}

EL_INIT(init_events) {
  DEFUN("event-convert-list", (Value l) -> Value { return event_convert_list(l); });
  DEFUN("internal-event-symbol-parse-modifiers", (Value s) -> Value {
    parse_modifiers(s);
    return get(s, Q<"event-symbol-elements">);
  });
}

}  // namespace el
