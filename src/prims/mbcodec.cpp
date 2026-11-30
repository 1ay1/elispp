// prims/mbcodec.cpp — multibyte coding systems: ISO-2022 (and the EUC and
// compound-text variants built on it), Shift-JIS, Big5, emacs-mule, and
// multi-dimension `charset' codings. A port of coding.c's
// decode_coding_iso_2022 / encode_coding_iso_2022, decode/encode_coding_sjis,
// _big5, _emacs_mule and _charset, without composition sequences.
//
// Decoders return the decoded chars and charset runs (coding.c
// ADD_CHARSET_DATA / produce_charset), which the caller turns into
// `charset' text properties.
#include "prims/mbcodec.hpp"
#include <cstring>
#include "core/chars.hpp"
#include "prims/charset.hpp"
#include "prims/defun.hpp"

namespace el {

namespace {

constexpr int ISO_CODE_SO = 0x0E, ISO_CODE_SI = 0x0F, ISO_CODE_SS2_7 = 0x19, ISO_CODE_ESC = 0x1B,
              ISO_CODE_SS2 = 0x8E, ISO_CODE_SS3 = 0x8F, ISO_CODE_CSI = 0x9B;

constexpr int64_t F_LONG_FORM = 0x0001, F_RESET_AT_EOL = 0x0002, F_RESET_AT_CNTL = 0x0004,
                  F_SEVEN_BITS = 0x0008, F_LOCKING_SHIFT = 0x0010, F_SINGLE_SHIFT = 0x0020,
                  F_DESIGNATION = 0x0040, F_REVISION = 0x0080, F_DIRECTION = 0x0100,
                  F_INIT_AT_BOL = 0x0200, F_DESIGNATE_AT_BOL = 0x0400, F_SAFE = 0x0800,
                  F_LATIN_EXTRA = 0x1000, F_USE_ROMAN = 0x8000, F_USE_OLDJIS = 0x10000,
                  F_LEVEL_4 = 0x20000;

int64_t raw_byte_char(unsigned b) { return b < 0x80 ? int64_t(b) : byte8_to_char(int(b)); }

struct RunBuilder {
  std::vector<int64_t>& out;
  std::vector<CharsetRun>& runs;
  bool close_on_ascii = false;   // emacs-mule: any charset change ends a run
  Charset* last = nullptr;       // null = ascii
  int64_t last_start = 0;
  // coding.c ADD_CHARSET_DATA: for iso-2022/sjis/big5/charset a run starts
  // at a char from a non-ASCII charset and extends over everything up to
  // the next char from a different non-ASCII charset; emacs-mule closes it
  // at any change.
  void push(int64_t c, Charset* cs) {
    if (cs && cs->name == Q<"ascii">) cs = nullptr;
    if ((cs || close_on_ascii) && cs != last) {
      if (last) runs.push_back({last_start, int64_t(out.size()), last->name});
      last = cs;
      last_start = int64_t(out.size());
    }
    out.push_back(c);
  }
  void plain(int64_t c) {
    if (close_on_ascii) push(c, nullptr);
    else out.push_back(c);
  }
  void finish() {
    if (last) runs.push_back({last_start, int64_t(out.size()), last->name});
    last = nullptr;
  }
};

Charset* charset_by_symbol(Value s) { return symbolp(s) && !nilp(s) ? find_charset(s) : nullptr; }
// coding.c charset_jisx0201_roman / _jisx0208_1978 / _jisx0208: the charsets
// with those ISO final chars.
Charset* jisx0201_roman() { return iso_charset_table[0][0]['J']; }
Charset* jisx0208_1978() { return iso_charset_table[1][0]['@']; }
Charset* jisx0208() { return iso_charset_table[1][0]['B']; }

bool charset_is_ascii(Charset* cs) { return cs && cs->name == Q<"ascii">; }

// Decode CODE in CS, honouring the charset list (coding.c CODING_DECODE_CHAR).
int64_t decode_in(Charset* cs, int64_t code) {
  Value v = decode_char(*cs, code);
  return fixnump(v) ? xfixnum(v) : -1;
}

// ------------------------------------------------------------ ISO-2022
struct IsoState {
  Charset* designation[4] = {nullptr, nullptr, nullptr, nullptr};
  bool invalid_designation[4] = {false, false, false, false};   // coding.c: -2
  int invocation[2] = {0, -1};
  bool single_shifting = false;
  bool bol = true;
};

void iso_init_state(IsoState& st, const MbCoding& c) {
  for (int i = 0; i < 4; ++i) st.designation[i] = c.initial[i];
  st.invocation[0] = 0;
  st.invocation[1] = (c.flags & F_SEVEN_BITS) ? -1 : 1;
  st.single_shifting = false;
  st.bol = true;
}

Charset* invoked(const IsoState& st, int plane) {
  int reg = st.invocation[plane];
  return reg < 0 ? nullptr : st.designation[reg];
}

}  // namespace

void decode_iso_2022(const MbCoding& c, std::string_view in, std::vector<int64_t>& out,
                     std::vector<CharsetRun>& runs) {
  IsoState st;
  iso_init_state(st, c);
  RunBuilder rb{out, runs};
  Charset* ascii = find_charset(Q<"ascii">);
  size_t i = 0, n = in.size();
  auto invalid = [&](size_t start) {
    // coding.c invalid_code: emit the first byte raw and reset to ASCII in G0.
    unsigned b = uint8_t(in[start]);
    rb.plain(raw_byte_char(b));
    i = start + 1;
    st.invocation[0] = 0;
    st.designation[0] = ascii;
  };
  while (i < n) {
    size_t start = i;
    unsigned c1 = uint8_t(in[i++]);
    Charset* charset = nullptr;
    unsigned b1 = c1;
    // Classify.
    if (c1 == 0x20 || c1 == 0x7F) {
      Charset* g0 = invoked(st, 0);
      if (!g0 || !g0->iso_chars_96) {
        rb.plain(int64_t(c1));
        if (c1 == '\n') st.bol = true;
        continue;
      }
      charset = g0;
    } else if (c1 >= 0x21 && c1 <= 0x7E) {
      Charset* g0 = invoked(st, 0);
      if (!g0 || charset_is_ascii(g0)) {
        rb.plain(int64_t(c1));
        continue;
      }
      charset = g0;
    } else if (c1 == 0xA0 || c1 == 0xFF) {
      Charset* g1 = invoked(st, 1);
      if (!g1 || !g1->iso_chars_96 || (c.flags & F_SEVEN_BITS)) {
        invalid(start);
        continue;
      }
      charset = g1;
    } else if (c1 >= 0xA1 && c1 <= 0xFE) {
      Charset* g1 = invoked(st, 1);
      if (!g1 || (c.flags & F_SEVEN_BITS)) {
        invalid(start);
        continue;
      }
      charset = g1;
    } else if (c1 == ISO_CODE_SO) {
      if (!(c.flags & F_LOCKING_SHIFT) || !st.designation[1]) {
        invalid(start);
        continue;
      }
      st.invocation[0] = 1;
      continue;
    } else if (c1 == ISO_CODE_SI) {
      if (!(c.flags & F_LOCKING_SHIFT)) {
        invalid(start);
        continue;
      }
      st.invocation[0] = 0;
      continue;
    } else if (c1 == ISO_CODE_SS2 || c1 == ISO_CODE_SS3) {
      if ((c.flags & F_SEVEN_BITS) || !(c.flags & F_SINGLE_SHIFT)) {
        // A C1 control in a 7-bit coding: a raw byte.
        invalid(start);
        continue;
      }
      int reg = c1 == ISO_CODE_SS2 ? 2 : 3;
      if (!st.designation[reg]) {
        invalid(start);
        continue;
      }
      charset = st.designation[reg];
      if (i >= n) { invalid(start); continue; }
      b1 = uint8_t(in[i++]);
      if (b1 < 0x20 || (b1 >= 0x80 && b1 < 0xA0) ||
          ((c.flags & F_LEVEL_4) ? false : b1 < 0x80)) {
        invalid(start);
        continue;
      }
    } else if (c1 == ISO_CODE_ESC) {
      if (i >= n) { invalid(start); continue; }
      unsigned e1 = uint8_t(in[i++]);
      // ESC & @ (revision): skip it and the ESC that must follow.
      while (e1 == '&') {
        if (i + 1 >= n || uint8_t(in[i]) < '@' || uint8_t(in[i]) > '~' || uint8_t(in[i + 1]) != ISO_CODE_ESC) {
          e1 = 0;
          break;
        }
        i += 2;
        if (i >= n) { e1 = 0; break; }
        e1 = uint8_t(in[i++]);
      }
      if (e1 == 0) { invalid(start); continue; }
      // coding.c DECODE_DESIGNATION; returns false (invalid code) when the
      // charset is unknown or unsafe, marking the register as -2.
      auto designate = [&](int reg, int dim, bool chars96, unsigned final) -> bool {
        Charset* cs = final >= '0' && final < 128 ? iso_charset_table[dim - 1][chars96][final] : nullptr;
        if (cs && !c.any_iso_charset) {
          bool ok = false;
          for (Charset* x : c.charsets) if (x == cs) { ok = true; break; }
          if (!ok) cs = nullptr;
        }
        if (!cs) {
          st.designation[reg] = nullptr;
          st.invalid_designation[reg] = true;
          return false;
        }
        bool prev_invalid = st.invalid_designation[reg];
        if (cs == jisx0201_roman() && (c.flags & F_USE_ROMAN)) cs = find_charset(Q<"ascii">);
        else if (cs == jisx0208_1978() && (c.flags & F_USE_OLDJIS)) cs = jisx0208();
        st.designation[reg] = cs;
        st.invalid_designation[reg] = false;
        // An ASCII designation after an invalid one keeps the sequence.
        if (prev_invalid && cs->name == Q<"ascii">) return false;
        return true;
      };
      bool is_designation = e1 == '$' || (e1 >= '(' && e1 <= '/');
      if (is_designation && !(c.flags & F_DESIGNATION)) { invalid(start); continue; }
      if (e1 >= '(' && e1 <= '+') {
        if (i >= n || !designate(int(e1 - '('), 1, false, uint8_t(in[i]))) { invalid(start); continue; }
        ++i;
        continue;
      }
      if (e1 >= ',' && e1 <= '/') {
        if (i >= n || !designate(int(e1 - ','), 1, true, uint8_t(in[i]))) { invalid(start); continue; }
        ++i;
        continue;
      }
      if (e1 == '$') {
        if (i >= n) { invalid(start); continue; }
        unsigned e2 = uint8_t(in[i++]);
        bool ok;
        if (e2 >= '@' && e2 <= 'B') ok = designate(0, 2, false, e2);
        else if (e2 >= '(' && e2 <= '+') ok = i < n && designate(int(e2 - '('), 2, false, uint8_t(in[i++]));
        else if (e2 >= ',' && e2 <= '/') ok = i < n && designate(int(e2 - ','), 2, true, uint8_t(in[i++]));
        else ok = false;
        if (!ok) invalid(start);
        continue;
      }
      if (e1 == 'n' || e1 == 'o') {
        int reg = e1 == 'n' ? 2 : 3;
        if (!(c.flags & F_LOCKING_SHIFT) || !st.designation[reg]) { invalid(start); continue; }
        st.invocation[0] = reg;
        continue;
      }
      if (e1 == 'N' || e1 == 'O') {
        int reg = e1 == 'N' ? 2 : 3;
        if (!(c.flags & F_SINGLE_SHIFT) || !st.designation[reg]) { invalid(start); continue; }
        charset = st.designation[reg];
        if (i >= n) { invalid(start); continue; }
        b1 = uint8_t(in[i++]);
        if (b1 < 0x20 || (b1 >= 0x80 && b1 < 0xA0)) { invalid(start); continue; }
      } else {
        invalid(start);
        continue;
      }
    } else if (c1 == ISO_CODE_CSI || c1 == ISO_CODE_SS2_7 || c1 < 0x20 || (c1 >= 0x80 && c1 < 0xA0)) {
      // Control characters.
      if (c1 >= 0x80) {
        if (c.flags & F_SEVEN_BITS) { invalid(start); continue; }
        rb.plain(raw_byte_char(c1));
        continue;
      }
      rb.plain(int64_t(c1));
      continue;
    } else {
      invalid(start);
      continue;
    }
    // Here CHARSET is set and B1 is the first position code.
    if (!charset) { invalid(start); continue; }
    int64_t code = b1 & 0x7F;
    if (charset->dimension > 1) {
      if (i >= n) { invalid(start); continue; }
      unsigned b2 = uint8_t(in[i++]);
      if (b2 < 0x20 || (b2 >= 0x80 && b2 < 0xA0) || ((b1 & 0x80) != (b2 & 0x80))) { invalid(start); continue; }
      code = (code << 8) | (b2 & 0x7F);
      if (charset->dimension > 2) {
        if (i >= n) { invalid(start); continue; }
        unsigned b3 = uint8_t(in[i++]);
        if (b3 < 0x20 || (b3 >= 0x80 && b3 < 0xA0) || ((b1 & 0x80) != (b3 & 0x80))) { invalid(start); continue; }
        code = (code << 8) | (b3 & 0x7F);
      }
    }
    int64_t ch = decode_in(charset, code);
    if (ch < 0) {
      // coding.c: undecodable bytes come out as raw bytes.
      for (size_t k = start; k < i; ++k) rb.plain(raw_byte_char(uint8_t(in[k])));
      continue;
    }
    if (charset_is_ascii(charset) || ch < 0x80) rb.push(ch, charset);
    else rb.push(ch, charset);
  }
  rb.finish();
}

namespace {

// coding.c ENCODE_DESIGNATION.
void emit_designation(std::string& o, IsoState& st, const MbCoding& c, Charset* cs, int reg) {
  static const char inter94[] = "()*+", inter96[] = ",-./";
  if ((c.flags & F_REVISION) && cs->iso_revision >= 0) {
    o.push_back(char(ISO_CODE_ESC));
    o.push_back('&');
    o.push_back(char('@' + cs->iso_revision));
  }
  o.push_back(char(ISO_CODE_ESC));
  if (cs->dimension == 1) {
    o.push_back(cs->iso_chars_96 ? inter96[reg] : inter94[reg]);
  } else {
    o.push_back('$');
    if (!cs->iso_chars_96) {
      if ((c.flags & F_LONG_FORM) || reg != 0 || cs->iso_final < '@' || cs->iso_final > 'B') o.push_back(inter94[reg]);
    } else {
      o.push_back(inter96[reg]);
    }
  }
  o.push_back(char(cs->iso_final));
  st.designation[reg] = cs;
}

// coding.c encode_invocation_designation: make CS invoked to some plane;
// returns that plane (0 or 1), or 2 for a single shift.
int ensure_invoked(std::string& o, IsoState& st, const MbCoding& c, Charset* cs) {
  int reg = -1;
  for (int r = 0; r < 4; ++r)
    if (st.designation[r] == cs) { reg = r; break; }
  if (reg < 0) {
    reg = c.request_reg(cs);
    if (reg < 0) reg = 0;
    emit_designation(o, st, c, cs, reg);
  }
  if (st.invocation[0] == reg) return 0;
  if (st.invocation[1] == reg) return 1;
  switch (reg) {
    case 0:
      o.push_back(char(ISO_CODE_SI));
      st.invocation[0] = 0;
      return 0;
    case 1:
      o.push_back(char(ISO_CODE_SO));
      st.invocation[0] = 1;
      return 0;
    case 2:
    case 3:
      if (c.flags & F_SINGLE_SHIFT) {
        if (c.flags & F_SEVEN_BITS) {
          o.push_back(char(ISO_CODE_ESC));
          o.push_back(reg == 2 ? 'N' : 'O');
        } else {
          o.push_back(char(reg == 2 ? ISO_CODE_SS2 : ISO_CODE_SS3));
        }
        return 2;
      }
      o.push_back(char(ISO_CODE_ESC));
      o.push_back(reg == 2 ? 'n' : 'o');
      st.invocation[0] = reg;
      return 0;
  }
  return 0;
}

// coding.c ENCODE_RESET_PLANE_AND_REGISTER.
void reset_plane_and_register(std::string& o, IsoState& st, const MbCoding& c) {
  if (st.invocation[0] != 0) {
    o.push_back(char(ISO_CODE_SI));
    st.invocation[0] = 0;
  }
  for (int r = 0; r < 4; ++r)
    if (c.initial[r] && st.designation[r] != c.initial[r]) emit_designation(o, st, c, c.initial[r], r);
}

}  // namespace

void encode_iso_2022(const MbCoding& c, const std::vector<int64_t>& chars, std::string& o, int eol,
                     const std::vector<Charset*>& preferred) {
  IsoState st;
  iso_init_state(st, c);
  Charset* ascii = find_charset(Q<"ascii">);
  bool ascii_compatible = c.ascii_compatible && !(c.flags & (F_DESIGNATION | F_LOCKING_SHIFT));
  size_t n = chars.size();
  for (size_t k = 0; k < n; ++k) {
    int64_t ch = chars[k];
    if (c.flags & F_DESIGNATE_AT_BOL && st.bol) {
      // coding.c encode_designation_at_bol: designate, for this line, the
      // charsets that will be used in registers other than the current.
      Charset* done[4] = {nullptr, nullptr, nullptr, nullptr};
      for (size_t j = k; j < n && chars[j] != '\n'; ++j) {
        if (chars[j] < 0x80) continue;
        Charset* cs = c.char_charset(chars[j], nullptr);
        if (!cs) continue;
        int reg = c.request_reg(cs);
        if (reg < 0) reg = 0;
        if (!done[reg] && st.designation[reg] != cs) {
          emit_designation(o, st, c, cs, reg);
          done[reg] = cs;
        } else if (!done[reg]) {
          done[reg] = cs;
        }
      }
      st.bol = false;
    }
    if (ch < 0x20 || ch == 0x7F) {
      if (ch == '\n' || (ch == '\r' && eol == 2)) {
        if (c.flags & F_RESET_AT_EOL) reset_plane_and_register(o, st, c);
        if (c.flags & F_INIT_AT_BOL)
          for (int r = 0; r < 4; ++r) st.designation[r] = c.initial[r];
        st.bol = (c.flags & F_DESIGNATE_AT_BOL) != 0;
      } else if (c.flags & F_RESET_AT_CNTL) {
        reset_plane_and_register(o, st, c);
      }
      if (ch == '\n' && eol == 1) o.push_back('\r');
      if (ch == '\n' && eol == 2) { o.push_back('\r'); continue; }
      o.push_back(char(ch));
      continue;
    }
    if (ch < 0x80) {
      if (ascii_compatible) {
        o.push_back(char(ch));
        continue;
      }
      // coding.c ENCODE_ISO_CHARACTER_DIMENSION1: with use-roman, ASCII is
      // written in JIS X 0201 Roman.
      Charset* acs = (c.flags & F_USE_ROMAN) && jisx0201_roman() ? jisx0201_roman() : ascii;
      int plane = ensure_invoked(o, st, c, acs);
      o.push_back(char(plane == 1 ? ch | 0x80 : ch));
      continue;
    }
    if (char_byte8_p(ch)) {
      o.push_back(char(char_to_byte8(ch)));
      continue;
    }
    int64_t code = 0;
    Charset* cs = nullptr;
    if (!preferred.empty() && preferred[k]) {
      Value v = encode_char(*preferred[k], ch);
      if (fixnump(v)) {
        cs = preferred[k];
        code = xfixnum(v);
      }
    }
    if (!cs) cs = c.char_charset(ch, &code);
    // coding.c ENCODE_ISO_CHARACTER_DIMENSION2: with use-oldjis, JIS X 0208
    // is designated as JIS X 0208-1978.
    if (cs && cs == jisx0208() && (c.flags & F_USE_OLDJIS) && jisx0208_1978()) cs = jisx0208_1978();
    if (!cs) {
      // coding.c: the default char (a space) for unencodable chars, encoded
      // like any ASCII char.
      if (ascii_compatible) {
        o.push_back(' ');
      } else {
        Charset* acs = (c.flags & F_USE_ROMAN) && jisx0201_roman() ? jisx0201_roman() : ascii;
        int plane = ensure_invoked(o, st, c, acs);
        o.push_back(char(plane == 1 ? ' ' | 0x80 : ' '));
      }
      continue;
    }
    int plane = ensure_invoked(o, st, c, cs);
    bool high = plane == 1 || (plane == 2 && !(c.flags & F_SEVEN_BITS));
    for (int64_t d = cs->dimension - 1; d >= 0; --d) {
      unsigned b = unsigned((code >> (8 * d)) & 0x7F);
      o.push_back(char(high ? b | 0x80 : b));
    }
  }
  // coding.c: at the end of the last block, reset if RESET_AT_EOL.
  if (c.flags & F_RESET_AT_EOL) reset_plane_and_register(o, st, c);
}

// ------------------------------------------------------------ Shift-JIS
// charset list: (ROMAN KANA KANJI [KANJI2]).
void decode_sjis(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs) {
  RunBuilder rb{out, runs};
  Charset* roman = c.charsets.size() > 0 ? c.charsets[0] : nullptr;
  Charset* kana = c.charsets.size() > 1 ? c.charsets[1] : nullptr;
  Charset* kanji = c.charsets.size() > 2 ? c.charsets[2] : nullptr;
  Charset* kanji2 = c.charsets.size() > 3 ? c.charsets[3] : nullptr;
  size_t i = 0, n = in.size();
  while (i < n) {
    size_t start = i;
    unsigned b = uint8_t(in[i++]);
    int64_t ch = -1;
    Charset* cs = nullptr;
    if (b < 0x80) {
      cs = roman;
      ch = cs ? decode_in(cs, b) : int64_t(b);
      if (ch < 0x80) { rb.plain(ch < 0 ? int64_t(b) : ch); continue; }
    } else if (b == 0x80 || b == 0xA0) {
      rb.plain(raw_byte_char(b));
      continue;
    } else if (b >= 0xA1 && b <= 0xDF) {
      cs = kana;
      ch = cs ? decode_in(cs, b & 0x7F) : -1;
    } else if (b <= 0xEF || (b <= 0xFC && kanji2)) {
      if (i >= n) { rb.plain(raw_byte_char(b)); continue; }
      unsigned b2 = uint8_t(in[i++]);
      if (b2 < 0x40 || b2 == 0x7F || b2 > 0xFC) { i = start + 1; rb.plain(raw_byte_char(b)); continue; }
      // coding.c SJIS_TO_JIS / SJIS_TO_JIS2.
      if (b < 0xF0 || !kanji2) {
        unsigned s1 = b, s2 = b2;
        unsigned j1, j2;
        if (s2 >= 0x9F) { j1 = s1 * 2 - (s1 >= 0xE0 ? 0x160 : 0xE0); j2 = s2 - 0x7E; }
        else { j1 = s1 * 2 - (s1 >= 0xE0 ? 0x161 : 0xE1); j2 = s2 - (s2 >= 0x7F ? 0x20 : 0x1F); }
        cs = kanji;
        ch = cs ? decode_in(cs, int64_t(j1 << 8 | j2)) : -1;
      } else {
        unsigned s1 = b, s2 = b2, j1, j2;
        if (s2 >= 0x9F) {
          j1 = s1 == 0xF0 ? 0x28 : s1 == 0xF1 ? 0x24 : s1 == 0xF2 ? 0x2C : s1 == 0xF3 ? 0x2E
               : s1 == 0xF4 ? 0x6E : s1 * 2 - 0x17B;
          j2 = s2 - 0x7E;
        } else {
          j1 = s1 == 0xF0 ? 0x21 : s1 == 0xF1 ? 0x23 : s1 == 0xF2 ? 0x25 : s1 == 0xF3 ? 0x2D
               : s1 == 0xF4 ? 0x2F : s1 * 2 - 0x17C;
          j2 = s2 - (s2 >= 0x7F ? 0x20 : 0x1F);
        }
        cs = kanji2;
        ch = decode_in(cs, int64_t(j1 << 8 | j2));
      }
    } else {
      rb.plain(raw_byte_char(b));
      continue;
    }
    if (ch < 0) {
      for (size_t k = start; k < i; ++k) rb.plain(raw_byte_char(uint8_t(in[k])));
      continue;
    }
    rb.push(ch, cs);
  }
  rb.finish();
}

void encode_sjis(const MbCoding& c, const std::vector<int64_t>& chars, std::string& o) {
  Charset* kanji2 = c.charsets.size() > 3 ? c.charsets[3] : nullptr;
  for (int64_t ch : chars) {
    if (ch < 0x80) { o.push_back(char(ch)); continue; }
    if (char_byte8_p(ch)) { o.push_back(char(char_to_byte8(ch))); continue; }
    int64_t code = 0;
    Charset* cs = c.char_charset(ch, &code);
    if (!cs) { o.push_back(' '); continue; }
    if (cs == (c.charsets.size() > 0 ? c.charsets[0] : nullptr)) { o.push_back(char(code)); continue; }
    if (cs->dimension == 1) { o.push_back(char(code | 0x80)); continue; }
    unsigned j1 = unsigned(code >> 8) & 0x7F, j2 = unsigned(code) & 0x7F;
    unsigned s1, s2;
    if (cs == kanji2) {
      // coding.c JIS_TO_SJIS2.
      if (j1 >= 0x21 && j1 <= 0x2F && j1 != 0x22 && j1 != 0x26 && j1 != 0x27 && (j1 < 0x29 || j1 > 0x2B)) {
        s1 = j1 == 0x21 || j1 == 0x28 ? 0xF0 : j1 == 0x23 || j1 == 0x24 ? 0xF1 : j1 == 0x25 || j1 == 0x2C ? 0xF2
             : j1 == 0x2D || j1 == 0x2E ? 0xF3 : 0xF4;
      } else {
        s1 = (j1 + 0x17D) / 2;
      }
    } else {
      s1 = ((j1 - 0x21) >> 1) + (j1 < 0x5F ? 0x81 : 0xC1);
    }
    if (j1 & 1) s2 = j2 + (j2 >= 0x60 ? 0x20 : 0x1F);
    else s2 = j2 + 0x7E;
    o.push_back(char(s1));
    o.push_back(char(s2));
  }
}

// ------------------------------------------------------------ Big5
void decode_big5(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs) {
  RunBuilder rb{out, runs};
  Charset* big5 = c.charsets.size() > 1 ? c.charsets[1] : nullptr;
  size_t i = 0, n = in.size();
  while (i < n) {
    size_t start = i;
    unsigned b = uint8_t(in[i++]);
    if (b < 0x80) { rb.plain(int64_t(b)); continue; }
    if (b < 0xA1 || b > 0xFE || i >= n || !big5) { rb.plain(raw_byte_char(b)); continue; }
    unsigned b2 = uint8_t(in[i++]);
    if (b2 < 0x40 || (b2 > 0x7E && b2 < 0xA1) || b2 > 0xFE) { i = start + 1; rb.plain(raw_byte_char(b)); continue; }
    int64_t ch = decode_in(big5, int64_t(b << 8 | b2));
    if (ch < 0) {
      for (size_t k = start; k < i; ++k) rb.plain(raw_byte_char(uint8_t(in[k])));
      continue;
    }
    rb.push(ch, big5);
  }
  rb.finish();
}

void encode_big5(const MbCoding& c, const std::vector<int64_t>& chars, std::string& o) {
  for (int64_t ch : chars) {
    if (ch < 0x80) { o.push_back(char(ch)); continue; }
    if (char_byte8_p(ch)) { o.push_back(char(char_to_byte8(ch))); continue; }
    int64_t code = 0;
    Charset* cs = c.char_charset(ch, &code);
    if (!cs) { o.push_back(' '); continue; }
    if (cs->dimension == 1) { o.push_back(char(code)); continue; }
    o.push_back(char(code >> 8));
    o.push_back(char(code & 0xFF));
  }
}

// ------------------------------------------------------------ charset (multi-dim)
void decode_charset_mb(const MbCoding& c, std::string_view in, std::vector<int64_t>& out,
                       std::vector<CharsetRun>& runs) {
  // coding.c decode_coding_charset with the charset_valids table: for each
  // first byte, the charsets (smaller dimensions first) whose code space
  // starts with it.
  RunBuilder rb{out, runs};
  size_t i = 0, n = in.size();
  while (i < n) {
    size_t start = i;
    unsigned b = uint8_t(in[i]);
    bool done = false;
    for (Charset* cs : c.valids[b]) {
      if (start + size_t(cs->dimension) > n) continue;
      int64_t code = 0;
      for (int64_t d = 0; d < cs->dimension; ++d) code = (code << 8) | uint8_t(in[start + size_t(d)]);
      if (!cs->in_code_space(code)) continue;
      int64_t ch = decode_in(cs, code);
      if (ch < 0) continue;
      i = start + size_t(cs->dimension);
      rb.push(ch, cs);
      done = true;
      break;
    }
    if (!done) {
      rb.plain(raw_byte_char(b));
      i = start + 1;
    }
  }
  rb.finish();
}

void encode_charset_mb(const MbCoding& c, const std::vector<int64_t>& chars, std::string& o) {
  for (int64_t ch : chars) {
    if (char_byte8_p(ch)) { o.push_back(char(char_to_byte8(ch))); continue; }
    int64_t code = 0;
    Charset* cs = c.char_charset(ch, &code);
    if (!cs) { o.push_back(' '); continue; }
    for (int64_t d = cs->dimension - 1; d >= 0; --d) o.push_back(char((code >> (8 * d)) & 0xFF));
  }
}

// ------------------------------------------------------------ emacs-mule
// coding.c emacs_mule_char: leading code (the charset's emacs-mule id) then
// position codes with the high bit set; ids 0xA0..0xFF are private and use
// an extra leading byte (0x9A/0x9B for dimension 1/2 private, 0x9C/0x9D).
void decode_emacs_mule(const MbCoding& c, std::string_view in, std::vector<int64_t>& out,
                       std::vector<CharsetRun>& runs) {
  RunBuilder rb{out, runs, true};
  size_t i = 0, n = in.size();
  while (i < n) {
    size_t start = i;
    unsigned b = uint8_t(in[i++]);
    if (b < 0x80) { rb.plain(int64_t(b)); continue; }
    if (b == 0x80) { rb.plain(raw_byte_char(b)); continue; }   // composition: unsupported
    unsigned id = b;
    if (b == 0x9A || b == 0x9B || b == 0x9C || b == 0x9D) {
      if (i >= n) { rb.plain(raw_byte_char(b)); continue; }
      id = uint8_t(in[i++]);
    }
    Charset* cs = id < 256 ? emacs_mule_charset[id] : nullptr;
    int64_t dim = cs ? cs->dimension : 0;
    bool ok = cs && i + size_t(dim) <= n;
    int64_t code = 0;
    for (int64_t d = 0; ok && d < dim; ++d) {
      unsigned p = uint8_t(in[i + size_t(d)]);
      if (p < 0xA0) ok = false;
      code = (code << 8) | (p & 0x7F);
    }
    int64_t ch = ok ? decode_in(cs, code) : -1;
    if (ch < 0) {
      i = start + 1;
      rb.plain(raw_byte_char(b));
      continue;
    }
    i += size_t(dim);
    rb.push(ch, cs);
  }
  rb.finish();
}

void encode_emacs_mule(const MbCoding& c, const std::vector<int64_t>& chars, std::string& o,
                       const std::vector<Charset*>& preferred) {
  for (size_t k = 0; k < chars.size(); ++k) {
    int64_t ch = chars[k];
    if (ch < 0x80) { o.push_back(char(ch)); continue; }
    if (char_byte8_p(ch)) { o.push_back(char(char_to_byte8(ch))); continue; }
    int64_t code = 0;
    Charset* cs = nullptr;
    if (k < preferred.size() && preferred[k]) {
      Value v = encode_char(*preferred[k], ch);
      if (fixnump(v)) {
        cs = preferred[k];
        code = xfixnum(v);
      }
    }
    if (!cs) cs = c.char_charset(ch, &code);
    if (!cs || cs->emacs_mule_id < 0) { o.push_back(' '); continue; }
    int64_t id = cs->emacs_mule_id;
    if (id >= 0xA0) {
      // Private charsets: 0x9A..0x9D prefix by dimension (coding.c).
      o.push_back(char(cs->dimension == 1 ? (id < 0xF0 ? 0x9A : 0x9B) : (id < 0xF5 ? 0x9C : 0x9D)));
    }
    o.push_back(char(id));
    for (int64_t d = cs->dimension - 1; d >= 0; --d) o.push_back(char(((code >> (8 * d)) & 0x7F) | 0x80));
  }
}

// ------------------------------------------------------------ MbCoding
Charset* MbCoding::char_charset(int64_t ch, int64_t* code) const {
  // coding.c CODING_CHAR_CHARSET: the first charset of the coding's list (in
  // the charset priority order for iso-2022 / emacs-mule) that encodes CH.
  for (Charset* cs : ordered) {
    Value v = encode_char(*cs, ch);
    if (fixnump(v)) {
      if (code) *code = xfixnum(v);
      return cs;
    }
  }
  return nullptr;
}

int MbCoding::request_reg(Charset* cs) const {
  // coding.c CODING_ISO_REQUEST reads safe_charsets. define-coding-system-
  // internal fills it with 0 for every charset of the coding's list, and
  // setup_iso_safe_charsets returns early when it is already set, so the
  // :designation requests only take effect for full-support codings
  // (whose safe_charsets is recomputed from the requests and usage).
  if (!any_iso_charset) {
    for (Charset* x : charsets)
      if (x == cs) return 0;
    return -1;
  }
  for (auto& [x, r] : requests)
    if (x == cs) return r;
  int r = cs->iso_chars_96 ? reg96 : reg94;
  return r < 4 ? r : -1;
}

}  // namespace el
