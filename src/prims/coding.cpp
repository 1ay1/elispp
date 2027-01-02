// prims/coding.cpp — charsets, coding systems, encode/decode, hashing, base64.
//
// The registries mirror Emacs's C structures, populated by mule-conf.el
// through define-charset-internal / define-coding-system-internal, so all
// introspection matches GNU Emacs. Conversion is implemented for the coding
// types that carry real text: utf-8, utf-16, iso-8859-1 charsets,
// raw-text/no-conversion and undecided, with unix/dos/mac EOL handling.
#include <nettle/md5.h>
#include <nettle/sha1.h>
#include <nettle/sha2.h>
#include <nettle/sha3.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include "core/chars.hpp"
#include "core/parallel.hpp"
#include "prims/mbcodec.hpp"
#include "prims/detect.hpp"
#include "editor/buffer.hpp"
#include "editor/textprop.hpp"
#include "prims/charset.hpp"
#include "dump/dump.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

void mark_coding_roots(Tracer& t);
Value symbol_name_string(Value sym);
Value nconc_append(Value list, Value x);

// ------------------------------------------------------------ coding systems
enum class CodingType : uint8_t { Utf8, Utf16, Charset, RawText, Undecided, Iso2022, Sjis, Big5, EmacsMule, Ccl, Other };
// libs/ccl.cpp: coding.c decode_coding_ccl / encode_coding_ccl.
bool ccl_decode(Value prog, const std::vector<int64_t>& src, Value charset_list, std::vector<int64_t>& out);
bool ccl_encode(Value prog, const std::vector<int64_t>& src, Value charset_list, std::string& out);
enum Eol : int8_t { EOL_UNIX = 0, EOL_DOS = 1, EOL_MAC = 2, EOL_DETECT = -1 };

struct Coding {
  Value name, base, plist, aliases;   // aliases: list
  Value spec_type;                    // coding-type symbol
  CodingType type;
  int8_t eol;
  bool bom = false, big_endian = true;
  Value charset_list = Qnil;          // charset-type codings: charsets tried in order
  // iso-2022 (coding.c coding_arg_iso2022_*): initial designations (charset
  // symbols or nil per register), designation requests ((CHARSET . REG)...)
  // and flags; shift-jis/big5/emacs-mule use charset_list too.
  Value iso_initial = Qnil, iso_request = Qnil, iso_usage = Qnil;
  int64_t iso_flags = 0;
  Value bom_auto = Qnil;              // utf-8 :bom (WITH-SIGNATURE . WITHOUT): detect
  Value subsidiaries = Qnil;          // [unix dos mac] or nil
  Value ccl_decoder = Qnil, ccl_encoder = Qnil;   // ccl: programs (symbol or code)
  bool for_unibyte = false;           // :for-unibyte (CODING_FOR_UNIBYTE)
};
static std::vector<Coding> codings;
static std::unordered_map<uint64_t, size_t> coding_index;
static Value coding_priority = Qnil;

// coding.c coding categories: each category is bound to a coding system
// (the first one defined in it, then whatever set-coding-system-priority
// assigns), and coding_priorities orders the categories.
static const char* const kCategoryNames[] = {
    "coding-category-iso-7",         "coding-category-iso-7-tight",    "coding-category-iso-8-1",
    "coding-category-iso-8-2",       "coding-category-iso-7-else",     "coding-category-iso-8-else",
    "coding-category-utf-8-auto",    "coding-category-utf-8",          "coding-category-utf-8-sig",
    "coding-category-utf-16-auto",   "coding-category-utf-16-be",      "coding-category-utf-16-le",
    "coding-category-utf-16-be-nosig", "coding-category-utf-16-le-nosig", "coding-category-charset",
    "coding-category-sjis",          "coding-category-big5",           "coding-category-ccl",
    "coding-category-emacs-mule",    "coding-category-raw-text",       "coding-category-undecided"};
constexpr int kNumCategories = 21;
static Value category_coding[kNumCategories];   // base name or nil
static int coding_priorities[kNumCategories] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10,
                                                11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
static int category_index(Value cat) {
  if (!symbolp(cat)) return -1;
  std::string_view n = symbol_name(cat);
  for (int i = 0; i < kNumCategories; ++i)
    if (n == kCategoryNames[i]) return i;
  return -1;
}
static void update_category_list() {
  Value l = Qnil;
  for (int i = kNumCategories; i-- > 0;) l = cons(intern(kCategoryNames[coding_priorities[i]]), l);
  set_default(Q<"coding-category-list">, l);
}

static Coding* find_coding(Value sym) {
  if (nilp(sym)) sym = Q<"no-conversion">;
  if (!symbolp(sym)) return nullptr;
  auto it = coding_index.find(sym.bits);
  return it == coding_index.end() ? nullptr : &codings[it->second];
}
static Value detect_with(std::string_view bytes, size_t nchars, bool highest, bool* found = nullptr);

static Coding& check_coding(Value sym) {
  Coding* c = find_coding(sym);
  if (!c) xsignal1(Q<"coding-system-error">, sym);
  return *c;
}

static void register_coding_name(Value name, size_t idx) {
  coding_index[name.bits] = idx;
  set_default(Q<"coding-system-list">, cons(name, default_value(Q<"coding-system-list">)));
  Value alist = default_value(Q<"coding-system-alist">);
  set_default(Q<"coding-system-alist">, cons(list1(symbol_name_string(name)), alist));
}

Value symbol_name_string(Value sym) { return xsymbol(sym)->name; }

static CodingType type_of(Value t) {
  if (t == Q<"utf-8">) return CodingType::Utf8;
  if (t == Q<"utf-16">) return CodingType::Utf16;
  if (t == Q<"charset">) return CodingType::Charset;
  if (t == Q<"raw-text">) return CodingType::RawText;
  if (t == Q<"undecided">) return CodingType::Undecided;
  if (t == Q<"iso-2022">) return CodingType::Iso2022;
  if (t == Q<"shift-jis">) return CodingType::Sjis;
  if (t == Q<"big5">) return CodingType::Big5;
  if (t == Q<"emacs-mule">) return CodingType::EmacsMule;
  if (t == Q<"ccl">) return CodingType::Ccl;
  return CodingType::Other;
}

// args: coding_arg_name .. coding_arg_eol_type (13) + type-specific.
static void define_coding(Rest a) {
  if (a.n < 13) xsignal2(Qwrong_number_of_arguments, Q<"define-coding-system-internal">, make_fixnum(a.n));
  Value name = a[0];
  check_symbol(name);
  Coding c;
  c.name = c.base = name;
  c.spec_type = a[2];
  c.type = type_of(a[2]);
  c.plist = a[11];
  c.for_unibyte = !nilp(a[10]);   // coding_arg_for_unibyte
  {
    // coding.c: the plist is prefixed with :ascii-compatible-p and :category.
    Value t = a[2];
    std::string_view tn = symbolp(t) ? symbol_name(t) : std::string_view();
    const char* cat = "coding-category-charset";
    auto arg = [&](int64_t i) { return i < a.n ? a[i] : Qnil; };
    if (tn == "utf-8") {
      Value bom = arg(13);
      cat = consp(bom) ? "coding-category-utf-8-auto" : nilp(bom) ? "coding-category-utf-8" : "coding-category-utf-8-sig";
    } else if (tn == "utf-16") {
      Value bom = arg(13), endian = arg(14);
      bool big = !(endian == Q<"little">);
      cat = consp(bom) ? "coding-category-utf-16-auto"
            : nilp(bom) ? (big ? "coding-category-utf-16-be-nosig" : "coding-category-utf-16-le-nosig")
                        : (big ? "coding-category-utf-16-be" : "coding-category-utf-16-le");
    } else if (tn == "ccl") cat = "coding-category-ccl";
    else if (tn == "emacs-mule") cat = "coding-category-emacs-mule";
    else if (tn == "shift-jis") cat = "coding-category-sjis";
    else if (tn == "big5") cat = "coding-category-big5";
    else if (tn == "raw-text") cat = "coding-category-raw-text";
    else if (tn == "undecided") cat = "coding-category-undecided";
    else if (tn == "iso-2022") {
      // coding.c: flags decide 7-bit vs 8-bit and tight/else variants.
      Value flags = arg(16);
      int64_t f = fixnump(flags) ? xfixnum(flags) : 0;
      bool seven = f & 0x8, locking = f & 0x10, single = f & 0x20;
      Value initial = arg(13);
      if (seven) cat = (locking || single) ? "coding-category-iso-7-else"
                       : (a[3] == Q<"iso-2022"> ? "coding-category-iso-7" : "coding-category-iso-7-tight");
      else {
        int64_t id1 = -1;
        Value g1 = vectorp(initial) && xvector(initial)->size > 1 ? xvector(initial)->items()[1] : Qnil;
        Charset* cs1 = symbolp(g1) && !nilp(g1) ? find_charset(g1) : nullptr;
        if (cs1) id1 = 1;
        cat = (locking || a[3] == Q<"iso-2022"> || id1 < 0) ? "coding-category-iso-8-else"
              : (cs1->dimension == 1 ? "coding-category-iso-8-1" : "coding-category-iso-8-2");
      }
    }
    // :ascii-compatible-p is the argument, upgraded from the charsets
    // (charset/shift-jis/big5: any ascii-compatible charset; iso-2022: G0;
    // emacs-mule, utf-8: always) and downgraded for non-8-bit iso-2022.
    Value ascii = a[4];
    auto charset_ascii = [](Value name) {
      Charset* cs = symbolp(name) ? find_charset(name) : nullptr;
      return cs && cs->ascii_compatible;
    };
    Value clist = a[3];
    if (tn == "charset") {
      for (Value l = clist; consp(l); l = XCDR(l)) if (charset_ascii(XCAR(l))) ascii = Qt;
    } else if (tn == "shift-jis" || tn == "big5") {
      if (consp(clist) && charset_ascii(XCAR(clist))) ascii = Qt;
    } else if (tn == "emacs-mule") {
      ascii = Qt;
    } else if (tn == "utf-8") {
      if (nilp(arg(13))) ascii = Qt;
    } else if (tn == "raw-text") {
      ascii = Qt;
    } else if (tn == "iso-2022") {
      Value initial = arg(13);
      if (vectorp(initial) && xvector(initial)->size > 0 && charset_ascii(xvector(initial)->items()[0])) ascii = Qt;
      if (std::string_view(cat) != "coding-category-iso-8-1" && std::string_view(cat) != "coding-category-iso-8-2")
        ascii = Qnil;
    }
    c.plist = cons(Q<":ascii-compatible-p">, cons(ascii, cons(Q<":category">, cons(intern(cat), c.plist))));
  }
  c.aliases = list1(name);
  Value eol = a[12];
  c.eol = fixnump(eol) ? int8_t(xfixnum(eol))
          : eol == Q<"unix"> ? EOL_UNIX
          : eol == Q<"dos"> ? EOL_DOS
          : eol == Q<"mac"> ? EOL_MAC
                             : EOL_DETECT;
  if (c.type == CodingType::Utf8 && a.n > 13) {
    c.bom = !nilp(a[13]);
    if (consp(a[13])) c.bom_auto = a[13];
  }
  if (c.type == CodingType::Utf16 && a.n > 14) {
    c.bom = !nilp(a[13]);
    c.big_endian = !(a[14] == Q<"little">);
  }
  if (c.type == CodingType::Charset) c.charset_list = a[3];
  if (c.type == CodingType::Ccl) {
    // coding.c: :ccl-decoder / :ccl-encoder must be CCL programs; code
    // vectors are copied.
    c.charset_list = a[3];
    for (int k = 0; k < 2; ++k) {
      Value p = a.n > 13 + k ? a[13 + k] : Qnil;
      if (nilp(funcall_lisp(Q<"ccl-program-p">, {p}))) wrong_type(Q<"cclp">, p);
      if (vectorp(p)) p = funcall_lisp(Q<"copy-sequence">, {p});
      (k == 0 ? c.ccl_decoder : c.ccl_encoder) = p;
    }
  }
  if (c.type == CodingType::Sjis || c.type == CodingType::Big5) c.charset_list = a[3];
  if (c.type == CodingType::Iso2022 && a.n > 16) {
    c.iso_initial = a[13];
    c.iso_usage = a[14];
    c.iso_request = a[15];
    c.iso_flags = fixnump(a[16]) ? xfixnum(a[16]) : 0;
    // coding.c: a symbolic `iso-2022' charset list means full support.
    if (a[3] == Q<"iso-2022">) c.iso_flags |= 0x100000;
  }
  // `:bom' for utf-8 may be (with-signature . without) for auto-detection.
  size_t idx = codings.size();
  if (auto it = coding_index.find(name.bits); it != coding_index.end()) idx = it->second;
  if (idx == codings.size()) codings.push_back(c);
  else codings[idx] = c;
  register_coding_name(name, idx);
  // coding.c Fdefine_coding_system_internal: a category's first coding
  // system (or a redefinition of it) becomes the category's coding.
  {
    Value cat = Qnil;
    for (Value l = codings[idx].plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
      if (XCAR(l) == Q<":category">) cat = XCAR(XCDR(l));
    int ci = category_index(cat);
    if (ci >= 0 && (nilp(category_coding[ci]) || category_coding[ci] == name)) {
      category_coding[ci] = name;
      set_default(cat, name);
    }
  }
  if (c.eol == EOL_DETECT) {
    // Subsidiary NAME-unix, NAME-dos, NAME-mac like Emacs's make_subsidiaries.
    Value subs = make_vector(3, Qnil);
    const char* suffix[] = {"-unix", "-dos", "-mac"};
    for (int k = 0; k < 3; ++k) {
      Value sub = intern(std::string(symbol_name(name)) + suffix[k]);
      Coding s = c;
      s.name = sub;
      s.eol = int8_t(k);
      s.aliases = list1(sub);
      size_t si = codings.size();
      if (auto it = coding_index.find(sub.bits); it != coding_index.end()) si = it->second;
      if (si == codings.size()) codings.push_back(s);
      else codings[si] = s;
      register_coding_name(sub, si);
      xvector(subs)->items()[k] = sub;
    }
    codings[idx].subsidiaries = subs;
  }
}

// ------------------------------------------------------------ conversion
static std::string decode_eol(std::string_view in, int8_t eol, int8_t* detected) {
  if (eol == EOL_DETECT) {
    // coding.c detect_eol: look at up to 3 line ends; mixed kinds mean LF
    // (stray ^M chars in DOS files still count as CRLF).
    enum { NONE, LF, CR, CRLF } seen = NONE;
    int total = 0;
    for (size_t i = 0; i < in.size(); ++i) {
      char ch = in[i];
      if (ch != '\n' && ch != '\r') continue;
      decltype(seen) this_eol;
      if (ch == '\n') this_eol = LF;
      else if (i + 1 >= in.size() || in[i + 1] != '\n') this_eol = CR;
      else { this_eol = CRLF; ++i; }
      if (seen == NONE) seen = this_eol;
      else if (seen != this_eol) {
        if ((seen == CR && this_eol == CRLF) || (seen == CRLF && this_eol == CR)) seen = CRLF;
        else { seen = LF; break; }
      }
      if (++total == 3) break;
    }
    eol = seen == CRLF ? EOL_DOS : seen == CR ? EOL_MAC : EOL_UNIX;
    if (seen == NONE) { if (detected) *detected = EOL_DETECT; return std::string(in); }
  }
  if (detected) *detected = eol;
  if (eol == EOL_UNIX) return std::string(in);
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '\r') {
      if (eol == EOL_DOS && i + 1 < in.size() && in[i + 1] == '\n') continue;
      if (eol == EOL_MAC) { out.push_back('\n'); continue; }
    }
    out.push_back(in[i]);
  }
  return out;
}

static std::string bytes_of(Value s) {
  if (!xstring(s)->multibyte()) return std::string(xstring(s)->sv());
  std::string out;
  for (int64_t c : string_to_chars(s)) {
    if (char_byte8_p(c)) out.push_back(char(char_to_byte8(c)));
    else append_char(out, c);
  }
  return out;
}

// One pass over S with no copy. Returns whether bytes_to_multibyte would hand
// S back unchanged (every non-ASCII sequence well formed); *UNICODE says
// whether every character is also one of Unicode's.
static bool multibyte_as_is(std::string_view s, bool* unicode) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
  const size_t n = s.size();
  bool uni = true;
  for (size_t i = 0; i < n;) {
    if (p[i] < 0x80) {
      ++i;
      while (i + 8 <= n) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull) break;
        i += 8;
      }
      while (i < n && p[i] < 0x80) ++i;
      continue;
    }
    const uint8_t c = p[i];
    const int len = head_len(c);
    bool ok = c >= 0xC2 && i + size_t(len) <= n && c <= 0xF8;
    for (int k = 1; ok && k < len; ++k) if ((p[i + size_t(k)] & 0xC0) != 0x80) ok = false;
    if (!ok) { if (unicode) *unicode = false; return false; }
    int l;
    const int64_t ch = string_char(p + i, &l);
    if (char_byte8_p(ch) || ch > MAX_UNICODE_CHAR) uni = false;
    i += size_t(len);
  }
  if (unicode) *unicode = uni;
  return true;
}

// Has S a byte of 0x80 or more?  With CONTROL, an escape or a NUL counts too.
// Eight bytes at a time: asked of every file, whole.
template <bool CONTROL> static bool has_odd_byte(std::string_view s) {
  constexpr uint64_t high = 0x8080808080808080ull, ones = 0x0101010101010101ull;
  const char* p = s.data();
  size_t n = s.size();
  for (; n >= 32; p += 32, n -= 32) {
    uint64_t w[4], hit = 0;
    std::memcpy(w, p, 32);
    for (const uint64_t x : w) {
      hit |= x;
      // (a byte less one borrows from its top bit only when it was 0; true of bytes below 0x80)
      if constexpr (CONTROL) hit |= (x - ones) | ((x ^ (ones * 0x1B)) - ones);
    }
    if (hit & high) break;
  }
  for (; n > 0; ++p, --n) {
    const auto c = static_cast<unsigned char>(*p);
    if (c >= 0x80 || (CONTROL && (c == 0x1B || c == 0))) return true;
  }
  return false;
}

// The file now decoded, when it is known to be plain_text: every question below is answered for it.
static std::string_view plain_file;
static bool known_plain(std::string_view s) {
  return !plain_file.empty() && s.data() >= plain_file.data() && s.data() + s.size() <= plain_file.data() + plain_file.size();
}
static bool valid_utf8(std::string_view s) {
  return known_plain(s) || !any_piece(s, [](std::string_view v) { bool uni; return !multibyte_as_is(v, &uni) || !uni; });
}
static bool has_cr(std::string_view s) {
  return !known_plain(s) && any_piece(s, [](std::string_view v) { return !v.empty() && std::memchr(v.data(), '\r', v.size()); });
}

// DIRECT, when given: text that is RAW's own bytes is pointed at there, and no
// string made of it (the value is t).
static Value decode_bytes_raw(std::string_view raw, Coding& cs, Value* used, std::string_view* direct = nullptr);
static Value coding_prop(Coding& c, Value key) {
  for (Value l = c.plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (XCAR(l) == key) return XCAR(XCDR(l));
  return Qnil;
}
// coding.c decode_coding_object: after decoding, a :post-read-conversion
// function is called with the decoded text's length, with that text in a
// work buffer and point at its start; the buffer's new contents are the
// result.
static Value decode_bytes(std::string_view raw, Coding& cs, Value* used, std::string_view* direct = nullptr) {
  Value fn = coding_prop(cs, Q<":post-read-conversion">);
  Value r = decode_bytes_raw(raw, cs, used, nilp(fn) ? direct : nullptr);
  if (nilp(fn)) return r;
  GcRoot k1(r), k2(fn);
  Value saved_used = *used;
  GcRoot k3(saved_used);
  Value saved = current_buffer_value();
  Value work = funcall_lisp(Q<"generate-new-buffer">, {make_string_auto(" *code-converting-work*"), Qt});
  GcRoot kw(work);
  size_t depth = specpdl.size();
  try {
    funcall_lisp(Q<"set-buffer">, {work});
    specbind(Q<"buffer-undo-list">, Qt);
    funcall_lisp(Q<"insert">, {r});
    funcall_lisp(Q<"goto-char">, {make_fixnum(1)});
    HandlerState hs;
    try {
      funcall_lisp(fn, {make_fixnum(xstring(r)->size)});
    } catch (LispSignal&) {
      hs.restore();   // safe_calln
    }
    r = funcall_lisp(Q<"buffer-string">, {});
  } catch (...) {
    unbind_to(depth);
    funcall_lisp(Q<"set-buffer">, {saved});
    funcall_lisp(Q<"kill-buffer">, {work});
    throw;
  }
  unbind_to(depth);
  funcall_lisp(Q<"set-buffer">, {saved});
  funcall_lisp(Q<"kill-buffer">, {work});
  *used = saved_used;
  return r;
}

// ------------------------------------------------------------ multibyte codings
// The resolved parameters of a multibyte coding (coding.c setup_coding_system
// and setup_iso_safe_charsets), rebuilt when charsets or priorities change.
struct MbEntry {
  Value list_key = Qnil, prio_key = Qnil;
  MbCoding m;
};
static std::unordered_map<uint64_t, MbEntry> mb_cache;
static Value plist_charset_list(Coding& c);
static bool ascii_compatible(Coding& c);
static MbCoding& mb_coding(Coding& c) {
  Value list_key = default_value(Q<"charset-list">);
  Value prio_key = charset_ordered_list();
  MbEntry& e = mb_cache[c.name.bits];
  if (e.list_key == list_key && e.prio_key == prio_key && !(e.list_key == Qnil && e.m.charsets.empty())) return e.m;
  e.list_key = list_key;
  e.prio_key = prio_key;
  MbCoding& m = e.m;
  m = MbCoding{};
  m.flags = c.iso_flags;
  Value list = c.type == CodingType::Charset || c.type == CodingType::Sjis || c.type == CodingType::Big5
                   ? c.charset_list : plist_charset_list(c);
  // coding.c CODING_ISO_FLAG_FULL_SUPPORT: every ISO-2022 charset.
  if (c.type == CodingType::Iso2022 && (c.iso_flags & 0x100000)) {
    Value out = Qnil;
    for (Value cl = default_value(Q<"charset-list">); consp(cl); cl = XCDR(cl))
      if (Charset* cs = find_charset(XCAR(cl)); cs && cs->name == XCAR(cl) && cs->iso_final >= 0) out = cons(XCAR(cl), out);
    list = out;
  }
  m.any_iso_charset = c.type == CodingType::Iso2022 && (c.iso_flags & 0x100000);
  for (Value l = list; consp(l); l = XCDR(l))
    if (Charset* cs = find_charset(XCAR(l))) m.charsets.push_back(cs);
  // Encoding tries the charsets in the coding's list order; a symbolic list
  // (iso-2022 / emacs-mule: Viso_2022_charset_list etc.) is kept in charset
  // priority order by set-charset-priority (charset.c).
  Value declared = coding_prop(c, Q<":charset-list">);
  bool symbolic = (c.type == CodingType::Iso2022 && (c.iso_flags & 0x100000)) ||
                  declared == Q<"iso-2022"> || declared == Q<"emacs-mule">;
  if (symbolic) {
    for (Value l = prio_key; consp(l); l = XCDR(l))
      if (Charset* cs = find_charset(XCAR(l)))
        if (std::find(m.charsets.begin(), m.charsets.end(), cs) != m.charsets.end() &&
            std::find(m.ordered.begin(), m.ordered.end(), cs) == m.ordered.end())
          m.ordered.push_back(cs);
    for (Charset* cs : m.charsets)
      if (std::find(m.ordered.begin(), m.ordered.end(), cs) == m.ordered.end()) m.ordered.push_back(cs);
  } else {
    m.ordered = m.charsets;
  }
  m.ascii_compatible = ascii_compatible(c);
  if (c.type == CodingType::Iso2022) {
    if (vectorp(c.iso_initial))
      for (uint64_t i = 0; i < 4 && i < xvector(c.iso_initial)->size; ++i) {
        Value v = xvector(c.iso_initial)->items()[i];
        m.initial[i] = symbolp(v) && !nilp(v) ? find_charset(v) : nullptr;
      }
    for (Value l = c.iso_request; consp(l); l = XCDR(l))
      if (consp(XCAR(l)) && fixnump(XCDR(XCAR(l))))
        if (Charset* cs = find_charset(XCAR(XCAR(l)))) m.requests.push_back({cs, int(xfixnum(XCDR(XCAR(l))))});
    // coding.c coding_attr_iso_usage (REG94 . REG96); 4 means unusable.
    Value ru = c.iso_usage;
    if (consp(ru) && fixnump(XCAR(ru)) && fixnump(XCDR(ru))) {
      m.reg94 = int(xfixnum(XCAR(ru)));
      m.reg96 = int(xfixnum(XCDR(ru)));
    } else {
      m.reg94 = m.reg96 = 4;
    }
  }
  if (c.type == CodingType::Charset) {
    // coding.c charset_valids: per first byte, candidate charsets with
    // smaller dimensions first.
    for (Charset* cs : m.charsets) {
      int64_t d = cs->dimension - 1;
      for (int64_t b = cs->code_space[2 * d]; b <= cs->code_space[2 * d + 1] && b < 256; ++b) {
        auto& v = m.valids[b];
        auto pos = std::find_if(v.begin(), v.end(), [&](Charset* x) { return x->dimension > cs->dimension; });
        v.insert(pos, cs);
      }
    }
  }
  return m;
}

static Value decode_bytes_raw(std::string_view raw, Coding& cs, Value* used, std::string_view* direct) {
  // coding.c decode_coding_object with an undecided coding: detect the
  // coding system (with this coding's EOL if it has one) and decode with it.
  if (cs.type == CodingType::Undecided) {
    if (!known_plain(raw) && any_piece(raw, has_odd_byte<true>)) {
      bool found = false;
      Value d = detect_with(raw, raw.size(), true, &found);
      // coding.c detect_coding: an escape that designates no charset (a log's
      // colours) in ASCII text says nothing; the text stays undecided.  Taken for
      // iso-2022, a letter typed in it was written as escape codes.
      bool only_escapes = !found && std::none_of(raw.begin(), raw.end(), [](char ch) { return uint8_t(ch) >= 0x80 || ch == 0; });
      Coding* dc = symbolp(d) && !only_escapes ? find_coding(d) : nullptr;
      if (dc && dc->type != CodingType::Undecided) {
        // The detected coding keeps this coding's explicit EOL type.
        if (cs.eol != EOL_DETECT && vectorp(find_coding(dc->base)->subsidiaries)) {
          Coding* bc = find_coding(dc->base);
          dc = find_coding(xvector(bc->subsidiaries)->items()[cs.eol]);
        }
        if (dc) return decode_bytes_raw(raw, *dc, used, direct);
      }
    }
  }
  Coding* c = &cs;
  CodingType t = c->type;
  const bool known = t == CodingType::Undecided && valid_utf8(raw);   // (then no need to look again)
  if (t == CodingType::Undecided) t = known ? CodingType::Utf8 : CodingType::RawText;
  int8_t eol_used;
  std::string in_store;
  std::string_view in = raw;
  if (!has_cr(raw)) {
    // no CR, nothing to convert: decode_eol would hand back a copy of a whole file
    eol_used = c->eol != EOL_DETECT ? c->eol
               : !raw.empty() && std::memchr(raw.data(), '\n', raw.size()) ? EOL_UNIX : EOL_DETECT;
  } else {
    in_store = decode_eol(raw, c->eol, &eol_used);
    in = in_store;
  }
  std::string out;
  std::string_view as_is;   // the decoded text when it is IN's own bytes
  bool have_as_is = false;
  bool latin_props = false;
  Value latin_charset = Qnil;
  std::vector<CharsetRun> runs;
  bool mb_props = false;
  switch (t) {
    case CodingType::Utf8: {
      std::string_view v = in;
      if (v.starts_with("\xEF\xBB\xBF") && (c->bom || cs.type == CodingType::Undecided)) v.remove_prefix(3);
      bool na;
      if (known || known_plain(v) || !any_piece(v, [](std::string_view s) { return !multibyte_as_is(s, nullptr); })) { as_is = v; have_as_is = true; }
      else out = bytes_to_multibyte(v, &na);
      break;
    }
    case CodingType::Utf16: {
      bool be = c->big_endian;
      size_t i = 0;
      if (in.size() >= 2) {
        uint8_t a = uint8_t(in[0]), b = uint8_t(in[1]);
        if (a == 0xFE && b == 0xFF) { be = true; i = 2; }
        else if (a == 0xFF && b == 0xFE) { be = false; i = 2; }
      }
      for (; i + 1 < in.size(); i += 2) {
        uint32_t u = be ? (uint8_t(in[i]) << 8 | uint8_t(in[i + 1])) : (uint8_t(in[i + 1]) << 8 | uint8_t(in[i]));
        if (u >= 0xD800 && u < 0xDC00 && i + 3 < in.size()) {
          uint32_t l = be ? (uint8_t(in[i + 2]) << 8 | uint8_t(in[i + 3])) : (uint8_t(in[i + 3]) << 8 | uint8_t(in[i + 2]));
          if (l >= 0xDC00 && l < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00); i += 2; }
        }
        append_char(out, u);
      }
      break;
    }
    case CodingType::Charset:
    case CodingType::Iso2022:
    case CodingType::Sjis:
    case CodingType::Big5:
    case CodingType::EmacsMule: {
      MbCoding& m = mb_coding(*c);
      std::vector<int64_t> chars;
      chars.reserve(in.size());
      switch (t) {
        case CodingType::Charset: decode_charset_mb(m, in, chars, runs); break;
        case CodingType::Iso2022: decode_iso_2022(m, in, chars, runs); break;
        case CodingType::Sjis: decode_sjis(m, in, chars, runs); break;
        case CodingType::Big5: decode_big5(m, in, chars, runs); break;
        default: decode_emacs_mule(m, in, chars, runs); break;
      }
      for (int64_t ch : chars) append_char(out, ch);
      mb_props = !runs.empty();
      break;
    }
    case CodingType::Ccl: {
      // coding.c decode_coding_ccl sees the raw bytes; EOL conversion
      // (decode_eol) runs on its output.
      std::vector<int64_t> src(raw.begin(), raw.end());
      for (int64_t& b : src) b &= 0xFF;
      std::vector<int64_t> chars;
      if (!ccl_decode(c->ccl_decoder, src, c->charset_list, chars)) error("Invalid CCL program");
      std::string dec;
      for (int64_t ch : chars)
        if (ch >= 0 && ch <= MAX_CHAR) append_char(dec, ch);
      out = decode_eol(dec, eol_used, nullptr);
      break;
    }
    default:
      for (unsigned char b : in) {
        if (b < 0x80) out.push_back(char(b));
        else append_char(out, byte8_to_char(b));
      }
      break;
  }
  Value base = c->base;
  // coding.c: an undecided coding becomes the detected one (utf-8 for
  // valid UTF-8 with non-ASCII bytes, raw-text for invalid bytes).
  if (cs.type == CodingType::Undecided) {
    if (!known_plain(raw) && any_piece(raw, has_odd_byte<false>)) base = t == CodingType::Utf8 ? Q<"utf-8"> : Q<"raw-text">;
    if (t == CodingType::Utf8 && raw.starts_with("\xEF\xBB\xBF") && find_coding(Q<"utf-8-with-signature">))
      base = Q<"utf-8-with-signature">;
  }
  if (consp(c->bom_auto)) base = raw.starts_with("\xEF\xBB\xBF") ? XCAR(c->bom_auto) : XCDR(c->bom_auto);
  Coding* bc = find_coding(base);
  int8_t eol_idx = cs.eol == EOL_DETECT ? eol_used : cs.eol;
  bool changed = !(base == c->base);
  *used = bc && vectorp(bc->subsidiaries) && (cs.eol == EOL_DETECT || changed) && eol_idx >= 0 && eol_idx <= 2
              ? xvector(bc->subsidiaries)->items()[eol_idx]
              : (changed ? base : c->name);
  if (direct && have_as_is && in_store.empty()) {
    *direct = as_is;
    return Qt;
  }
  Value r = make_string(have_as_is ? as_is : std::string_view(out), true);
  if (mb_props) {
    // coding.c produce_charset: each run carries (charset NAME).
    int64_t len = xstring(r)->size;
    const NoGc still;
    PropList pl;
    for (const CharsetRun& run : runs)
      if (run.from < run.to) pl.modify(len, run.from, run.to, list2(Q<"charset">, run.charset), 0);
    set_string_props(r, pl);
  }
  if (latin_props) {
    // Like Emacs: decoded non-ASCII runs carry (charset iso-8859-1).
    std::vector<int64_t> chars = string_to_chars(r);
    const NoGc still;
    PropList pl;
    for (int64_t i = 0; i < int64_t(chars.size());) {
      if (chars[size_t(i)] < 0x80) { ++i; continue; }
      int64_t j = i;
      while (j < int64_t(chars.size()) && chars[size_t(j)] >= 0x80) ++j;
      pl.modify(int64_t(chars.size()), i, j, list2(Q<"charset">, latin_charset), 0);
      i = j;
    }
    set_string_props(r, pl);
  }
  return r;
}

// Can coding C encode character CH? (coding.c's safe-charsets check.)
// coding.c char_encodable_p: C is encodable iff some charset in the coding
// system's :charset-list contains it (whatever the coding type).
static Value plist_charset_list_uncached(Coding& c) {
  for (Value l = c.plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (XCAR(l) == Q<":charset-list">) {
      Value v = XCAR(XCDR(l));
      // charset.c Viso_2022_charset_list / Vemacs_mule_charset_list: the
      // charsets with an ISO final char / an emacs-mule id, in definition
      // order (charset-list is newest first).
      if (v == Q<"iso-2022"> || v == Q<"emacs-mule">) {
        Value key = v == Q<"iso-2022"> ? Q<":iso-final-char"> : Q<":emacs-mule-id">;
        Value out = Qnil;
        for (Value cl = default_value(Q<"charset-list">); consp(cl); cl = XCDR(cl))
          if (Charset* cs = find_charset(XCAR(cl)); cs && cs->name == XCAR(cl)) {
            Value p = funcall_lisp(Q<"plist-get">, {cs->plist, key});
            if (fixnump(p) && xfixnum(p) >= 0) out = cons(XCAR(cl), out);
          }
        return out;
      }
      return v;
    }
  return Qunbound;
}
// Resolved :charset-list per coding name, rebuilt when charset-list grows.
static Value charset_list_cache = Qnil;   // hash table name -> list
static Value charset_list_cache_key = Qnil;
static Value plist_charset_list(Coding& c) {
  Value cl = default_value(Q<"charset-list">);
  if (nilp(charset_list_cache) || !(charset_list_cache_key == cl)) {
    charset_list_cache = funcall_lisp(Q<"make-hash-table">, {Q<":test">, Q<"eq">});
    charset_list_cache_key = cl;
  }
  Value hit = funcall_lisp(Q<"gethash">, {c.name, charset_list_cache, Qunbound});
  if (!(hit == Qunbound)) return hit;
  Value v = plist_charset_list_uncached(c);
  funcall_lisp(Q<"puthash">, {c.name, v, charset_list_cache});
  return v;
}
static bool coding_can_encode(Coding& c, int64_t ch) {
  if (ch < 0x80) return true;
  if (char_byte8_p(ch)) return c.type == CodingType::RawText || c.type == CodingType::Undecided;
  Value list = c.type == CodingType::Charset ? c.charset_list : plist_charset_list(c);
  if (list == Qunbound) return c.type != CodingType::Charset && c.type != CodingType::RawText && c.type != CodingType::Undecided;
  for (Value l = list; consp(l); l = XCDR(l))
    if (Charset* cs = find_charset(XCAR(l)); cs && fixnump(encode_char(*cs, ch))) return true;
  return false;
}

static bool ascii_compatible(Coding& c) {
  // coding.c code_convert_string fast path: only for CODING_ATTR_ASCII_COMPAT
  // codings, which never have pre/post conversion functions in practice
  // (utf-7, hz are flagged non-ASCII-compatible).
  if (!nilp(coding_prop(c, Q<":pre-write-conversion">)) || !nilp(coding_prop(c, Q<":post-read-conversion">)))
    return false;
  for (Value l = c.plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (XCAR(l) == Q<":ascii-compatible-p">) return !nilp(XCAR(XCDR(l)));
  if (c.type == CodingType::Utf16) return false;
  if (c.type != CodingType::Charset) return true;
  for (Value l = c.charset_list; consp(l); l = XCDR(l))
    if (Charset* cs = find_charset(XCAR(l))) {
      Value code = encode_char(*cs, 'a');
      return fixnump(code) && xfixnum(code) == 'a' && cs->dimension == 1;
    }
  return false;
}

// code_convert_string's fast path: ASCII-only text through an
// ASCII-compatible coding with no EOL conversion needed is unchanged.
static bool ascii_identity(Value s, Coding& c, bool encodep) {
  String* st = xstring(s);
  if (c.bom || !ascii_compatible(c)) return false;
  std::string_view b = st->sv();
  if (st->multibyte() ? st->size != st->size_byte
                      : std::any_of(b.begin(), b.end(), [](char ch) { return uint8_t(ch) > 127; }))
    return false;
  Value iec = find_symbol_value(Q<"inhibit-eol-conversion">);
  return c.eol == EOL_UNIX || (!nilp(iec) && !(iec == Qunbound)) || b.find(encodep ? '\n' : '\r') == std::string_view::npos;
}

// Decoding for insert-file-contents: always detects EOL and records the
// precise coding used (decode_coding_object, never the string fast path).
static Value decode_file_bytes(std::string_view raw, Value coding, std::string_view* direct = nullptr) {
  Coding& c = check_coding(coding);
  Value used;
  Value r = decode_bytes(raw, c, &used, direct);
  set_internal(Q<"last-coding-system-used">, used);
  return r;
}
Value decode_coding_for_file(Value s, Value coding) { return decode_file_bytes(bytes_of(s), coding); }
// The same for a file's bytes as read: no Lisp string made of them first, nor
// after, when they are the text as it is (DIRECT points at it, the value is t).
// PLAIN: RAW is known to be plain_text.
Value decode_coding_for_file(std::string_view raw, Value coding, std::string_view* direct, bool plain) {
  struct Known { ~Known() { plain_file = {}; } } known;
  plain_file = plain ? raw : std::string_view{};
  // A file that stops in the middle of a character (a log still written, a download cut
  // off) is the UTF-8 it is up to there, as GNU Emacs has it: not Latin-1 all through.
  const Coding* c = symbolp(coding) ? find_coding(coding) : nullptr;
  if (c && c->type == CodingType::Undecided && !raw.empty() && uint8_t(raw.back()) >= 0x80) {
    size_t cut = raw.size() - 1;
    while (cut > 0 && raw.size() - cut < 4 && (uint8_t(raw[cut]) & 0xC0) == 0x80) --cut;
    if (uint8_t(raw[cut]) < 0x80) ++cut;
    if (!valid_utf8(raw.substr(cut)) && valid_utf8(raw.substr(0, cut)) &&
        !any_piece(raw, [](std::string_view v) { return std::memchr(v.data(), 0, v.size()) != nullptr; }))
      coding = c->eol == EOL_DETECT ? Q<"utf-8"> : xvector(find_coding(Q<"utf-8">)->subsidiaries)->items()[c->eol];
  }
  return decode_file_bytes(raw, coding, direct);
}

static Value encode_chars_raw(Value s, Coding& c, Value* used);
// Whether CODING writes characters as their internal bytes, line ends as they
// are (UTF-8 without a signature, Unix line ends, nothing to run first): a
// buffer saved so needs no copy made of it (write-region).
bool coding_writes_as_is(Value coding) {
  Coding* c = symbolp(coding) && !nilp(coding) ? find_coding(coding) : nullptr;
  if (!c || (c->type != CodingType::Utf8 && c->type != CodingType::Undecided)) return false;
  if (c->bom || consp(c->bom_auto) || !(c->eol == EOL_UNIX || c->eol == EOL_DETECT)) return false;
  return nilp(coding_prop(*c, Q<":pre-write-conversion">));
}
// coding.c encode_coding_object: a :pre-write-conversion function is called
// with BEG and END of a work buffer holding the text; whatever buffer is
// current afterwards holds the text to encode.
static Value encode_chars(Value s, Coding& c, Value* used) {
  Value fn = coding_prop(c, Q<":pre-write-conversion">);
  if (nilp(fn) || !stringp(s)) return encode_chars_raw(s, c, used);
  GcRoot k1(s), k2(fn);
  Value saved = current_buffer_value();
  Value work = funcall_lisp(Q<"generate-new-buffer">, {make_string_auto(" *code-converting-work*"), Qt});
  GcRoot kw(work);
  Value text = s;
  GcRoot kt(text);
  size_t depth = specpdl.size();
  Value after = Qnil;
  GcRoot ka(after);
  try {
    funcall_lisp(Q<"set-buffer">, {work});
    specbind(Q<"buffer-undo-list">, Qt);
    if (!xstring(s)->multibyte()) funcall_lisp(Q<"set-buffer-multibyte">, {Qnil});
    funcall_lisp(Q<"insert">, {s});
    HandlerState hs;
    try {
      funcall_lisp(fn, {funcall_lisp(Q<"point-min">, {}), funcall_lisp(Q<"point-max">, {})});
    } catch (LispSignal&) {
      hs.restore();   // safe_calln
    }
    after = current_buffer_value();
    text = funcall_lisp(Q<"buffer-substring">, {funcall_lisp(Q<"point-min">, {}), funcall_lisp(Q<"point-max">, {})});
  } catch (...) {
    unbind_to(depth);
    funcall_lisp(Q<"set-buffer">, {saved});
    funcall_lisp(Q<"kill-buffer">, {work});
    throw;
  }
  unbind_to(depth);
  funcall_lisp(Q<"set-buffer">, {saved});
  funcall_lisp(Q<"kill-buffer">, {work});
  if (!(after == work) && !(after == saved) && !nilp(funcall_lisp(Q<"buffer-live-p">, {after})))
    funcall_lisp(Q<"kill-buffer">, {after});
  return encode_chars_raw(text, c, used);
}

static Value encode_chars_raw(Value s, Coding& c, Value* used) {
  std::string out;
  std::vector<int64_t> chars = stringp(s) ? string_to_chars(s) : std::vector<int64_t>{};
  // coding.c consume_chars: in a unibyte source every byte >= 0x80 is a
  // raw byte (BYTE8_TO_CHAR), not a Latin-1 character.
  if (stringp(s) && !xstring(s)->multibyte())
    for (int64_t& ch : chars)
      if (ch >= 0x80) ch = byte8_to_char(int(ch));
  int8_t eol = c.eol == EOL_DETECT ? EOL_UNIX : c.eol;
  auto put_byte_seq = [&](int64_t ch) {
    switch (c.type) {
      case CodingType::Utf8:
      case CodingType::Undecided:
        if (char_byte8_p(ch)) out.push_back(char(char_to_byte8(ch)));
        else append_char(out, ch);
        break;
      case CodingType::Utf16: {
        auto unit = [&](uint32_t u) {
          if (c.big_endian) { out.push_back(char(u >> 8)); out.push_back(char(u & 0xFF)); }
          else { out.push_back(char(u & 0xFF)); out.push_back(char(u >> 8)); }
        };
        // encode_coding_utf_16: chars outside Unicode (raw bytes too)
        // become the default char.
        if (ch > MAX_UNICODE_CHAR) ch = ' ';
        if (ch >= 0x10000) { ch -= 0x10000; unit(uint32_t(0xD800 + (ch >> 10))); unit(uint32_t(0xDC00 + (ch & 0x3FF))); }
        else unit(uint32_t(ch));
        break;
      }
      case CodingType::Charset: {
        if (char_byte8_p(ch)) { out.push_back(char(char_to_byte8(ch))); break; }
        bool done = false;
        for (Value l = c.charset_list; consp(l) && !done; l = XCDR(l)) {
          Charset* cs = find_charset(XCAR(l));
          if (!cs) continue;
          Value code = encode_char(*cs, ch);
          if (!fixnump(code)) continue;
          int64_t k = xfixnum(code);
          for (int64_t d = cs->dimension - 1; d >= 0; --d) out.push_back(char((k >> (8 * d)) & 0xFF));
          done = true;
        }
        if (!done) out.push_back(' ');   // unencodable
        break;
      }
      default:
        // coding.c encode_coding_raw_text: ASCII and raw bytes as single
        // bytes, every other char as its internal multibyte sequence.
        if (char_byte8_p(ch)) out.push_back(char(char_to_byte8(ch)));
        else if (ch < 0x80) out.push_back(char(ch));
        else append_char(out, ch);
    }
  };
  if (c.type == CodingType::Utf16 && c.bom) {
    if (c.big_endian) out += "\xFE\xFF";
    else out += "\xFF\xFE";
  }
  if (c.type == CodingType::Utf8 && c.bom) out += "\xEF\xBB\xBF";
  if (c.type == CodingType::Ccl) {
    // coding.c consume_chars converts EOLs before encode_coding_ccl runs.
    std::vector<int64_t> ec;
    ec.reserve(chars.size());
    for (int64_t ch : chars) {
      if (ch == '\n' && eol != EOL_UNIX) {
        if (eol == EOL_DOS) ec.push_back('\r');
        ec.push_back(eol == EOL_MAC ? '\r' : '\n');
      } else {
        ec.push_back(ch);
      }
    }
    if (!ccl_encode(c.ccl_encoder, ec, c.charset_list, out)) error("Invalid CCL program");
    *used = c.name;
    return make_string(out, false);
  }
  if (c.type == CodingType::Iso2022 || c.type == CodingType::Sjis || c.type == CodingType::Big5 ||
      c.type == CodingType::EmacsMule || c.type == CodingType::Charset) {
    MbCoding& m = mb_coding(c);
    if (c.type == CodingType::Iso2022 || c.type == CodingType::EmacsMule) {
      // coding.c handle_charset_annotation: a `charset' text property names
      // the preferred charset for the chars it covers.
      std::vector<Charset*> pref;
      if (stringp(s) && !nilp(xstring(s)->plist)) {
        pref.assign(chars.size(), nullptr);
        for (size_t i = 0; i < chars.size(); ++i) {
          Value v = funcall_lisp(Q<"get-text-property">, {make_fixnum(int64_t(i)), Q<"charset">, s});
          if (Charset* cs = symbolp(v) && !nilp(v) ? find_charset(v) : nullptr) {
            if (std::find(m.charsets.begin(), m.charsets.end(), cs) != m.charsets.end()) pref[i] = cs;
          }
        }
      }
      if (c.type == CodingType::Iso2022) encode_iso_2022(m, chars, out, eol, pref);
      else {
        std::vector<int64_t> ec;
        std::vector<Charset*> ep;
        for (size_t i = 0; i < chars.size(); ++i) {
          if (chars[i] == '\n' && eol != EOL_UNIX) {
            if (eol == EOL_DOS) { ec.push_back('\r'); ep.push_back(nullptr); }
            ec.push_back(eol == EOL_MAC ? '\r' : '\n');
          } else {
            ec.push_back(chars[i]);
          }
          ep.push_back(pref.empty() ? nullptr : pref[i]);
        }
        encode_emacs_mule(m, ec, out, ep);
      }
      *used = c.name;
      return make_string(out, false);
    }
    if (c.type == CodingType::Iso2022) {
      encode_iso_2022(m, chars, out, eol, {});
    } else {
      // EOL first: these codings pass control chars through.
      std::vector<int64_t> ec;
      ec.reserve(chars.size());
      for (int64_t ch : chars) {
        if (ch == '\n' && eol != EOL_UNIX) {
          if (eol == EOL_DOS) ec.push_back('\r');
          ec.push_back(eol == EOL_MAC ? '\r' : '\n');
        } else {
          ec.push_back(ch);
        }
      }
      switch (c.type) {
        case CodingType::Sjis: encode_sjis(m, ec, out); break;
        case CodingType::Big5: encode_big5(m, ec, out); break;
        case CodingType::EmacsMule: encode_emacs_mule(m, ec, out, {}); break;
        default: encode_charset_mb(m, ec, out); break;
      }
    }
    *used = c.name;
    return make_string(out, false);
  }
  for (int64_t ch : chars) {
    if (ch == '\n' && eol != EOL_UNIX) {
      if (eol == EOL_DOS) put_byte_seq('\r');
      put_byte_seq(eol == EOL_MAC ? '\r' : '\n');
      continue;
    }
    put_byte_seq(ch);
  }
  *used = c.name;
  return make_string(out, false);
}

// ------------------------------------------------------------ hashing / base64
static std::string object_bytes(Value object, Value start, Value end) {
  if (object == Q<"iv-auto">) {
    // fns.c extract_data_from_object: (iv-auto LENGTH) is LENGTH random bytes.
    if (!fixnump(start) || xfixnum(start) < 0) error("Without a length, `iv-auto' can't be used; see Elisp manual");
    std::string out(size_t(xfixnum(start)), '\0');
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f || fread(out.data(), 1, out.size(), f) != out.size()) {
      if (f) fclose(f);
      xsignal2(Qfile_error, make_string_auto("Getting random data"), make_string_auto(strerror(errno)));
    }
    fclose(f);
    return out;
  }
  if (stringp(object)) {
    Value s = object;
    if (!nilp(start) || !nilp(end)) s = Fsubstring(object, start, end);
    return bytes_of(s);
  }
  Value buf = nilp(object) ? current_buffer_value() : object;
  BufferObj* b = as<BufferObj>(buf).ptr();
  int64_t a = nilp(start) ? b->begv : position_arg(start), e = nilp(end) ? b->zv : position_arg(end);
  if (a > e) std::swap(a, e);
  std::string out;
  for (int64_t i = a; i < e; ++i) {
    int64_t c = int64_t(b->text[size_t(i - 1)]);
    if (char_byte8_p(c)) out.push_back(char(char_to_byte8(c)));
    else append_char(out, c);
  }
  return out;
}

// fns.c extract_data_from_object: SPEC is (OBJECT START END CODING-SYSTEM
// NOERROR) with OBJECT a string, buffer or `iv-auto'; multibyte text is
// encoded first. Used by the gnutls cryptography primitives.
std::string extract_data_from_object(Value spec) {
  auto nth = [&](int n) { Value l = spec; for (int i = 0; i < n && consp(l); ++i) l = XCDR(l); return consp(l) ? XCAR(l) : Qnil; };
  Value object = nth(0), start = nth(1), end = nth(2), coding = nth(3), noerror = nth(4);
  auto check_coding = [&] {
    if (nilp(funcall_lisp(Q<"coding-system-p">, {coding}))) {
      if (!nilp(noerror)) coding = Q<"raw-text">;
      else xsignal1(Q<"coding-system-error">, coding);
    }
  };
  auto encode = [&](Value s) { return funcall_lisp(Q<"encode-coding-string">, {s, coding, Qt}); };
  if (stringp(object)) {
    if (nilp(coding))
      coding = xstring(object)->multibyte() ? funcall_lisp(Q<"coding-system-priority-list">, {Qt}) : Q<"raw-text">;
    check_coding();
    if (xstring(object)->multibyte()) object = encode(object);
    if (!nilp(start) || !nilp(end)) object = Fsubstring(object, start, end);
    return bytes_of(object);
  }
  if (pvecp(object, PVec::Buffer)) {
    BufferObj* b = native_of<BufferObj>(object);
    int64_t a = nilp(start) ? b->begv : position_arg(start), e = nilp(end) ? b->zv : position_arg(end);
    if (a > e) std::swap(a, e);
    if (!(b->begv <= a && e <= b->zv)) args_out_of_range(start, end);
    if (nilp(coding)) {
      Value v = find_symbol_value(Q<"coding-system-for-write">);
      if (v != Qunbound && !nilp(v)) coding = v;
      else {
        Value bfcs = funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-coding-system">, object});
        bool local = !nilp(funcall_lisp(Q<"local-variable-p">, {Q<"buffer-file-coding-system">, object}));
        coding = !nilp(bfcs) && local ? bfcs : Qnil;
        if (nilp(coding) && !b->multibyte) coding = Q<"raw-text">;
        if (nilp(coding)) coding = bfcs;
        if (nilp(coding)) coding = Q<"raw-text">;
      }
      check_coding();
    }
    Value saved = current_buffer_value();
    auto setb = [](Value b) { funcall_lisp(Q<"set-buffer">, {b}); };
    setb(object);
    Value s;
    try {
      s = funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(a), make_fixnum(e)});
    } catch (...) { setb(saved); throw; }
    setb(saved);
    if (xstring(s)->multibyte()) s = encode(s);
    return bytes_of(s);
  }
  if (object == Q<"iv-auto">) return object_bytes(object, start, end);
  xsignal2(Qerror, make_string_auto("Invalid object argument"), nilp(object) ? make_string_auto("nil") : object);
}

static std::string digest(Value alg, std::string_view data) {
  std::string d;
  // nettle >= 4 dropped the length argument of *_digest; support both.
  auto run = [&](auto& ctx, auto init, auto update, auto final, size_t n) {
    init(&ctx);
    update(&ctx, data.size(), reinterpret_cast<const uint8_t*>(data.data()));
    d.resize(n);
    if constexpr (requires { final(&ctx, n, reinterpret_cast<uint8_t*>(d.data())); })
      final(&ctx, n, reinterpret_cast<uint8_t*>(d.data()));
    else
      final(&ctx, reinterpret_cast<uint8_t*>(d.data()));
  };
  if (alg == Q<"md5">) { md5_ctx c; run(c, md5_init, md5_update, md5_digest, MD5_DIGEST_SIZE); }
  else if (alg == Q<"sha1">) { sha1_ctx c; run(c, sha1_init, sha1_update, sha1_digest, SHA1_DIGEST_SIZE); }
  else if (alg == Q<"sha224">) { sha224_ctx c; run(c, sha224_init, sha224_update, sha224_digest, SHA224_DIGEST_SIZE); }
  else if (alg == Q<"sha256">) { sha256_ctx c; run(c, sha256_init, sha256_update, sha256_digest, SHA256_DIGEST_SIZE); }
  else if (alg == Q<"sha384">) { sha384_ctx c; run(c, sha384_init, sha384_update, sha384_digest, SHA384_DIGEST_SIZE); }
  else if (alg == Q<"sha512">) { sha512_ctx c; run(c, sha512_init, sha512_update, sha512_digest, SHA512_DIGEST_SIZE); }
  else if (alg == Q<"sha3-224">) { sha3_224_ctx c; run(c, sha3_224_init, sha3_224_update, sha3_224_digest, SHA3_224_DIGEST_SIZE); }
  else if (alg == Q<"sha3-256">) { sha3_256_ctx c; run(c, sha3_256_init, sha3_256_update, sha3_256_digest, SHA3_256_DIGEST_SIZE); }
  else if (alg == Q<"sha3-384">) { sha3_384_ctx c; run(c, sha3_384_init, sha3_384_update, sha3_384_digest, SHA3_384_DIGEST_SIZE); }
  else if (alg == Q<"sha3-512">) { sha3_512_ctx c; run(c, sha3_512_init, sha3_512_update, sha3_512_digest, SHA3_512_DIGEST_SIZE); }
  else error("Invalid algorithm arg: %s", std::string(symbolp(alg) ? symbol_name(alg) : "?").c_str());
  return d;
}

static Value hex_or_binary(const std::string& d, bool binary) {
  if (binary) return make_string(d, false);
  static const char hx[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : d) { out.push_back(hx[c >> 4]); out.push_back(hx[c & 15]); }
  return make_string(out, false);
}

static std::string base64_encode(std::string_view in, bool line_breaks, bool url, bool pad) {
  const char* tab = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                        : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  int col = 0;
  for (size_t i = 0; i < in.size(); i += 3) {
    uint32_t v = uint8_t(in[i]) << 16;
    if (i + 1 < in.size()) v |= uint8_t(in[i + 1]) << 8;
    if (i + 2 < in.size()) v |= uint8_t(in[i + 2]);
    if (line_breaks && col >= 76) { out.push_back('\n'); col = 0; }
    out.push_back(tab[(v >> 18) & 63]);
    out.push_back(tab[(v >> 12) & 63]);
    if (i + 1 < in.size()) out.push_back(tab[(v >> 6) & 63]);
    else if (pad) out.push_back('=');
    if (i + 2 < in.size()) out.push_back(tab[v & 63]);
    else if (pad) out.push_back('=');
    col += 4;
  }
  return out;
}

static bool base64_decode(std::string_view in, bool url, bool ignore_invalid, std::string* out) {
  // Port of Emacs base64_decode_1: value table is 1-based (0 = invalid, -1 = whitespace).
  auto tab = [&](unsigned char c) -> int {
    if (c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ') return -1;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 1;
    if (c >= 'a' && c <= 'z') return c - 'a' + 27;
    if (c >= '0' && c <= '9') return c - '0' + 53;
    if (url) { if (c == '-') return 63; if (c == '_') return 64; }
    else { if (c == '+') return 63; if (c == '/') return 64; }
    return 0;
  };
  size_t f = 0, n = in.size();
  int v; unsigned char c;
  auto next = [&](bool& eof) {
    do {
      if (f == n) { eof = true; return; }
      c = (unsigned char)in[f++];
      v = tab(c);
    } while (v < 0 || (v == 0 && ignore_invalid));
    eof = false;
  };
  for (;;) {
    bool eof;
    next(eof);
    if (eof) return true;
    if (v == 0) return false;
    unsigned value = unsigned(v - 1) << 18;
    next(eof);
    if (eof || v == 0) return false;
    value += unsigned(v - 1) << 12;
    out->push_back(char(value >> 16 & 0xff));
    next(eof);
    if (eof) return url || ignore_invalid;
    if (c == '=') {
      do { if (f == n) return false; c = (unsigned char)in[f++]; } while (tab(c) < 0);
      if (c != '=') return false;
      continue;
    }
    if (v == 0) return false;
    value += unsigned(v - 1) << 6;
    out->push_back(char(value >> 8 & 0xff));
    next(eof);
    if (eof) return url || ignore_invalid;
    if (c == '=') continue;
    if (v == 0) return false;
    value += unsigned(v - 1);
    out->push_back(char(value & 0xff));
  }
}


static std::string unibyte_bytes(Value s, const char* what) {
  if (!xstring(s)->multibyte()) return std::string(xstring(s)->sv());
  std::string out;
  for (int64_t c : string_to_chars(s)) {
    if (c < 0x80) out.push_back(char(c));
    else if (char_byte8_p(c)) out.push_back(char(char_to_byte8(c)));
    else error("Multibyte character in data for base64 encoding");
  }
  (void)what;
  return out;
}

// coding.c Fdetect_coding_string with coding-system undecided: build the
// detector's view of the coding categories and run it.
static Value detect_eol_variant(Value base, int eol) {
  Coding* c = find_coding(base);
  if (!c || !vectorp(c->subsidiaries)) return base;
  int idx = eol == 1 ? 0 : eol == 4 ? 1 : eol == 2 ? 2 : -1;
  return idx < 0 ? base : xvector(c->subsidiaries)->items()[idx];
}
static Value detect_with(std::string_view bytes, size_t nchars, bool highest, bool* found) {
  static DetectEnv env;
  auto truthy = [](Value v) { return !nilp(v) && !(v == Qunbound); };
  for (int i = 0; i < kNumCategories; ++i) {
    DetectCategory& dc = env.cats[i];
    dc = DetectCategory{};
    Value name = category_coding[i];
    Coding* c = nilp(name) ? nullptr : find_coding(name);
    if (!c) continue;
    dc.defined = true;
    dc.name = c->base;
    dc.ascii_compatible = ascii_compatible(*c);
    dc.iso_flags = c->iso_flags;
    if (c->type == CodingType::Iso2022 || c->type == CodingType::Charset || c->type == CodingType::Sjis ||
        c->type == CodingType::Big5 || c->type == CodingType::EmacsMule) {
      MbCoding& m = mb_coding(*c);
      dc.charsets = m.charsets;
      dc.any_iso_charset = m.any_iso_charset;
      for (int b = 0; b < 256; ++b) dc.valids[b] = m.valids[b];
    }
    if (i == 17) {
      // ccl: the :valids attribute (coding.c CODING_CCL_VALIDS).
      Value v = coding_prop(*c, Q<":valids">);
      for (Value l = v; consp(l); l = XCDR(l)) {
        Value e = XCAR(l);
        if (fixnump(e) && xfixnum(e) >= 0 && xfixnum(e) < 256) dc.ccl_valids[xfixnum(e)] = 1;
        else if (consp(e) && fixnump(XCAR(e)) && fixnump(XCDR(e)))
          for (int64_t b = xfixnum(XCAR(e)); b <= xfixnum(XCDR(e)) && b < 256; ++b)
            if (b >= 0) dc.ccl_valids[b] = 1;
      }
      for (int b = 0x80; b < 256; ++b)
        if (dc.ccl_valids[b]) dc.ccl_valids[b] = 2;
    }
  }
  std::copy(coding_priorities, coding_priorities + kNumCategories, env.priorities);
  Coding* und = find_coding(Q<"undecided">);
  env.inhibit_null_byte_detection = truthy(find_symbol_value(Q<"inhibit-null-byte-detection">));
  env.inhibit_iso_escape_detection = truthy(find_symbol_value(Q<"inhibit-iso-escape-detection">));
  env.prefer_utf_8 = false;
  (void)und;
  Value d = detect_coding_system(env, bytes, nchars, highest, 20, Q<"undecided">, Qnil, detect_eol_variant);
  if (found) *found = env.found;
  return d;
}

void mark_coding_roots(Tracer& t) {
  mark_charset_roots(t);
  for (auto& c : codings) {
    t.mark(c.charset_list);
    t.mark(c.iso_initial);
    t.mark(c.iso_request);
    t.mark(c.iso_usage);
    t.mark(c.bom_auto);
    t.mark(c.ccl_decoder); t.mark(c.ccl_encoder);
    t.mark(c.name); t.mark(c.base); t.mark(c.plist); t.mark(c.aliases); t.mark(c.spec_type); t.mark(c.subsidiaries);
  }
}

static Value coding_root_holder = Qnil;

EL_INIT_PRIO(init_coding, 40) {
  // Snapshot: every coding system, the name index, category bindings and
  // priorities. coding_priority & co are staticpro roots (restored
  // generically); mb_cache is rebuilt on demand.
  register_dump_module({"codings",
    [](DumpOut& o) {
      o.u64(codings.size());
      for (auto& c : codings) {
        o.val(c.name); o.val(c.base); o.val(c.plist); o.val(c.aliases); o.val(c.spec_type);
        o.u8(uint8_t(c.type)); o.i64(c.eol);
        o.u8(uint8_t(c.bom | c.big_endian << 1 | c.for_unibyte << 2));
        o.val(c.charset_list); o.val(c.iso_initial); o.val(c.iso_request); o.val(c.iso_usage);
        o.i64(c.iso_flags); o.val(c.bom_auto); o.val(c.subsidiaries);
        o.val(c.ccl_decoder); o.val(c.ccl_encoder);
      }
      o.u64(coding_index.size());
      for (auto& [bits, i] : coding_index) { o.val(Value{bits}); o.u64(i); }
      for (int p : coding_priorities) o.u64(uint64_t(p));
    },
    [](DumpIn& in) {
      codings.clear();
      coding_index.clear();
      mb_cache.clear();
      uint64_t n = in.u64();
      for (uint64_t i = 0; i < n && !in.bad; ++i) {
        Coding c{};
        c.name = in.val(); c.base = in.val(); c.plist = in.val(); c.aliases = in.val(); c.spec_type = in.val();
        c.type = CodingType(in.u8()); c.eol = int8_t(in.i64());
        uint8_t fl = in.u8();
        c.bom = fl & 1; c.big_endian = fl & 2; c.for_unibyte = fl & 4;
        c.charset_list = in.val(); c.iso_initial = in.val(); c.iso_request = in.val(); c.iso_usage = in.val();
        c.iso_flags = in.i64(); c.bom_auto = in.val(); c.subsidiaries = in.val();
        c.ccl_decoder = in.val(); c.ccl_encoder = in.val();
        codings.push_back(c);
      }
      uint64_t ni = in.u64();
      for (uint64_t i = 0; i < ni && !in.bad; ++i) {
        Value sym = in.val();
        coding_index[sym.bits] = size_t(in.u64());
      }
      for (int& p : coding_priorities) p = int(in.u64());
    }});
  staticpro(&coding_priority);
  staticpro(&charset_list_cache);
  staticpro(&charset_list_cache_key);
  for (Value& v : category_coding) { v = Qnil; staticpro(&v); }
  staticpro(&coding_root_holder);
  defvar_lisp("coding-system-list", Qnil);
  defvar_lisp("coding-system-alist", Qnil);
  defvar_lisp("coding-category-list", Qnil);
  update_category_list();
  // coding.c sets these with Fset: bound, but not special variables.
  for (const char* n : kCategoryNames) {
    defvar_lisp(n, Qnil);
    xsymbol(intern(n))->special = false;
  }
  defvar_lisp("last-coding-system-used", Qnil);
  defvar_lisp("last-code-conversion-error", Qnil);
  defvar_lisp("inhibit-eol-conversion", Qnil);
  defvar_lisp("inherit-process-coding-system", Qnil);
  defvar_lisp("file-coding-system-alist", Qnil);
  defvar_lisp("process-coding-system-alist", Qnil);
  defvar_lisp("network-coding-system-alist", Qnil);
  put(Q<"insert-file-contents">, Q<"target-idx">, make_fixnum(0));
  put(Q<"write-region">, Q<"target-idx">, make_fixnum(2));
  put(Q<"call-process">, Q<"target-idx">, make_fixnum(0));
  put(Q<"call-process-region">, Q<"target-idx">, make_fixnum(2));
  put(Q<"start-process">, Q<"target-idx">, make_fixnum(2));
  put(Q<"open-network-stream">, Q<"target-idx">, make_fixnum(3));
  defvar_lisp("locale-coding-system", Q<"utf-8-unix">);
  defvar_lisp("eol-mnemonic-unix", make_string_auto(":"));
  defvar_lisp("eol-mnemonic-dos", make_string_auto("\\"));
  defvar_lisp("eol-mnemonic-mac", make_string_auto("/"));
  defvar_lisp("eol-mnemonic-undecided", make_string_auto(":"));
  defvar_lisp("enable-character-translation", Qt);
  defvar_lisp("standard-translation-table-for-decode", Qnil);
  defvar_lisp("standard-translation-table-for-encode", Qnil);
  defvar_lisp("translation-table-for-input", Qnil);
  defvar_lisp("default-process-coding-system", cons(Q<"utf-8-unix">, Q<"utf-8-unix">));
  defvar_lisp("latin-extra-code-table", make_vector(256, Qnil));
  defvar_lisp("select-safe-coding-system-function", Qnil);
  defvar_lisp("coding-system-require-warning", Qnil);
  defvar_lisp("inhibit-iso-escape-detection", Qnil);
  defvar_lisp("inhibit-null-byte-detection", Qnil);
  defvar_lisp("disable-ascii-optimization", Qnil);
  defvar_lisp("translation-table-vector", make_vector(16, Qnil));
  defvar_lisp("auto-composition-mode", Qt);

  // `no-conversion' and `undecided' exist before mule-conf.el
  // (coding.c syms_of_coding).
  {
    Value args[13];
    for (Value& a : args) a = Qnil;
    args[0] = Q<"no-conversion">;
    args[1] = make_fixnum('=');
    args[2] = Q<"raw-text">;
    args[4] = Qt;
    args[9] = make_fixnum(0);    // coding_arg_default_char
    args[10] = Qt;               // coding_arg_for_unibyte
    args[12] = Q<"unix">;
    args[11] = list({Q<":name">, args[0], Q<":mnemonic">, args[1], Q<":coding-type">, args[2],
                     Q<":ascii-compatible-p">, Qt, Q<":default-char">, args[9], Q<":for-unibyte">, Qt,
                     Q<":docstring">,
                     make_string_auto("Do no conversion.\n\nWhen you visit a file with this coding, the file is "
                                      "read into a\nunibyte buffer as is, thus each byte of a file is "
                                      "treated as a\ncharacter."),
                     Q<":eol-type">, args[12]});
    define_coding(Rest{args, 13});
    args[0] = Q<"undecided">;
    args[1] = make_fixnum('-');
    args[2] = Q<"undecided">;
    args[3] = list1(Q<"ascii">);
    args[10] = Qnil;
    args[12] = Qnil;
    args[11] = list({Q<":name">, args[0], Q<":mnemonic">, args[1], Q<":coding-type">, args[2],
                     Q<":ascii-compatible-p">, Qt, Q<":charset-list">, args[3], Q<":for-unibyte">, Qnil,
                     Q<":docstring">,
                     make_string_auto("No conversion on encoding, automatic conversion on decoding."),
                     Q<":eol-type">, Qnil});
    define_coding(Rest{args, 13});
  }

  // coding systems
  DEFUN("define-coding-system-internal", (Rest a) -> Value { define_coding(a); return Qnil; });
  DEFUN("define-coding-system-alias", (Sym alias, Value base) -> Value {
    Coding& c = check_coding(base);
    size_t idx = size_t(&c - codings.data());
    codings[idx].aliases = funcall_lisp(Q<"append">, {codings[idx].aliases, list1(alias)});
    register_coding_name(alias, idx);
    if (vectorp(c.subsidiaries)) {
      const char* suffix[] = {"-unix", "-dos", "-mac"};
      for (int k = 0; k < 3; ++k) {
        Value sub = intern(std::string(symbol_name(alias)) + suffix[k]);
        Value target = xvector(codings[idx].subsidiaries)->items()[k];
        register_coding_name(sub, coding_index[target.bits]);
      }
    }
    return Qnil;
  });
  DEFUN("coding-system-p", (Value c) -> bool { return nilp(c) || find_coding(c) != nullptr; });
  DEFUN("check-coding-system", (Value c) -> Value {
    if (nilp(c) || find_coding(c)) return c;
    xsignal1(Q<"coding-system-error">, c);
  });
  DEFUN("coding-system-plist", (Value c) -> Value { return check_coding(c).plist; });
  DEFUN("coding-system-put", (Value c, Value prop, Value val) -> Value {
    Coding& cs = check_coding(c);
    Value pl = funcall_lisp(Q<"plist-put">, {cs.plist, prop, val});
    // The plist is shared by the base and its subsidiaries.
    for (Coding& o : codings) if (o.base == cs.base) o.plist = pl;
    return val;
  });
  DEFUN("coding-system-base", (Value c) -> Value {
    if (nilp(c)) return Q<"no-conversion">;
    return check_coding(c).base;
  });
  DEFUN("coding-system-eol-type", (Value c) -> Value {
    if (nilp(c)) return make_fixnum(0);
    Coding* cs = find_coding(c);
    if (!cs) return Qnil;
    if (cs->eol == EOL_DETECT) return cs->subsidiaries;
    return make_fixnum(cs->eol);
  });
  DEFUN("coding-system-type", (Value c) -> Value { return check_coding(c).spec_type; });
  DEFUN("coding-system-aliases", (Value c) -> Value {
    Coding& cs = check_coding(c);
    return funcall_lisp(Q<"copy-sequence">, {cs.aliases});
  });
  DEFUN("coding-system-priority-list", (Opt<Value> highest) -> Value {
    // coding.c: the coding systems bound to the categories, in priority
    // order.
    Value val = Qnil;
    for (int i = 0; i < kNumCategories; ++i) {
      Value cs = category_coding[coding_priorities[i]];
      if (nilp(cs)) continue;
      Coding* c = find_coding(cs);
      Value base = c ? c->base : cs;
      if (highest && !nilp(*highest)) return base;
      val = cons(base, val);
    }
    return nreverse_list(val);
  });
  DEFUN("set-coding-system-priority", (Rest cs) -> Value {
    // coding.c Fset_coding_system_priority: move the categories of CS to
    // the front (in order) and bind each to its coding system.
    bool changed[kNumCategories] = {};
    int prios[kNumCategories];
    int j = 0;
    for (int64_t i = 0; i < cs.n; ++i) {
      Coding& c = check_coding(cs[i]);
      Value cat = Qnil;
      for (Value l = c.plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
        if (XCAR(l) == Q<":category">) cat = XCAR(XCDR(l));
      int ci = category_index(cat);
      if (ci < 0 || changed[ci]) continue;
      changed[ci] = true;
      prios[j++] = ci;
      category_coding[ci] = c.base;
      set_default(cat, cs[i]);
    }
    for (int i = 0; i < kNumCategories; ++i) {
      int ci = coding_priorities[i];
      if (!changed[ci]) prios[j++] = ci;
    }
    std::copy(prios, prios + kNumCategories, coding_priorities);
    update_category_list();
    Value l = Qnil;
    for (int64_t i = cs.n; i-- > 0;) l = cons(check_coding(cs[i]).base, l);
    coding_priority = l;
    return Qnil;
  });
  DEFUN("set-safe-terminal-coding-system-internal", (Value c) -> Value { return Qnil; });
  DEFUN("set-terminal-coding-system-internal", (Value c, Opt<Value> term) -> Value { return Qnil; });
  DEFUN("set-keyboard-coding-system-internal", (Value c, Opt<Value> term) -> Value { return Qnil; });
  DEFUN("terminal-coding-system", (Opt<Value> term) -> Value { return Q<"utf-8-unix">; });
  DEFUN("keyboard-coding-system", (Opt<Value> term) -> Value { return Q<"utf-8-unix">; });
  DEFUN("find-operation-coding-system", (Value operation, Rest rest) -> Value {
    Value target_idx = symbolp(operation) ? get(operation, Q<"target-idx">) : Qnil;
    if (!fixnump(target_idx) || xfixnum(target_idx) < 0) error("Invalid first argument");
    if (rest.n <= xfixnum(target_idx))
      error("Too few arguments for operation `%s'", std::string(symbol_name(operation)).c_str());
    Value target = rest[xfixnum(target_idx)];
    bool ifc = operation == Q<"insert-file-contents">;
    bool net = operation == Q<"open-network-stream">;
    if (!(stringp(target) || (ifc && consp(target) && stringp(XCAR(target)) && pvecp(XCDR(target), PVec::Buffer)) ||
          (net && (fixnump(target) || target == Qt))))
      error("Invalid argument %lld of operation `%s'", (long long)(xfixnum(target_idx) + 1),
            std::string(symbol_name(operation)).c_str());
    if (consp(target)) target = XCAR(target);
    Value chain = find_symbol_value(ifc || operation == Q<"write-region"> ? Q<"file-coding-system-alist">
                                    : net ? Q<"network-coding-system-alist">
                                          : Q<"process-coding-system-alist">);
    for (; consp(chain); chain = XCDR(chain)) {
      Value elt = XCAR(chain);
      if (!consp(elt)) continue;
      bool match = (stringp(target) && stringp(XCAR(elt)) &&
                    !nilp(funcall_lisp(Q<"string-match">, {XCAR(elt), target, Qnil, Qt}))) ||
                   (fixnump(target) && target == XCAR(elt));
      if (!match) continue;
      Value val = XCDR(elt);
      if (consp(val)) return val;
      if (!symbolp(val)) return Qnil;
      if (find_coding(val)) return cons(val, val);
      if (!nilp(funcall_lisp(Q<"fboundp">, {val}))) {
        Value all = Qnil;
        for (int64_t i = rest.n; i-- > 0;) all = cons(rest[i], all);
        val = funcall_lisp(val, {cons(operation, all)});
        if (consp(val)) return val;
        if (symbolp(val) && find_coding(val)) return cons(val, val);
      }
      return Qnil;
    }
    return Qnil;
  });
  DEFUN("detect-coding-string", (Str s, Opt<Value> highest) -> Value {
    String* st = xstring(s.value());
    return detect_with(std::string_view(reinterpret_cast<const char*>(st->data), size_t(st->nbytes())),
                       size_t(st->multibyte() ? st->size : st->nbytes()), highest && !nilp(*highest));
  });
  DEFUN("detect-coding-region", (Value a, Value b, Opt<Value> highest) -> Value {
    Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
    std::string raw = bytes_of(s);
    return detect_with(raw, raw.size(), highest && !nilp(*highest));
  });
  // coding.c: t if the text is all ASCII (or unibyte), else the base coding
  // systems (not in EXCLUDE) that can encode every non-ASCII char, in
  // coding-system-list order, followed by raw-text and no-conversion.
  DEFUN("find-coding-systems-region-internal", (Value a, Value b, Opt<Value> exclude) -> Value {
    std::vector<int64_t> chars;
    bool collected = false;
    if (stringp(a)) {
      if (!xstring(a)->multibyte() || xstring(a)->size == xstring(a)->size_byte) return Qt;
      chars = string_to_chars(a);
    } else {
      if (nilp(find_symbol_value(Q<"enable-multibyte-characters">))) return Qt;
      BufferObj* buf = native_of<BufferObj>(current_buffer_value());
      int64_t from = position_arg(a), to = position_arg(b);
      if (from > to) std::swap(from, to);
      if (from >= buf->begv && to <= buf->zv) {
        // The text itself, each different character once: a save looked at a
        // copy of the whole file, as 8 bytes a character, sorted.
        std::vector<uint64_t> bmp(1024, 0);
        std::vector<int64_t> rest;
        if (!buf->text.thin()) buf->text.each(size_t(from - 1), size_t(to - from), [&](const auto* t, size_t n) {
          for (size_t i = 0; i < n;) {
            while (i + 16 <= n) {   // ASCII, sixteen at a step
              char32_t any = 0;
              for (size_t k = 0; k < 16; ++k) any |= t[i + k];
              if (any >= 0x80) break;
              i += 16;
            }
            for (const size_t end = std::min(i + 16, n); i < end; ++i) {
              const char32_t c = char32_t(t[i]);
              if (c < 0x80) continue;
              if (c < 0x10000) bmp[c >> 6] |= uint64_t(1) << (c & 63);
              else if (rest.empty() || rest.back() != int64_t(c)) rest.push_back(int64_t(c));
            }
          }
        });
        for (int64_t c = 0x80; c < 0x10000; ++c)
          if ((bmp[size_t(c) >> 6] >> (c & 63)) & 1) chars.push_back(c);
        std::sort(rest.begin(), rest.end());
        rest.erase(std::unique(rest.begin(), rest.end()), rest.end());
        chars.insert(chars.end(), rest.begin(), rest.end());
        if (chars.empty()) return Qt;
        collected = true;
      } else {
        Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
        if (xstring(s)->size == xstring(s)->size_byte) return Qt;
        chars = string_to_chars(s);
      }
    }
    if (!collected) {
      std::sort(chars.begin(), chars.end());
      chars.erase(std::unique(chars.begin(), chars.end()), chars.end());
      std::erase_if(chars, [](int64_t c) { return c < 0x80; });
    }
    Value ex = exclude.value_or(Qnil);
    std::vector<Value> safe;
    for (Value l = default_value(Q<"coding-system-list">); consp(l); l = XCDR(l)) {
      Value name = XCAR(l);
      if (!nilp(ex) && !nilp(memq_value(name, ex))) continue;
      Coding* c = find_coding(name);
      if (!c || !(c->base == name)) continue;
      bool ok = true;
      for (int64_t ch : chars)
        if (!coding_can_encode(*c, ch)) { ok = false; break; }
      if (ok) safe.push_back(name);
    }
    Value out = list2(Q<"raw-text">, Q<"no-conversion">);
    for (size_t i = safe.size(); i-- > 0;) out = cons(safe[i], out);
    return out;
  });
  DEFUN("check-coding-systems-region", (Value a, Value b, Value cs) -> Value {
    // Per coding system, the positions of characters it can't encode.
    std::vector<int64_t> chars;
    int64_t base;
    if (stringp(a)) {
      chars = string_to_chars(a);
      base = 0;
    } else {
      Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
      chars = string_to_chars(s);
      int64_t from = position_arg(a), to = position_arg(b);
      base = std::min(from, to);
    }
    Value result = Qnil;
    for (Value l = cs; consp(l); l = XCDR(l)) {
      Coding& c = check_coding(XCAR(l));
      Value positions = Qnil;
      for (size_t i = chars.size(); i-- > 0;)
        if (!coding_can_encode(c, chars[i])) positions = cons(make_fixnum(base + int64_t(i)), positions);
      if (!nilp(positions)) result = cons(cons(XCAR(l), positions), result);
    }
    return nreverse_list(result);
  });
  DEFUN("unencodable-char-position", (Value a, Value b, Value cs, Opt<Value> count, Opt<Value> str) -> Value {
    Coding& c = check_coding(cs);
    std::vector<int64_t> chars;
    int64_t base;
    if (str && stringp(*str)) {
      chars = string_to_chars(*str);
      int64_t from = position_arg(a), to = position_arg(b);
      if (to > int64_t(chars.size())) to = int64_t(chars.size());
      chars = std::vector<int64_t>(chars.begin() + from, chars.begin() + std::max(from, to));
      base = from;
    } else {
      int64_t from = position_arg(a), to = position_arg(b);
      if (from > to) std::swap(from, to);
      chars = string_to_chars(funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(from), make_fixnum(to)}));
      base = from;
    }
    int64_t want = count && fixnump(*count) ? xfixnum(*count) : 0;
    Value out = Qnil;
    int64_t n = 0;
    for (size_t i = 0; i < chars.size(); ++i)
      if (!coding_can_encode(c, chars[i])) {
        if (want == 0) return make_fixnum(base + int64_t(i));
        out = cons(make_fixnum(base + int64_t(i)), out);
        if (++n >= want) break;
      }
    return nreverse_list(out);
  });
  DEFUN("decode-coding-string", (Value s, Value coding, Opt<Value> nocopy, Opt<Value> buffer) -> Value {
    check_string(s);
    bool to_buffer = buffer && !nilp(*buffer);
    if (nilp(coding) && !to_buffer) {
      set_internal(Q<"last-coding-system-used">, Q<"no-conversion">);
      return nocopy ? s : funcall_lisp(Q<"copy-sequence">, {s});
    }
    Coding& c = check_coding(coding);
    if (!to_buffer && ascii_identity(s, c, false)) {
      set_internal(Q<"last-coding-system-used">, nilp(coding) ? Q<"no-conversion"> : coding);
      return nocopy ? s : make_string(xstring(s)->sv(), true);
    }
    Value used;
    Value r = decode_bytes(bytes_of(s), c, &used);
    // coding.c decode_coding_object: a :for-unibyte coding produces a
    // unibyte string (dst_multibyte = !CODING_FOR_UNIBYTE).
    if (!to_buffer && c.for_unibyte && stringp(r) && xstring(r)->multibyte())
      r = funcall_lisp(Q<"string-to-unibyte">, {r});
    // coding.c: an alias has its own id, so last-coding-system-used names
    // the alias when decoding didn't settle on something else.
    if (used == c.name && symbolp(coding)) used = coding;
    set_internal(Q<"last-coding-system-used">, used);
    if (buffer && !nilp(*buffer)) {
      // Insert at point of BUFFER; point stays before the inserted text.
      Value saved = current_buffer_value();
      if (!(*buffer == Qt)) funcall_lisp(Q<"set-buffer">, {*buffer});
      Value pt = funcall_lisp(Q<"point">, {});
      funcall_lisp(Q<"insert">, {r});
      funcall_lisp(Q<"goto-char">, {pt});
      funcall_lisp(Q<"set-buffer">, {saved});
      return make_fixnum(xstring(r)->size);
    }
    return r;
  });
  DEFUN("encode-coding-string", (Value s, Value coding, Opt<Value> nocopy, Opt<Value> buffer) -> Value {
    check_string(s);
    bool to_buffer = buffer && !nilp(*buffer);
    if (nilp(coding) && !to_buffer) {
      set_internal(Q<"last-coding-system-used">, Q<"no-conversion">);
      return nocopy ? s : funcall_lisp(Q<"copy-sequence">, {s});
    }
    Value r = s;
    if (!nilp(coding) && !to_buffer && ascii_identity(s, check_coding(coding), true)) {
      set_internal(Q<"last-coding-system-used">, coding);
      return nocopy ? s : make_string(xstring(s)->sv(), false);
    }
    if (!nilp(coding)) {
      Coding& c = check_coding(coding);
      Value used;
      r = encode_chars(s, c, &used);
      set_internal(Q<"last-coding-system-used">, used);
    }
    if (buffer && !nilp(*buffer)) {
      Value saved = current_buffer_value();
      if (!(*buffer == Qt)) funcall_lisp(Q<"set-buffer">, {*buffer});
      Value pt = funcall_lisp(Q<"point">, {});
      funcall_lisp(Q<"insert">, {r});
      funcall_lisp(Q<"goto-char">, {pt});
      funcall_lisp(Q<"set-buffer">, {saved});
      return make_fixnum(xstring(r)->size);
    }
    return r;
  });
  // Replace [A, B) with the converted text R; point keeps its place relative
  // to the unchanged text (code_conversion_restore).
  auto replace_region = [](Value a, Value b, Value r) {
    int64_t from = position_arg(a), to = position_arg(b);
    if (from > to) std::swap(from, to);
    int64_t pt = xfixnum(funcall_lisp(Q<"point">, {}));
    funcall_lisp(Q<"delete-region">, {make_fixnum(from), make_fixnum(to)});
    funcall_lisp(Q<"goto-char">, {make_fixnum(from)});
    funcall_lisp(Q<"insert">, {r});
    int64_t delta = xstring(r)->size - (to - from);
    int64_t np = pt >= to ? pt + delta : pt > from ? from : pt;
    funcall_lisp(Q<"goto-char">, {make_fixnum(np)});
  };
  static decltype(replace_region) replace_region_fn = replace_region;
  DEFUN("decode-coding-region", (Value a, Value b, Value coding, Opt<Value> dest) -> Value {
    Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
    if (dest && !nilp(*dest)) return funcall_lisp(Q<"decode-coding-string">, {s, coding, Qnil, *dest == Qt ? Qnil : *dest});
    Value r = funcall_lisp(Q<"decode-coding-string">, {s, coding});
    // coding.c decode_coding_object: decoding into a unibyte buffer stores
    // the decoded text's internal (multibyte) byte sequence.
    if (!current_buffer()->multibyte && stringp(r) && xstring(r)->multibyte()) {
      GcRoot kr(r);
      Value props = funcall_lisp(Q<"object-intervals">, {r});
      GcRoot kp(props);
      std::string_view bytes = xstring(r)->sv();
      Value u = make_string(std::string(bytes), false);
      // Emacs leaves the text properties at the character offsets.
      for (Value l = props; consp(l); l = XCDR(l)) {
        Value iv = XCAR(l);
        Value pl = car(cdr(cdr(iv)));
        if (!nilp(pl)) funcall_lisp(Q<"set-text-properties">, {car(iv), car(cdr(iv)), pl, u});
      }
      r = u;
    }
    replace_region_fn(a, b, r);
    return Qnil;
  });
  DEFUN("encode-coding-region", (Value a, Value b, Value coding, Opt<Value> dest) -> Value {
    // The region's `charset' text properties guide iso-2022/emacs-mule.
    Value s = funcall_lisp(Q<"buffer-substring">, {a, b});
    if (dest && !nilp(*dest)) return funcall_lisp(Q<"encode-coding-string">, {s, coding, Qnil, *dest == Qt ? Qnil : *dest});
    Value r = funcall_lisp(Q<"encode-coding-string">, {s, coding});
    replace_region_fn(a, b, funcall_lisp(Q<"string-to-multibyte">, {r}));
    return Qnil;
  });
  DEFUN("decode-sjis-char", (Value c) -> Value { return Qnil; });
  DEFUN("encode-sjis-char", (Value c) -> Value { return Qnil; });
  DEFUN("decode-big5-char", (Value c) -> Value { return Qnil; });
  DEFUN("encode-big5-char", (Value c) -> Value { return Qnil; });
  DEFUN("internal-decode-string-utf-8", (Str s, Rest r) -> Value {
    bool na;
    return make_string(bytes_to_multibyte(bytes_of(s), &na), true);
  });
  DEFUN("string-to-unibyte-placeholder", () -> Value { return Qnil; });

  // hashing / base64
  DEFUN("secure-hash-algorithms", () -> Value {
    return list({Q<"md5">, Q<"sha1">, Q<"sha224">, Q<"sha256">, Q<"sha384">, Q<"sha512">, Q<"sha3-224">,
                 Q<"sha3-256">, Q<"sha3-384">, Q<"sha3-512">});
  });
  DEFUN("secure-hash", (Value alg, Value object, Opt<Value> start, Opt<Value> end, Opt<Value> binary) -> Value {
    return hex_or_binary(digest(alg, object_bytes(object, start.value_or(Qnil), end.value_or(Qnil))), bool(binary));
  });
  DEFUN("md5", (Value object, Opt<Value> start, Opt<Value> end, Opt<Value> coding, Opt<Value> noerror) -> Value {
    return hex_or_binary(digest(Q<"md5">, object_bytes(object, start.value_or(Qnil), end.value_or(Qnil))), false);
  });
  DEFUN("buffer-hash", (Opt<Value> buf) -> Value {
    return hex_or_binary(digest(Q<"sha1">, object_bytes(buf.value_or(Qnil), Qnil, Qnil)), false);
  });
  DEFUN("buffer-line-statistics", (Opt<Value> buf) -> Value {
    BufferObj* b = buf ? as<BufferObj>(*buf).ptr() : current_buffer();
    int64_t lines = 0, longest = 0, cur = 0, total = 0;
    // fns.c Fbuffer_line_statistics: line lengths are in bytes.
    auto nbytes = [&](char32_t c) -> int64_t {
      if (!b->multibyte) return 1;
      std::string tmp;
      append_char(tmp, int64_t(c));
      return int64_t(tmp.size());
    };
    for (size_t i = 0, n = b->text.size(); i < n; ++i) {
      const char32_t c = b->text[i];
      if (c == U'\n') { ++lines; longest = std::max(longest, cur); total += cur; cur = 0; }
      else cur += c < 0x80 ? 1 : nbytes(c);
    }
    if (cur) { ++lines; longest = std::max(longest, cur); total += cur; }
    return list3(make_fixnum(lines), make_fixnum(longest), make_float(lines ? double(total) / double(lines) : 0.0));
  });
  DEFUN("base64-encode-string", (Str s, Opt<Value> nolb) -> Value {
    return make_string(base64_encode(unibyte_bytes(s, "encode"), !nolb, false, true), false);
  });
  DEFUN("base64url-encode-string", (Str s, Opt<Value> nopad) -> Value {
    return make_string(base64_encode(unibyte_bytes(s, "encode"), false, true, !nopad), false);
  });
  DEFUN("base64-decode-string", (Str s, Opt<Value> url, Opt<Value> ignore) -> Value {
    std::string out;
    if (!base64_decode(unibyte_bytes(s, "decode"), bool(url), bool(ignore), &out)) error("Invalid base64 data");
    return make_string(out, false);
  });
  DEFUN("base64-encode-region", (Value a, Value b, Opt<Value> nolb) -> int64_t {
    Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
    std::string enc = base64_encode(unibyte_bytes(s, "encode"), !nolb, false, true);
    funcall_lisp(Q<"delete-region">, {a, b});
    funcall_lisp(Q<"goto-char">, {a});
    funcall_lisp(Q<"insert">, {make_string(enc, false)});
    return int64_t(enc.size());
  });
  DEFUN("base64url-encode-region", (Value a, Value b, Opt<Value> nopad) -> int64_t {
    Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
    std::string enc = base64_encode(unibyte_bytes(s, "encode"), false, true, !nopad);
    funcall_lisp(Q<"delete-region">, {a, b});
    funcall_lisp(Q<"goto-char">, {a});
    funcall_lisp(Q<"insert">, {make_string(enc, false)});
    return int64_t(enc.size());
  });
  DEFUN("base64-decode-region", (Value a, Value b, Opt<Value> url, Opt<Value> ignore) -> int64_t {
    Value s = funcall_lisp(Q<"buffer-substring-no-properties">, {a, b});
    std::string out;
    if (!base64_decode(unibyte_bytes(s, "decode"), bool(url), bool(ignore), &out)) error("Invalid base64 data");
    funcall_lisp(Q<"delete-region">, {a, b});
    funcall_lisp(Q<"goto-char">, {a});
    std::string mb;
    for (unsigned char c : out) {
      if (c < 0x80) mb.push_back(char(c));
      else append_char(mb, byte8_to_char(c));
    }
    funcall_lisp(Q<"insert">, {make_string(mb, true)});
    return int64_t(out.size());
  });
}

}  // namespace el
