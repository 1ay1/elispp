// editor/modeline.cpp — format-mode-line (xdisp.c Fformat_mode_line,
// display_mode_element, store_mode_line_string, decode_mode_spec).
//
// The MODE_LINE_STRING and MODE_LINE_NOPROP targets are ported; drawing a
// mode line (MODE_LINE_DISPLAY) is the host's job, which can build it from
// the propertized string this returns. As in Emacs, format-mode-line is a
// no-op returning "" when noninteractive.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

namespace {

Value call(const char* fn, std::initializer_list<Value> args) { return funcall_lisp(intern(fn), args); }
bool truthy(Value v) { return !nilp(v) && !(v == Qunbound); }
Value var(const char* name) {
  Value v = find_symbol_value(intern(name));
  return v == Qunbound ? Qnil : v;
}

struct ModeLine {
  bool noprop = false;
  int64_t elt_no = 0;
  Value string_face = Qnil;        // mode_line_string_face
  Value string_face_prop = Qnil;   // (face FACE) or nil
  GcVec pieces;                    // mode_line_string_list, in order
  Value window = Qnil;

  int64_t width_of(Value s) { return xfixnum(call("string-width", {s})); }

  // store_mode_line_string with a C string (decode_mode_spec output).
  int64_t store_c(const std::string& text, int64_t field_width, int64_t precision, Value props) {
    std::string t = text;
    if (precision > 0) {
      Value full = make_string_auto(t);
      if (xstring(full)->size > precision) t = std::string(xstring(Fsubstring(full, make_fixnum(0), make_fixnum(precision)))->sv());
    }
    Value s = make_string_auto(t);
    GcRoot ks(s);
    int64_t len = xstring(s)->size;
    if (nilp(props)) {
      props = string_face_prop;
    } else if (!nilp(string_face)) {
      Value face = call("plist-get", {props, Q<"face">});
      props = call("copy-sequence", {props});
      face = nilp(face) ? string_face : list2(face, string_face);
      props = call("plist-put", {props, Q<"face">, face});
    }
    GcRoot kp(props);
    if (!nilp(props) && len > 0) call("add-text-properties", {make_fixnum(0), make_fixnum(len), props, s});
    return push(s, len, field_width, props);
  }

  // store_mode_line_string with a Lisp string.
  int64_t store_lisp(Value s, bool copy, int64_t field_width, int64_t precision, Value props) {
    GcRoot ks(s);
    int64_t len = xstring(s)->size;
    if (precision > 0 && len > precision) {
      len = precision;
      s = Fsubstring(s, make_fixnum(0), make_fixnum(len));
      copy = false;
    }
    if (!nilp(string_face)) {
      Value face = call("plist-get", {call("text-properties-at", {make_fixnum(0), s}), Q<"face">});
      Value propface = call("plist-get", {props, Q<"face">});
      if (!nilp(propface)) face = propface;
      face = nilp(face) ? string_face : list2(face, string_face);
      props = call("plist-put", {call("copy-sequence", {props}), Q<"face">, face});
    }
    GcRoot kp(props);
    // Emacs adds the properties to the string in place when not copying;
    // elispp copies, so symbol values used as mode-line elements are not
    // modified.
    if (!nilp(props)) {
      (void)copy;
      s = call("copy-sequence", {s});
      if (len > 0) call("add-text-properties", {make_fixnum(0), make_fixnum(len), props, s});
    }
    return push(s, len, field_width, props);
  }

  int64_t push(Value s, int64_t len, int64_t field_width, Value props) {
    int64_t n = 0;
    if (len > 0) {
      pieces.push_back(s);
      n += len;
    }
    if (field_width > len) {
      int64_t pad = field_width - len;
      Value sp = call("make-string", {make_fixnum(pad), make_fixnum(' ')});
      GcRoot k(sp);
      if (!nilp(props)) call("add-text-properties", {make_fixnum(0), make_fixnum(pad), props, sp});
      pieces.push_back(sp);
      n += pad;
    }
    return n;
  }

  Value elt_no_props() { return list2(Q<"mode-line-elt-no">, make_fixnum(elt_no)); }

  Value safe_eval(Value form) {
    HandlerState hs;
    try {
      return call("eval", {form, Qt});
    } catch (LispSignal&) {
      hs.restore();
      return Qnil;
    }
  }

  int64_t element(int depth, int64_t field_width, int64_t precision, Value elt, Value props, bool risky);
  std::string decode_spec(int64_t c, int64_t field_width, Value* string);
  int64_t store_lisp_spec(Value s, int64_t field, int64_t prec, Value props);
};

// xdisp.c pint2str: D right-justified in WIDTH columns.
std::string pint2str(int64_t width, int64_t d) {
  std::string s = d <= 0 ? "0" : std::to_string(d);
  if (int64_t(s.size()) < width) s.insert(0, size_t(width - int64_t(s.size())), ' ');
  return s;
}

// xdisp.c pint2hrstr: human-readable QUOTIENT.TENTHS with a power letter.
std::string pint2hrstr(int64_t width, int64_t d) {
  static const char power_letter[] = {0, 'k', 'M', 'G', 'T', 'P', 'E', 'Z', 'Y', 'R', 'Q'};
  int64_t quotient = d;
  int remainder = 0, tenths = -1, exponent = 0;
  if (quotient >= 1000) {
    do {
      remainder = int(quotient % 1000);
      quotient /= 1000;
      exponent++;
    } while (quotient >= 1000);
    if (quotient <= 9) {
      tenths = remainder / 100;
      if (remainder % 100 >= 50) {
        if (tenths < 9) tenths++;
        else {
          quotient++;
          tenths = quotient == 10 ? -1 : 0;
        }
      }
    } else if (remainder >= 500) {
      if (quotient < 999) quotient++;
      else {
        quotient = 1;
        exponent++;
        tenths = 0;
      }
    }
  }
  std::string s = std::to_string(quotient);
  if (tenths >= 0) s += "." + std::to_string(tenths);
  if (power_letter[exponent]) s.push_back(power_letter[exponent]);
  int64_t numlen = int64_t(s.size()) - (power_letter[exponent] ? 1 : 0);
  if (numlen < width) s.insert(0, size_t(width - numlen), ' ');
  return s;
}

int percent99(int64_t n, int64_t d) {
  int percent = int((double(d) - 1 + 100.0 * double(n)) / double(d));
  return std::min(percent, 99);
}

// xdisp.c decode_mode_spec_coding: mnemonic of CODING (and its EOL type).
std::string coding_mnemonic(Value coding, bool eol_flag) {
  std::string out;
  bool multibyte = truthy(var("enable-multibyte-characters"));
  bool known = !nilp(coding) && truthy(call("coding-system-p", {coding}));
  Value eoltype = Qnil;
  if (!known) {
    out.push_back(multibyte ? '-' : ' ');
    if (eol_flag) eoltype = var("eol-mnemonic-undecided");
  } else {
    if (multibyte) {
      Value m = call("coding-system-get", {coding, Q<":mnemonic">});
      if (fixnump(m)) append_char(out, xfixnum(m));
      else out.push_back('-');
    } else {
      out.push_back(' ');
    }
    if (eol_flag) {
      Value e = call("coding-system-eol-type", {coding});
      eoltype = !fixnump(e) ? var("eol-mnemonic-undecided")
                : xfixnum(e) == 0 ? var("eol-mnemonic-unix")
                : xfixnum(e) == 1 ? var("eol-mnemonic-dos")
                                  : var("eol-mnemonic-mac");
    }
  }
  if (eol_flag) {
    if (stringp(eoltype)) out.append(xstring(eoltype)->sv());
    else if (fixnump(eoltype)) append_char(out, xfixnum(eoltype));
    else out.append("*invalid*");
  }
  return out;
}

std::string ModeLine::decode_spec(int64_t c, int64_t field_width, Value* string) {
  *string = Qnil;
  BufferObj* b = current_buffer();
  Value bv = current_buffer_value();
  bool modified = truthy(call("buffer-modified-p", {}));
  bool read_only = truthy(var("buffer-read-only"));
  int64_t width = std::max<int64_t>(field_width, 0);
  auto window_start = [&]() { return xfixnum(call("window-start", {window})); };
  auto window_end = [&]() {
    Value e = call("window-end", {window});
    return fixnump(e) ? xfixnum(e) : b->zv;
  };
  int64_t level = 0;
  switch (c) {
    case '*': return read_only ? "%" : modified ? "*" : "-";
    case '+': return modified ? "*" : read_only ? "%" : "-";
    case '&': return modified ? "*" : "-";
    case '%': return "%";
    case '[':
    case ']': {
      level = xfixnum(call("recursion-depth", {})) - xfixnum(call("minibuffer-depth", {}));
      if (level > 5) return c == '[' ? "[[[... " : " ...]]]";
      return std::string(size_t(std::max<int64_t>(level, 0)), char(c));
    }
    case '-': return "--";
    case 'b': *string = call("buffer-name", {bv}); break;
    case 'c':
    case 'C': {
      int64_t col = xfixnum(call("current-column", {}));
      return pint2str(width, c == 'C' ? col + 1 : col);
    }
    case 'e': return truthy(var("memory-full")) ? "!MEM FULL! " : "";
    case 'F': {
      Value f = call("window-frame", {window});
      Value title = call("frame-parameter", {f, Q<"title">});
      if (stringp(title)) return std::string(xstring(title)->sv());
      Value name = call("frame-parameter", {f, Q<"name">});
      return stringp(name) ? std::string(xstring(name)->sv()) : "Emacs";
    }
    case 'f': *string = var("buffer-file-name"); break;
    case 'i': return pint2str(width, b->zv - b->begv);
    case 'I': return pint2hrstr(width, b->zv - b->begv);
    case 'l': {
      Value limit = var("line-number-display-limit");
      if (fixnump(limit) && b->zv - b->begv > xfixnum(limit)) {
        std::string s(size_t(std::max<int64_t>(width - 2, 0)), ' ');
        return s + "??";
      }
      int64_t line = 1;
      for (int64_t p = b->begv; p < b->pt; ++p)
        if (b->text[size_t(p - 1)] == U'\n') ++line;
      return pint2str(width, line);
    }
    case 'm': *string = var("mode-name"); break;
    case 'n':
      if (b->begv > 1 || b->zv < int64_t(b->text.size()) + 1) return " Narrow";
      break;
    case 'o':
    case 'p':
    case 'P':
    case 'q': {
      int64_t toppos = window_start(), botpos = window_end();
      int64_t begv = b->begv, zv = b->zv;
      char buf[32];
      if (c == 'p') {
        if (botpos >= zv) return toppos <= begv ? "All" : "Bottom";
        if (toppos <= begv) return "Top";
        snprintf(buf, sizeof buf, "%2d%%", percent99(toppos - begv, zv - begv));
        return buf;
      }
      if (c == 'P') {
        if (zv <= botpos) return toppos <= begv ? "All" : "Bottom";
        snprintf(buf, sizeof buf, begv < toppos ? "%2d%%" : "Top%2d%%", percent99(botpos - begv, zv - begv));
        return buf;
      }
      if (c == 'o') {
        if (zv <= botpos) return toppos <= begv ? "All" : "Bottom";
        if (toppos <= begv) return "Top";
        snprintf(buf, sizeof buf, "%2d%%", percent99(toppos - begv, (toppos - begv) + (zv - botpos)));
        return buf;
      }
      if (toppos <= begv && zv <= botpos) return "All   ";
      int top = toppos <= begv ? 0 : percent99(toppos - begv, zv - begv);
      int bot = zv <= botpos ? 100 : percent99(botpos - begv, zv - begv);
      if (top == bot) snprintf(buf, sizeof buf, "%d%%", top);
      else snprintf(buf, sizeof buf, "%d-%d%%", top, bot);
      return buf;
    }
    case 's': {
      Value proc = call("get-buffer-process", {bv});
      if (nilp(proc)) return "no process";
      *string = call("symbol-name", {call("process-status", {proc})});
      break;
    }
    case '@': {
      Value dir = var("default-directory");
      Value remote = Qnil;
      if (stringp(dir)) {
        HandlerState hs;
        try { remote = call("file-remote-p", {dir}); } catch (LispSignal&) { hs.restore(); remote = Qnil; }
      }
      return nilp(remote) ? "-" : "@";
    }
    case 'z':
    case 'Z': {
      std::string out;
      if (!truthy(call("display-graphic-p", {call("window-frame", {window})}))) {
        // The terminal never needs EOL conversion: no EOL mnemonic here.
        out += coding_mnemonic(call("keyboard-coding-system", {}), false);
        out += coding_mnemonic(call("terminal-coding-system", {}), false);
      }
      out += coding_mnemonic(var("buffer-file-coding-system"), c == 'Z');
      return out;
    }
    default: break;
  }
  if (stringp(*string)) return std::string(xstring(*string)->sv());
  *string = Qnil;
  return "";
}

int64_t ModeLine::element(int depth, int64_t field_width, int64_t precision, Value elt, Value props, bool risky) {
  int64_t n = 0;
  bool literal = false;
  GcRoot k1(elt), k2(props);
  for (;;) {   // tail_recurse
    if (depth > 100) elt = make_string_auto("*too-deep*");
    ++elt_no;
    ++depth;
    if (stringp(elt)) {
      if (xstring(elt)->size > 0 && (!nilp(props) || risky)) {
        Value oprops = call("text-properties-at", {make_fixnum(0), elt});
        if (!equal(props, oprops) || risky) {
          if (!nilp(oprops) && !risky) {
            oprops = call("copy-sequence", {oprops});
            for (Value t = props; consp(t) && consp(XCDR(t)); t = XCDR(XCDR(t)))
              oprops = call("plist-put", {oprops, XCAR(t), XCAR(XCDR(t))});
            props = oprops;
          }
          elt = call("copy-sequence", {elt});
          call("set-text-properties", {make_fixnum(0), make_fixnum(xstring(elt)->size), props, elt});
        }
      }
      if (literal) {
        n += store_lisp(elt, true, 0, precision - n, elt_no_props());
        break;
      }
      std::vector<int64_t> cs = string_to_chars(elt);
      size_t offset = 0;
      while ((precision <= 0 || n < precision) && offset < cs.size()) {
        size_t last = offset;
        while (offset < cs.size() && cs[offset] != '%') ++offset;
        if (offset != last) {
          // Literal text up to the next %; PRECISION counts columns.
          size_t end = offset;
          if (precision > 0) {
            int64_t room = precision - n, w = 0;
            end = last;
            while (end < offset) {
              int64_t cw = xfixnum(call("char-width", {make_fixnum(cs[end])}));
              if (w + cw > room) break;
              w += cw;
              ++end;
            }
          }
          Value piece = Fsubstring(elt, make_fixnum(int64_t(last)), make_fixnum(int64_t(end)));
          n += store_lisp(piece, false, 0, 0, elt_no_props());
          if (end < offset) break;
          continue;
        }
        // c == '%'
        size_t percent = offset++;
        int64_t field = 0;
        while (offset < cs.size() && cs[offset] >= '0' && cs[offset] <= '9') field = field * 10 + (cs[offset++] - '0');
        int64_t c = offset < cs.size() ? cs[offset++] : 0;
        if (field_width - n > 0 && field > field_width - n) field = field_width - n;
        int64_t prec = precision - n;
        if (c == 'M') {
          n += element(depth, field, prec, var("global-mode-string"), props, risky);
        } else if (c != 0) {
          Value string;
          std::string spec = decode_spec(c, field, &string);
          Value tem = make_string_auto(spec);
          GcRoot kt(tem);
          Value p = call("text-properties-at", {make_fixnum(int64_t(percent)), elt});
          p = call("plist-put", {call("copy-sequence", {p}), Q<"mode-line-elt-no">, make_fixnum(elt_no)});
          GcRoot kp(p);
          n += store_lisp_spec(tem, field, prec, p);
        } else {
          break;
        }
      }
      break;
    }
    if (symbolp(elt)) {
      if (nilp(call("get", {elt, Q<"risky-local-variable">}))) risky = true;
      Value val = find_symbol_value(elt);
      if (!(val == Qunbound)) {
        if (stringp(val)) literal = true;
        if (!(val == elt)) {
          elt = val;
          continue;
        }
      }
      break;
    }
    if (consp(elt)) {
      Value car = XCAR(elt);
      if (car == Q<":eval">) {
        if (risky) break;
        if (consp(XCDR(elt))) {
          Value spec = safe_eval(XCAR(XCDR(elt)));
          n += element(depth, field_width - n, precision - n, spec, props, risky);
        }
        break;
      }
      if (car == Q<":propertize">) {
        if (risky) break;
        if (consp(XCDR(elt))) n += element(depth, field_width - n, precision - n, XCAR(XCDR(elt)), XCDR(XCDR(elt)), risky);
        break;
      }
      if (symbolp(car)) {
        Value val = find_symbol_value(car);
        elt = XCDR(elt);
        if (!consp(elt)) { elt = make_string_auto("*invalid*"); continue; }
        if (!(val == Qunbound) && !nilp(val)) {
          elt = XCAR(elt);
          continue;
        }
        elt = XCDR(elt);
        if (nilp(elt)) break;
        if (!consp(elt)) { elt = make_string_auto("*invalid*"); continue; }
        elt = XCAR(elt);
        continue;
      }
      if (fixnump(car)) {
        int64_t lim = xfixnum(car);
        elt = XCDR(elt);
        if (lim < 0) precision = precision <= 0 ? -lim : std::min(precision, -lim);
        else if (lim > 0) {
          if (precision > 0) lim = std::min(precision, lim);
          field_width = std::max(lim, field_width);
        }
        continue;
      }
      if (stringp(car) || consp(car)) {
        int64_t guard = 0;
        for (Value l = elt; consp(l) && guard < 100000; l = XCDR(l), ++guard) {
          if (0 < precision && precision <= n) break;
          n += element(depth, !consp(XCDR(l)) ? field_width - n : 0, precision - n, XCAR(l), props, risky);
        }
        break;
      }
      elt = make_string_auto("*invalid*");
      continue;
    }
    elt = make_string_auto("*invalid*");
  }
  if (field_width > 0 && n < field_width) n += store_c("", field_width - n, 0, Qnil);
  return n;
}

// The %-spec text keeps the properties found at the % in the format
// string (store_mode_line_string (NULL, tem, false, field, prec, props)).
int64_t ModeLine::store_lisp_spec(Value s, int64_t field, int64_t prec, Value props) {
  return store_lisp(s, false, field, prec, props);
}

}  // namespace

EL_INIT(init_modeline) {
  DEFUN("format-mode-line", (Value format, Opt<Value> face_arg, Opt<Value> window_arg, Opt<Value> buffer_arg) -> Value {
    Value face = face_arg.value_or(Qnil);
    Value window = window_arg.value_or(Qnil);
    if (nilp(window)) window = call("selected-window", {});
    if (!truthy(call("window-live-p", {window}))) wrong_type(Q<"window-live-p">, window);
    Value buffer = buffer_arg.value_or(Qnil);
    if (nilp(buffer)) buffer = call("window-buffer", {window});
    if (!pvecp(buffer, PVec::Buffer)) wrong_type(Q<"bufferp">, buffer);
    if (!truthy(call("buffer-live-p", {buffer}))) error("Attempt to format a mode line for a dead buffer");
    // xdisp.c: a no-op when noninteractive.
    if (nilp(format) || truthy(var("noninteractive"))) return make_string("", false);
    bool no_props = integerp(face);
    if (no_props) face = Qnil;
    Value selected = call("selected-window", {});
    if (face == Qt) face = window == selected ? Q<"mode-line-active"> : Q<"mode-line-inactive">;
    else if (face == Q<"default">) face = Qnil;

    ModeLine ml;
    ml.noprop = no_props;
    ml.window = window;
    ml.string_face = face;
    ml.string_face_prop = nilp(face) ? Qnil : list2(Q<"face">, face);
    GcRoot k1(ml.string_face), k2(ml.string_face_prop), k3(ml.window);

    // Format in WINDOW with BUFFER current, restoring both afterwards.
    Value old_buffer = current_buffer_value();
    GcRoot k4(old_buffer), k5(selected);
    auto restore = [&] {
      if (truthy(call("window-live-p", {selected}))) call("select-window", {selected, Qt});
      if (truthy(call("buffer-live-p", {old_buffer}))) call("set-buffer", {old_buffer});
    };
    try {
      call("select-window", {window, Qt});
      call("set-buffer", {buffer});
      ml.element(0, 0, 0, format, Qnil, false);
    } catch (...) {
      restore();
      throw;
    }
    restore();
    Value pieces = Qnil;
    for (size_t i = ml.pieces.size(); i-- > 0;) pieces = cons(ml.pieces[i], pieces);
    GcRoot kp(pieces);
    Value str = nilp(pieces) ? make_string("", false) : call("apply", {Q<"concat">, pieces});
    if (no_props) str = call("substring-no-properties", {str});
    return str;
  });
}

}  // namespace el
