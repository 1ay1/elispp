// editor/bidi.cpp — the explicit-level part of bidi.c's UBA (X1–X10:
// embeddings, overrides, isolates, paragraph separators) and
// bidi-find-overridden-directionality (xdisp.c), which uses it to report
// text whose displayed direction was altered by directional controls.
// Implicit resolution and reordering are the display engine's job (maya).
#include <unordered_map>
#include <vector>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

namespace {

enum BidiType {
  UNKNOWN_BT, STRONG_L, STRONG_R, WEAK_EN, WEAK_AN, WEAK_BN, NEUTRAL_B, STRONG_AL, LRE, LRO, RLE, RLO, PDF, LRI, RLI,
  FSI, PDI, WEAK_ES, WEAK_ET, WEAK_CS, WEAK_NSM, NEUTRAL_S, NEUTRAL_WS, NEUTRAL_ON
};
enum Dir { NEUTRAL_DIR, L2R, R2L };
enum Category { STRONG, WEAK, NEUTRAL, EXPLICIT_FORMATTING };
constexpr int BIDI_MAXDEPTH = 125;
constexpr int64_t BIDI_EOB = -1;
constexpr int64_t MAX_STRONG_CHAR_SEARCH = 100000;

BidiType class_type(int64_t c) {
  static std::unordered_map<int64_t, BidiType> cache;
  if (c == BIDI_EOB) return NEUTRAL_B;
  auto it = cache.find(c);
  if (it != cache.end()) return it->second;
  static const std::unordered_map<std::string_view, BidiType> names = {
      {"L", STRONG_L},   {"R", STRONG_R},   {"EN", WEAK_EN},  {"AN", WEAK_AN},  {"BN", WEAK_BN},
      {"B", NEUTRAL_B},  {"AL", STRONG_AL}, {"LRE", LRE},     {"LRO", LRO},     {"RLE", RLE},
      {"RLO", RLO},      {"PDF", PDF},      {"LRI", LRI},     {"RLI", RLI},     {"FSI", FSI},
      {"PDI", PDI},      {"ES", WEAK_ES},   {"ET", WEAK_ET},  {"CS", WEAK_CS},  {"NSM", WEAK_NSM},
      {"S", NEUTRAL_S},  {"WS", NEUTRAL_WS}, {"ON", NEUTRAL_ON}};
  Value v = funcall_lisp(Q<"get-char-code-property">, {make_fixnum(c), Q<"bidi-class">});
  BidiType t = STRONG_L;
  if (symbolp(v)) {
    auto n = names.find(symbol_name(v));
    if (n != names.end()) t = n->second;
  }
  cache.emplace(c, t);
  return t;
}

// bidi_get_type: apply a directional override.
BidiType get_type(int64_t c, Dir override) {
  BidiType t = class_type(c);
  switch (t) {
    case WEAK_BN: case NEUTRAL_B: case LRE: case LRO: case RLE: case RLO: case PDF: case LRI: case RLI: case FSI:
    case PDI:
      return t;
    default:
      return override == L2R ? STRONG_L : override == R2L ? STRONG_R : t;
  }
}

Category category(BidiType t) {
  switch (t) {
    case STRONG_L: case STRONG_R: case STRONG_AL: return STRONG;
    case WEAK_EN: case WEAK_ES: case WEAK_ET: case WEAK_AN: case WEAK_CS: case WEAK_NSM: case WEAK_BN: return WEAK;
    case NEUTRAL_B: case NEUTRAL_S: case NEUTRAL_WS: case NEUTRAL_ON: return NEUTRAL;
    default: return EXPLICIT_FORMATTING;
  }
}

// Text being scanned: chars at positions [0, size) of a string, or buffer
// positions [begv, zv) mapped to char codes.
struct Text {
  const BufferObj* buf = nullptr;
  std::vector<int64_t> chars;   // for strings
  int64_t begv = 0, zv = 0;
  int64_t at(int64_t pos) const {
    if (pos >= zv) return BIDI_EOB;
    return buf ? int64_t(buf->text[size_t(pos - 1)]) : chars[size_t(pos)];
  }
};

struct Level { int level; Dir override; bool isolate; };

struct BidiIt {
  const Text* text;
  int64_t charpos = 0;
  int64_t ch = 0;
  BidiType type = NEUTRAL_B, orig_type = NEUTRAL_B, prev_type = UNKNOWN_BT;
  bool first = true;
  std::vector<Level> stack;
  int invalid_levels = 0, invalid_isolates = 0, isolate_level = 0;
  Dir paragraph_dir = L2R;

  void paragraph_init(Dir d) {
    paragraph_dir = d;
    stack.assign(1, Level{d == R2L ? 1 : 0, NEUTRAL_DIR, false});
    invalid_levels = invalid_isolates = isolate_level = 0;
  }
  void push(int level, Dir ov, bool iso) { stack.push_back({level, ov, iso}); }
  int pop() {
    if (stack.size() > 1) stack.pop_back();
    return stack.back().level;
  }

  // bidi_fetch_char_skip_isolates + find_first_strong_char (stop_at_pdi):
  // the first strong type after the FSI at POS, skipping nested isolates.
  BidiType first_strong_after_fsi(int64_t pos) const {
    int64_t p = pos + 1, start = p;
    auto skip_isolate = [&](int64_t q) {
      int depth = 1;
      for (++q; q < text->zv && depth > 0; ++q) {
        BidiType t = class_type(text->at(q));
        if (t == LRI || t == RLI || t == FSI) ++depth;
        else if (t == PDI) --depth;
        else if (t == NEUTRAL_B) break;
      }
      return q;
    };
    while (p < text->zv && p - start < MAX_STRONG_CHAR_SEARCH) {
      BidiType t = class_type(text->at(p));
      if (t == LRI || t == RLI || t == FSI) { p = skip_isolate(p); continue; }
      if (category(t) == STRONG || t == PDI || t == NEUTRAL_B) return t;
      ++p;
    }
    return NEUTRAL_B;
  }

  // bidi_resolve_explicit (X1–X8) followed by the X6 override of
  // bidi_resolve_weak; sets type/orig_type and returns the type.
  BidiType resolve() {
    BidiType prev;
    if (first) {
      first = false;
      prev = prev_type;
    } else if (charpos < text->zv) {
      ++charpos;
      prev = orig_type;
    } else {
      prev = NEUTRAL_B;
    }
    int current_level = stack.back().level;
    bool isolate_status = stack.back().isolate;
    Dir override = stack.back().override;
    int new_level = current_level;
    if (charpos >= text->zv) {
      ch = BIDI_EOB;
    } else {
      // LRI, RLI and PDF change the level of the *following* characters.
      switch (prev) {
        case RLI:
          if (current_level < BIDI_MAXDEPTH && invalid_levels == 0 && invalid_isolates == 0) {
            new_level = ((current_level + 1) & ~1) + 1;
            ++isolate_level;
            push(new_level, NEUTRAL_DIR, true);
          } else {
            ++invalid_isolates;
          }
          break;
        case LRI:
          if (current_level < BIDI_MAXDEPTH - 1 && invalid_levels == 0 && invalid_isolates == 0) {
            new_level = (current_level + 2) & ~1;
            ++isolate_level;
            push(new_level, NEUTRAL_DIR, true);
          } else {
            ++invalid_isolates;
          }
          break;
        case PDF:
          if (!invalid_isolates) {
            if (invalid_levels) --invalid_levels;
            else if (!isolate_status && stack.size() > 1) new_level = pop();
          }
          break;
        default: break;
      }
      ch = text->at(charpos);
    }
    BidiType t = get_type(ch, NEUTRAL_DIR);
    orig_type = t;
    switch (t) {
      case RLE: case RLO:
        t = WEAK_BN;
        if (new_level < BIDI_MAXDEPTH && invalid_levels == 0 && invalid_isolates == 0) {
          new_level = ((new_level + 1) & ~1) + 1;
          push(new_level, orig_type == RLE ? NEUTRAL_DIR : R2L, false);
        } else if (invalid_isolates == 0) {
          ++invalid_levels;
        }
        break;
      case LRE: case LRO:
        t = WEAK_BN;
        if (new_level < BIDI_MAXDEPTH - 1 && invalid_levels == 0 && invalid_isolates == 0) {
          new_level = (new_level + 2) & ~1;
          push(new_level, orig_type == LRE ? NEUTRAL_DIR : L2R, false);
        } else if (invalid_isolates == 0) {
          ++invalid_levels;
        }
        break;
      case FSI: {
        BidiType s = first_strong_after_fsi(charpos);
        t = s != STRONG_R && s != STRONG_AL ? LRI : RLI;
        orig_type = t;
        break;
      }
      case PDI:
        if (invalid_isolates) {
          --invalid_isolates;
        } else if (isolate_level > 0) {
          invalid_levels = 0;
          while (!stack.back().isolate && stack.size() > 1) pop();
          pop();
          --isolate_level;
        }
        break;
      case PDF: t = WEAK_BN; break;
      default: break;
    }
    if (t == NEUTRAL_B) {   // X8: a paragraph separator ends all embeddings
      invalid_levels = invalid_isolates = isolate_level = 0;
      stack.resize(1);
    }
    // bidi_resolve_weak X6: apply the directional override.
    Dir ov = stack.back().override;
    if (ov == R2L) t = STRONG_R;
    else if (ov == L2R) t = STRONG_L;
    type = t;
    return t;
  }

  // bidi_find_first_overridden
  int64_t find_first_overridden() {
    int64_t eob = text->zv, found = eob;
    int max_l2r = paragraph_dir == L2R ? 0 : 2, max_r2l = 1, max_weak = paragraph_dir == L2R ? 1 : 2;
    do {
      BidiType t = resolve();
      int level = stack.back().level;
      Category cat = category(orig_type);
      if ((t == STRONG_R && orig_type == STRONG_L) || (t == STRONG_L && (orig_type == STRONG_R || orig_type == STRONG_AL)) ||
          ((orig_type == STRONG_L || orig_type == WEAK_EN) && level > max_l2r) ||
          ((orig_type == STRONG_R || orig_type == STRONG_AL) && level > max_r2l) ||
          ((cat == WEAK || orig_type == NEUTRAL_ON) && level > max_weak))
        found = charpos;
    } while (found == eob && charpos < eob && ch != BIDI_EOB && ch != '\n');
    return found;
  }
};

}  // namespace

EL_INIT(init_bidi) {
  DEFUN("bidi-find-overridden-directionality",
        (Value from, Value to, Opt<Value> object_opt, Opt<Value> base_dir) -> Value {
    Value object = object_opt.value_or(Qnil);
    if (!nilp(object) && funcall_lisp(Q<"windowp">, {object}) != Qnil)
      object = funcall_lisp(Q<"window-buffer">, {object});
    Text text;
    int64_t from_pos, to_pos, start;
    if (stringp(object)) {
      if (!xstring(object)->multibyte()) return Qnil;
      text.chars = string_to_chars(object);
      text.zv = int64_t(text.chars.size());
      Value r = funcall_lisp(Q<"substring">, {object, from, to});   // validate_subarray
      (void)r;
      from_pos = nilp(from) ? 0 : xfixnum(from);
      to_pos = nilp(to) ? text.zv : xfixnum(to);
      if (from_pos < 0) from_pos += text.zv;
      if (to_pos < 0) to_pos += text.zv;
      if (from_pos >= text.zv) return Qnil;
      start = 0;
    } else {
      Value bv = nilp(object) ? current_buffer_value() : object;
      BufferObj* b = as<BufferObj>(bv).ptr();
      if (nilp(funcall_lisp(Q<"buffer-local-value">, {Q<"bidi-display-reordering">, bv})) || !b->multibyte) return Qnil;
      text.buf = b;
      text.begv = b->begv;
      text.zv = b->zv;
      from_pos = position_arg(from);
      to_pos = position_arg(to);
      if (from_pos > to_pos) std::swap(from_pos, to_pos);
      if (from_pos < b->begv || to_pos > b->zv) args_out_of_range(from, to);
      if (from_pos >= b->zv) return Qnil;
      // Start at the beginning of FROM's line.
      start = from_pos;
      while (start > b->begv && b->text[size_t(start - 2)] != U'\n') --start;
    }
    BidiIt it;
    it.text = &text;
    it.charpos = start;
    Dir bdir = base_dir && *base_dir == Q<"right-to-left"> ? R2L : L2R;
    int64_t found;
    // xdisp.c compares against the current buffer's ZV even for strings,
    // so a string is only scanned up to its first newline.
    int64_t loop_zv = stringp(object) ? native_of<BufferObj>(current_buffer_value())->zv : text.zv;
    do {
      it.paragraph_init(bdir);
      while ((found = it.find_first_overridden()) < from_pos) {}
    } while (found == loop_zv && it.ch == '\n' && it.charpos < to_pos);
    return from_pos <= found && found < to_pos ? make_fixnum(found) : Qnil;
  });
}

}  // namespace el
