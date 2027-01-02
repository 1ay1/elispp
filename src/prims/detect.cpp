// prims/detect.cpp — coding-system detection, a port of coding.c's
// detect_coding_system and the per-category detectors (iso-2022, utf-8,
// utf-16, emacs-mule, sjis, big5, charset, ccl) and detect_eol.
#include "prims/detect.hpp"
#include <cstring>
#include "prims/charset.hpp"
#include "prims/defun.hpp"

namespace el {

namespace {

enum Cat {
  C_ISO_7, C_ISO_7_TIGHT, C_ISO_8_1, C_ISO_8_2, C_ISO_7_ELSE, C_ISO_8_ELSE, C_UTF_8_AUTO, C_UTF_8_NOSIG,
  C_UTF_8_SIG, C_UTF_16_AUTO, C_UTF_16_BE, C_UTF_16_LE, C_UTF_16_BE_NOSIG, C_UTF_16_LE_NOSIG, C_CHARSET,
  C_SJIS, C_BIG5, C_CCL, C_EMACS_MULE, C_RAW_TEXT, C_UNDECIDED, C_MAX
};
constexpr int M(int c) { return 1 << c; }
constexpr int M_ISO_7BIT = M(C_ISO_7) | M(C_ISO_7_TIGHT);
constexpr int M_ISO_8BIT = M(C_ISO_8_1) | M(C_ISO_8_2);
constexpr int M_ISO_ELSE = M(C_ISO_7_ELSE) | M(C_ISO_8_ELSE);
constexpr int M_ISO_ESCAPE = M(C_ISO_7) | M(C_ISO_7_TIGHT) | M(C_ISO_7_ELSE) | M(C_ISO_8_ELSE);
constexpr int M_ISO = M_ISO_7BIT | M_ISO_8BIT | M_ISO_ELSE;
constexpr int M_UTF_8 = M(C_UTF_8_AUTO) | M(C_UTF_8_NOSIG) | M(C_UTF_8_SIG);
constexpr int M_UTF_16 = M(C_UTF_16_AUTO) | M(C_UTF_16_BE) | M(C_UTF_16_LE) | M(C_UTF_16_BE_NOSIG) | M(C_UTF_16_LE_NOSIG);
constexpr int M_ANY = M_ISO | M_UTF_8 | M_UTF_16 | M(C_CHARSET) | M(C_SJIS) | M(C_BIG5) | M(C_CCL) | M(C_EMACS_MULE);
constexpr int ISO_CODE_ESC = 0x1B, ISO_CODE_SI = 0x0F, ISO_CODE_SO = 0x0E, ISO_CODE_SS2 = 0x8E,
              ISO_CODE_SS3 = 0x8F, ISO_CODE_CSI = 0x9B;
constexpr int64_t F_SINGLE_SHIFT = 0x0020, F_LATIN_EXTRA = 0x1000;
constexpr int EOL_SEEN_NONE = 0, EOL_SEEN_LF = 1, EOL_SEEN_CR = 2, EOL_SEEN_CRLF = 4;

struct Info {
  int checked = 0, found = 0, rejected = 0;
};

struct Src {
  const unsigned char* begin;
  const unsigned char* end;
  size_t head_ascii = 0;
  size_t nchars;   // coding->src_chars (bytes for unibyte input)
};

bool latin_extra(int c) {
  Value t = find_symbol_value(Q<"latin-extra-code-table">);
  if (!vectorp(t) || uint64_t(c) >= xvector(t)->size) return false;
  return !nilp(xvector(t)->items()[c]);
}

bool safe_charset_p(const DetectEnv& env, int cat, Charset* cs) {
  const DetectCategory& dc = env.cats[cat];
  if (!dc.defined) return false;
  if (dc.any_iso_charset) return cs != nullptr;
  for (Charset* x : dc.charsets)
    if (x == cs) return true;
  return false;
}

// ------------------------------------------------------------ iso-2022
bool detect_iso_2022(const DetectEnv& env, const Src& s, Info& di) {
  const unsigned char *src = s.begin + s.head_ascii, *end = s.end;
  bool single_shifting = false;
  int rejected = 0, found = 0, composition_count = -1;
  bool inhibit = !nilp(find_symbol_value(Q<"inhibit-iso-escape-detection">));
  di.checked |= M_ISO;
  auto more = [&](int& c) -> bool {
    if (src >= end) return false;
    c = *src++;
    return true;
  };
  int c, c1;
  while (rejected != M_ISO) {
    if (!more(c)) goto no_more;
    switch (c) {
      case ISO_CODE_ESC: {
        if (inhibit) break;
        single_shifting = false;
        if (!more(c)) goto no_more;
        if (c == 'N' || c == 'O') {
          single_shifting = true;
          rejected |= M_ISO_7BIT | M_ISO_8BIT;
          break;
        }
        if (c == '1') {
          if (composition_count < 0 || composition_count > 4) break;
          composition_count = -1;
          found |= M_ISO;
          break;
        }
        if (c >= '0' && c <= '4') {
          composition_count = 0;
          break;
        }
        Charset* cs = nullptr;
        if (c >= '(' && c <= '/') {
          if (!more(c1)) goto no_more;
          if (c1 < ' ' || c1 >= 0x80 || !(cs = iso_charset_table[0][c >= ','][c1])) {
            if (c1 >= 0x80) rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
            break;
          }
        } else if (c == '$') {
          if (!more(c)) goto no_more;
          if (c >= '@' && c <= 'B') {
            cs = iso_charset_table[1][0][c];
          } else if (c >= '(' && c <= '/') {
            if (!more(c1)) goto no_more;
            if (c1 < ' ' || c1 >= 0x80 || !(cs = iso_charset_table[1][c >= ','][c1])) {
              if (c1 >= 0x80) rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
              break;
            }
          } else {
            if (c >= 0x80) rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
            break;
          }
        } else {
          if (c >= 0x80) rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
          break;
        }
        rejected |= M_ISO_8BIT;
        for (int cat : {C_ISO_7, C_ISO_7_TIGHT, C_ISO_7_ELSE, C_ISO_8_ELSE}) {
          if (cs && safe_charset_p(env, cat, cs)) found |= M(cat);
          else rejected |= M(cat);
        }
        break;
      }
      case ISO_CODE_SO:
      case ISO_CODE_SI:
        if (inhibit) break;
        single_shifting = false;
        rejected |= M_ISO_7BIT | M_ISO_8BIT;
        break;
      case ISO_CODE_CSI:
        single_shifting = false;
        rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
        found |= M(C_ISO_8_ELSE);
        goto check_extra_latin;
      case ISO_CODE_SS2:
      case ISO_CODE_SS3:
        if (inhibit) break;
        single_shifting = false;
        rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
        if (env.cats[C_ISO_8_1].iso_flags & F_SINGLE_SHIFT) {
          found |= M(C_ISO_8_1);
          single_shifting = true;
        }
        if (env.cats[C_ISO_8_2].iso_flags & F_SINGLE_SHIFT) {
          found |= M(C_ISO_8_2);
          single_shifting = true;
        }
        if (single_shifting) break;
        goto check_extra_latin;
      default:
        if (c < 0x80) {
          if (composition_count >= 0) composition_count++;
          single_shifting = false;
          break;
        }
        rejected |= M_ISO_7BIT | M(C_ISO_7_ELSE);
        if (c >= 0xA0) {
          found |= M(C_ISO_8_1);
          if (!single_shifting && !(rejected & M(C_ISO_8_2))) {
            ptrdiff_t len = 1;
            while (src < end) {
              const unsigned char* base = src;
              c = *src++;
              if (c < 0xA0) {
                src = base;
                break;
              }
              len++;
            }
            if ((len & 1) && src < end) {
              rejected |= M(C_ISO_8_2);
              if (composition_count >= 0) composition_count += int(len);
            } else {
              found |= M(C_ISO_8_2);
              if (composition_count >= 0) composition_count += int(len / 2);
            }
          }
          break;
        }
      check_extra_latin:
        if (!latin_extra(c)) {
          rejected = M_ISO;
          break;
        }
        if (env.cats[C_ISO_8_1].iso_flags & F_LATIN_EXTRA) found |= M(C_ISO_8_1);
        else rejected |= M(C_ISO_8_1);
        rejected |= M(C_ISO_8_2);
        break;
    }
  }
  di.rejected |= M_ISO;
  return false;
no_more:
  di.rejected |= rejected;
  di.found |= (found & ~rejected);
  return true;
}

// ------------------------------------------------------------ utf-8
bool detect_utf_8(const Src& s, Info& di, size_t* nchars_out) {
  const unsigned char *src = s.begin, *end = s.end, *base;
  bool bom = false;
  size_t nchars = s.head_ascii;
  di.checked |= M_UTF_8;
  src += nchars;
  if (src == s.begin && src + 3 < end && src[0] == 0xEF && src[1] == 0xBB && src[2] == 0xBF) {
    bom = true;
    src += 3;
    nchars++;
  }
  for (;;) {
    base = src;
    if (src >= end) goto no_more;
    {
      int c = *src++;
      if (c < 0x80) {
        nchars++;
        if (c == '\r' && src < end && *src == '\n') {
          src++;
          nchars++;
        }
        continue;
      }
      auto extra = [&](int& x) -> int {
        if (src >= end) return -1;
        x = *src++;
        return (x & 0xC0) == 0x80 ? 1 : 0;
      };
      int c1, c2, c3, c4, r;
      if ((r = extra(c1)) < 0) goto no_more;
      if (!r) break;
      if ((c & 0xE0) == 0xC0) { nchars++; continue; }
      if ((r = extra(c2)) < 0) goto no_more;
      if (!r) break;
      if ((c & 0xF0) == 0xE0) { nchars++; continue; }
      if ((r = extra(c3)) < 0) goto no_more;
      if (!r) break;
      if ((c & 0xF8) == 0xF0) { nchars++; continue; }
      if ((r = extra(c4)) < 0) goto no_more;
      // coding.c: a 5-octet lead would need c < MAX_MULTIBYTE_LEADING_CODE
      // (0xF8), which no 5-octet lead satisfies.
      (void)r;
      break;
    }
  }
  di.rejected |= M_UTF_8;
  return false;
no_more:
  if (base < src) {
    di.rejected |= M_UTF_8;
    return false;
  }
  if (bom) {
    di.found |= M(C_UTF_8_AUTO) | M(C_UTF_8_SIG) | M(C_UTF_8_NOSIG);
  } else {
    di.rejected |= M(C_UTF_8_SIG);
    if (nchars < size_t(end - s.begin)) di.found |= M(C_UTF_8_AUTO) | M(C_UTF_8_NOSIG);
  }
  if (nchars_out) *nchars_out = nchars;
  return true;
}

// ------------------------------------------------------------ utf-16
bool detect_utf_16(const Src& s, Info& di) {
  const unsigned char *src = s.begin, *end = s.end;
  di.checked |= M_UTF_16;
  if (s.nchars & 1) {
    di.rejected |= M_UTF_16;
    return false;
  }
  auto two = [&](int& a, int& b) -> bool {
    if (src >= end) return false;
    a = *src++;
    b = src < end ? *src++ : -1;
    return true;
  };
  int c1, c2;
  if (!two(c1, c2)) return true;
  if (c1 == 0xFF && c2 == 0xFE) {
    di.found |= M(C_UTF_16_LE) | M(C_UTF_16_AUTO);
    di.rejected |= M(C_UTF_16_BE) | M(C_UTF_16_BE_NOSIG) | M(C_UTF_16_LE_NOSIG);
  } else if (c1 == 0xFE && c2 == 0xFF) {
    di.found |= M(C_UTF_16_BE) | M(C_UTF_16_AUTO);
    di.rejected |= M(C_UTF_16_LE) | M(C_UTF_16_BE_NOSIG) | M(C_UTF_16_LE_NOSIG);
  } else if (c2 < 0) {
    di.rejected |= M_UTF_16;
    return false;
  } else {
    unsigned char e[256] = {0}, o[256] = {0};
    unsigned e_num = 1, o_num = 1;
    e[c1] = 1;
    o[c2] = 1;
    di.rejected |= M(C_UTF_16_AUTO) | M(C_UTF_16_BE) | M(C_UTF_16_LE);
    while ((di.rejected & M_UTF_16) != M_UTF_16) {
      if (!two(c1, c2)) break;
      if (c2 < 0) break;
      if (!e[c1]) {
        e[c1] = 1;
        if (++e_num >= 128) di.rejected |= M(C_UTF_16_BE_NOSIG);
      }
      if (!o[c2]) {
        o[c2] = 1;
        if (++o_num >= 128) di.rejected |= M(C_UTF_16_LE_NOSIG);
      }
    }
    return false;
  }
  return true;
}

// ------------------------------------------------------------ emacs-mule
int emacs_mule_bytes(int c) {
  // coding.c emacs_mule_bytes: 1 for ASCII; for leading codes the charset's
  // dimension + 1 (official) or + 2 (private, >= 0xA0); 3/4 for the
  // private-charset prefixes 0x9A..0x9D.
  if (c < 0x80) return 1;
  if (c == 0x9A || c == 0x9B) return 3;
  if (c == 0x9C || c == 0x9D) return 4;
  Charset* cs = emacs_mule_charset[c];
  if (!cs) return 1;
  return int(cs->dimension) + (c < 0xA0 ? 1 : 2);
}

bool detect_emacs_mule(const Src& s, Info& di) {
  const unsigned char *src = s.begin + s.head_ascii, *end = s.end, *base;
  int found = 0;
  di.checked |= M(C_EMACS_MULE);
  for (;;) {
    base = src;
    if (src >= end) goto no_more;
    int c = *src++;
    if (c == 0x80) {
    repeat : {
      const unsigned char* start = src;
      do {
        if (src >= end) goto no_more;
        c = *src++;
      } while (c >= 0xA0);
      if (src - start <= 4) break;
      found = M(C_EMACS_MULE);
      if (c == 0x80) goto repeat;
    }
    }
    if (c < 0x80) {
      if (c < 0x20 && (c == ISO_CODE_ESC || c == ISO_CODE_SI || c == ISO_CODE_SO)) break;
    } else {
      int more = emacs_mule_bytes(c) - 1;
      while (more > 0) {
        if (src >= end) goto no_more;
        c = *src++;
        if (c < 0xA0) {
          src--;
          break;
        }
        more--;
      }
      if (more != 0) break;
      found = M(C_EMACS_MULE);
    }
  }
  di.rejected |= M(C_EMACS_MULE);
  return false;
no_more:
  if (base < src) {
    di.rejected |= M(C_EMACS_MULE);
    return false;
  }
  di.found |= found;
  return true;
}

// ------------------------------------------------------------ sjis / big5
bool detect_sjis(const DetectEnv& env, const Src& s, Info& di) {
  const unsigned char *src = s.begin + s.head_ascii, *end = s.end, *base;
  int found = 0;
  int max_first = env.cats[C_SJIS].charsets.size() <= 3 ? 0xEF : 0xFC;
  di.checked |= M(C_SJIS);
  for (;;) {
    base = src;
    if (src >= end) goto no_more;
    int c = *src++;
    if (c < 0x80) continue;
    if ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= max_first)) {
      if (src >= end) goto no_more;
      c = *src++;
      if (c < 0x40 || c == 0x7F || c > 0xFC) break;
      found = M(C_SJIS);
    } else if (c >= 0xA0 && c < 0xE0) {
      found = M(C_SJIS);
    } else {
      break;
    }
  }
  di.rejected |= M(C_SJIS);
  return false;
no_more:
  if (base < src) {
    di.rejected |= M(C_SJIS);
    return false;
  }
  di.found |= found;
  return true;
}

bool detect_big5(const Src& s, Info& di) {
  const unsigned char *src = s.begin + s.head_ascii, *end = s.end, *base;
  int found = 0;
  di.checked |= M(C_BIG5);
  for (;;) {
    base = src;
    if (src >= end) goto no_more;
    int c = *src++;
    if (c < 0x80) continue;
    if (c >= 0xA1) {
      if (src >= end) goto no_more;
      c = *src++;
      if (c < 0x40 || (c >= 0x7F && c <= 0xA0)) return false;
      found = M(C_BIG5);
    } else {
      break;
    }
  }
  di.rejected |= M(C_BIG5);
  return false;
no_more:
  if (base < src) {
    di.rejected |= M(C_BIG5);
    return false;
  }
  di.found |= found;
  return true;
}

// ------------------------------------------------------------ charset
bool detect_charset(const DetectEnv& env, const Src& s, Info& di) {
  const DetectCategory& dc = env.cats[C_CHARSET];
  const unsigned char *src = s.begin, *end = s.end;
  int found = 0;
  di.checked |= M(C_CHARSET);
  std::string_view name = symbol_name(dc.name);
  bool check_latin_extra = name.starts_with("iso-8859-") || name.starts_with("iso-latin-");
  if (dc.ascii_compatible) src += s.head_ascii;
  for (;;) {
    if (src >= end) goto no_more;
    int c = *src++;
    const std::vector<Charset*>& val = dc.valids[c];
    if (val.empty()) break;
    if (c >= 0x80) {
      if (c < 0xA0 && check_latin_extra && !latin_extra(c)) break;
      found = M(C_CHARSET);
    }
    // coding.c: a single candidate must match all its bytes; a list tries
    // the candidates, smaller dimensions first, continuing the byte index.
    int idx = 1;
    bool ok = false;
    for (Charset* cs : val) {
      int dim = int(cs->dimension);
      while (idx < dim) {
        if (src == end) goto too_short;
        c = *src++;
        int64_t lo = cs->code_space[2 * (dim - 1 - idx)], hi = cs->code_space[2 * (dim - 1 - idx) + 1];
        if (c < lo || c > hi) break;
        idx++;
      }
      if (idx == dim) {
        ok = true;
        break;
      }
      if (val.size() == 1) break;
    }
    if (!ok) break;
  }
too_short:
  di.rejected |= M(C_CHARSET);
  return false;
no_more:
  di.found |= found;
  return true;
}

bool detect_ccl(const DetectEnv& env, const Src& s, Info& di) {
  const DetectCategory& dc = env.cats[C_CCL];
  const unsigned char *src = s.begin, *end = s.end;
  int found = 0;
  di.checked |= M(C_CCL);
  if (dc.ascii_compatible) src += s.head_ascii;
  for (;;) {
    if (src >= end) {
      di.found |= found;
      return true;
    }
    int c = *src++;
    if (!dc.ccl_valids[c]) break;
    if (dc.ccl_valids[c] > 1) found = M(C_CCL);
  }
  di.rejected |= M(C_CCL);
  return false;
}

bool run_detector(const DetectEnv& env, int cat, const Src& s, Info& di) {
  switch (cat) {
    case C_ISO_7: case C_ISO_7_TIGHT: case C_ISO_8_1: case C_ISO_8_2: case C_ISO_7_ELSE: case C_ISO_8_ELSE:
      return detect_iso_2022(env, s, di);
    case C_UTF_8_AUTO: case C_UTF_8_NOSIG: case C_UTF_8_SIG:
      return detect_utf_8(s, di, nullptr);
    case C_UTF_16_AUTO: case C_UTF_16_BE: case C_UTF_16_LE: case C_UTF_16_BE_NOSIG: case C_UTF_16_LE_NOSIG:
      return detect_utf_16(s, di);
    case C_CHARSET: return detect_charset(env, s, di);
    case C_SJIS: return detect_sjis(env, s, di);
    case C_BIG5: return detect_big5(s, di);
    case C_CCL: return detect_ccl(env, s, di);
    case C_EMACS_MULE: return detect_emacs_mule(s, di);
  }
  return false;
}

// ------------------------------------------------------------ eol
int detect_eol(const unsigned char* source, size_t n, int cat) {
  const unsigned char *src = source, *end = source + n;
  int total = 0, eol_seen = EOL_SEEN_NONE;
  constexpr int MAX_EOL_CHECK_COUNT = 3;
  if (M(cat) & M_UTF_16) {
    bool msb = cat == (C_UTF_16_LE | C_UTF_16_LE_NOSIG);   // coding.c's (buggy) test, kept
    int lsb = !msb;
    while (src + 1 < end) {
      unsigned c = src[lsb];
      if (src[msb] == 0 && (c == '\n' || c == '\r')) {
        int this_eol;
        if (c == '\n') this_eol = EOL_SEEN_LF;
        else if (src + 3 >= end || src[msb + 2] != 0 || src[lsb + 2] != '\n') this_eol = EOL_SEEN_CR;
        else {
          this_eol = EOL_SEEN_CRLF;
          src += 2;
        }
        if (eol_seen == EOL_SEEN_NONE) eol_seen = this_eol;
        else if (eol_seen != this_eol) {
          if ((eol_seen == EOL_SEEN_CR && this_eol == EOL_SEEN_CRLF) ||
              (eol_seen == EOL_SEEN_CRLF && this_eol == EOL_SEEN_CR))
            eol_seen = EOL_SEEN_CRLF;
          else {
            eol_seen = EOL_SEEN_LF;
            break;
          }
        }
        if (++total == MAX_EOL_CHECK_COUNT) break;
      }
      src += 2;
    }
  } else {
    while (src < end) {
      unsigned c = *src++;
      if (c == '\n' || c == '\r') {
        int this_eol;
        if (c == '\n') this_eol = EOL_SEEN_LF;
        else if (src >= end || *src != '\n') this_eol = EOL_SEEN_CR;
        else {
          this_eol = EOL_SEEN_CRLF;
          src++;
        }
        if (eol_seen == EOL_SEEN_NONE) eol_seen = this_eol;
        else if (eol_seen != this_eol) {
          if ((eol_seen == EOL_SEEN_CR && this_eol == EOL_SEEN_CRLF) ||
              (eol_seen == EOL_SEEN_CRLF && this_eol == EOL_SEEN_CR))
            eol_seen = EOL_SEEN_CRLF;
          else {
            eol_seen = EOL_SEEN_LF;
            break;
          }
        }
        if (++total == MAX_EOL_CHECK_COUNT) break;
      }
    }
  }
  return eol_seen;
}

}  // namespace

// coding.c detect_coding_system. Returns a list of coding system names
// (subsidiaries chosen by the detected EOL), or just the first if HIGHEST.
Value detect_coding_system(const DetectEnv& env, std::string_view bytes, size_t nchars, bool highest,
                           int coding_cat, Value coding_name, Value eol_type_of_coding,
                           Value (*eol_variant)(Value base, int eol)) {
  Src s{reinterpret_cast<const unsigned char*>(bytes.data()),
        reinterpret_cast<const unsigned char*>(bytes.data()) + bytes.size(), 0, nchars};
  Info di;
  std::vector<int> ids;   // categories, by index into env.cats
  bool null_byte_found = false, eight_bit_found = false;
  int category = -1, this_cat = -1;
  if (coding_cat == C_UNDECIDED) {
    bool inhibit_nbd = env.inhibit_null_byte_detection;
    bool inhibit_ied = env.inhibit_iso_escape_detection;
    const unsigned char* src = s.begin;
    for (; src < s.end; ++src) {
      int c = *src;
      if (c & 0x80) {
        eight_bit_found = true;
        if (null_byte_found) break;
      } else if (c < 0x20) {
        if ((c == ISO_CODE_ESC || c == ISO_CODE_SI || c == ISO_CODE_SO) && !inhibit_ied && !di.checked) {
          if (detect_iso_2022(env, s, di)) {
            if (!(di.rejected & M(C_ISO_7_ELSE))) {
              src = s.end;
              s.head_ascii = size_t(src - s.begin);
            }
            di.rejected |= ~M_ISO_ESCAPE;
            break;
          }
        } else if (!c && !inhibit_nbd) {
          null_byte_found = true;
          if (eight_bit_found) break;
        }
        if (!eight_bit_found) s.head_ascii++;
      } else if (!eight_bit_found) {
        s.head_ascii++;
      }
    }
    if (null_byte_found || eight_bit_found || s.head_ascii < bytes.size() || di.found) {
      if (s.head_ascii == bytes.size()) {
        for (int i = 0; i < C_RAW_TEXT; ++i) {
          category = env.priorities[i];
          this_cat = category;
          if (di.found & M(category)) break;
        }
      } else {
        if (null_byte_found) {
          di.checked |= ~M_UTF_16;
          di.rejected |= ~M_UTF_16;
        } else if (env.prefer_utf_8 && detect_utf_8(s, di, nullptr)) {
          di.checked |= ~M_UTF_8;
          di.rejected |= ~M_UTF_8;
        }
        int i;
        for (i = 0; i < C_RAW_TEXT; ++i) {
          category = env.priorities[i];
          this_cat = category;
          if (!env.cats[category].defined) {
            di.rejected |= M(category);
          } else if (category >= C_RAW_TEXT) {
            continue;
          } else if (di.checked & M(category)) {
            if (highest && (di.found & M(category))) break;
          } else if (run_detector(env, category, s, di) && highest && (di.found & M(category))) {
            if (category == C_UTF_16_AUTO) category = (di.found & M(C_UTF_16_LE)) ? C_UTF_16_LE : C_UTF_16_BE;
            break;
          }
        }
      }
    }
    env.found = di.found != 0;
    if ((di.rejected & M_ANY) == M_ANY || null_byte_found) {
      di.found = M(C_RAW_TEXT);
      ids = {-2};   // no-conversion
    } else if (!di.rejected && !di.found) {
      di.found = M_ANY;
      ids = {C_UNDECIDED};
    } else if (highest) {
      if (di.found) {
        // coding.c: the coding of the category the loop stopped at
        // (`this'), before any utf-16 adjustment of CATEGORY.
        di.found = M(category);
        ids = {this_cat >= 0 ? this_cat : category};
      } else {
        for (int i = 0; i < C_RAW_TEXT; ++i)
          if (!(di.rejected & M(env.priorities[i]))) {
            di.found = M(env.priorities[i]);
            ids = {env.priorities[i]};
            break;
          }
      }
    } else {
      int mask = di.rejected | di.found, found = 0;
      std::vector<int> tail;
      for (int i = C_RAW_TEXT - 1; i >= 0; --i) {
        int cat = env.priorities[i];
        if (!(mask & M(cat))) {
          found |= M(cat);
          if (env.cats[cat].defined) tail = {cat};
        }
      }
      std::vector<int> head;
      for (int i = C_RAW_TEXT - 1; i >= 0; --i) {
        int cat = env.priorities[i];
        if (di.found & M(cat)) head.insert(head.begin(), cat);
      }
      ids = head;
      ids.insert(ids.end(), tail.begin(), tail.end());
      di.found |= found;
    }
  } else if (coding_cat == C_UTF_8_AUTO) {
    if (detect_utf_8(s, di, nullptr)) ids = {(di.found & M(C_UTF_8_SIG)) ? int(C_UTF_8_SIG) : int(C_UTF_8_NOSIG)};
  } else if (coding_cat == C_UTF_16_AUTO) {
    if (detect_utf_16(s, di)) {
      int cat = (di.found & M(C_UTF_16_LE))         ? C_UTF_16_LE
                : (di.found & M(C_UTF_16_BE))       ? C_UTF_16_BE
                : (di.rejected & M(C_UTF_16_LE_NOSIG)) ? C_UTF_16_BE_NOSIG
                                                      : C_UTF_16_LE_NOSIG;
      ids = {cat};
    }
  } else {
    di.found = M(coding_cat);
    ids = {-1};   // the coding itself
  }
  // EOL.
  int normal_eol = -1, be_eol = -1, le_eol = -1;
  if (nilp(eol_type_of_coding)) {   // vector: undecided EOL
    if (di.found & ~M_UTF_16) normal_eol = null_byte_found ? EOL_SEEN_LF : detect_eol(s.begin, bytes.size(), C_RAW_TEXT);
    if (di.found & (M(C_UTF_16_BE) | M(C_UTF_16_BE_NOSIG))) be_eol = detect_eol(s.begin, bytes.size(), C_UTF_16_BE);
    if (di.found & (M(C_UTF_16_LE) | M(C_UTF_16_LE_NOSIG))) le_eol = detect_eol(s.begin, bytes.size(), C_UTF_16_LE);
  } else {
    int e = eol_type_of_coding == Q<"unix"> ? EOL_SEEN_LF : eol_type_of_coding == Q<"dos"> ? EOL_SEEN_CRLF : EOL_SEEN_CR;
    normal_eol = be_eol = le_eol = e;
  }
  Value out = Qnil;
  for (size_t k = ids.size(); k-- > 0;) {
    int cat = ids[k];
    Value base = cat == -2 ? Q<"no-conversion"> : cat == -1 ? coding_name : env.cats[cat].name;
    int eol = (cat == C_UTF_16_BE || cat == C_UTF_16_BE_NOSIG)   ? be_eol
              : (cat == C_UTF_16_LE || cat == C_UTF_16_LE_NOSIG) ? le_eol
                                                                 : normal_eol;
    out = cons(eol_variant(base, eol), out);
  }
  if (highest) return consp(out) ? XCAR(out) : Qnil;
  return out;
}

}  // namespace el
