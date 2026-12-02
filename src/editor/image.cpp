// editor/image.cpp — the display-independent part of image.c: image type
// table, image spec validation (parse_image_spec and the per-type *_image_p
// predicates, including in-memory XBM header parsing), imagep,
// init-image-library, and the frame-dependent primitives (image-size,
// image-mask-p, image-metadata, clear-image-cache, image-flush,
// image-transforms-p, image-cache-size), which signal on text frames like
// Emacs and otherwise ask the host (elispp::Host::image_query) — decoding
// and caching pixels is the display's job.
#include <cstring>
#include "elispp/elispp.hpp"
#include "host/frame.hpp"
#include "prims/defun.hpp"

namespace el {

namespace {

enum ValueType {
  DONT_CHECK, STRING_V, STRING_OR_NIL, SYMBOL_V, POSITIVE_INTEGER, NON_NEGATIVE_INTEGER_OR_PAIR,
  NON_NEGATIVE_INTEGER, ASCENT_V, INTEGER_V, FUNCTION_V, NUMBER_V, BOOL_V
};
struct Keyword {
  const char* name;
  ValueType type;
  bool mandatory;
};
struct Parsed {
  bool count = false;
  Value value = Qnil;
};

// Keyword lists shared by the file-based formats (png/jpeg/tiff/gif/webp).
#define COMMON_KW                                                                               \
  {":ascent", ASCENT_V, false}, {":margin", NON_NEGATIVE_INTEGER_OR_PAIR, false},              \
      {":relief", INTEGER_V, false}, {":heuristic-mask", DONT_CHECK, false}, {":mask", DONT_CHECK, false}

const std::vector<Keyword> xbm_format = {
    {":type", SYMBOL_V, true}, {":file", STRING_V, false}, {":width", POSITIVE_INTEGER, false},
    {":height", POSITIVE_INTEGER, false}, {":stride", POSITIVE_INTEGER, false}, {":data", DONT_CHECK, false},
    {":foreground", STRING_OR_NIL, false}, {":background", STRING_OR_NIL, false},
    {":ascent", ASCENT_V, false}, {":margin", NON_NEGATIVE_INTEGER_OR_PAIR, false}, {":relief", INTEGER_V, false},
    {":conversion", DONT_CHECK, false}, {":heuristic-mask", DONT_CHECK, false}, {":mask", DONT_CHECK, false},
    {":data-width", POSITIVE_INTEGER, false}, {":data-height", POSITIVE_INTEGER, false}};
enum { XBM_TYPE, XBM_FILE, XBM_WIDTH, XBM_HEIGHT, XBM_STRIDE, XBM_DATA, XBM_DATA_WIDTH = 14, XBM_DATA_HEIGHT };

const std::vector<Keyword> pbm_format = {
    {":type", SYMBOL_V, true}, {":file", STRING_V, false}, {":data", STRING_V, false}, {":ascent", ASCENT_V, false},
    {":margin", NON_NEGATIVE_INTEGER_OR_PAIR, false}, {":relief", INTEGER_V, false},
    {":conversion", DONT_CHECK, false}, {":heuristic-mask", DONT_CHECK, false}, {":mask", DONT_CHECK, false},
    {":foreground", STRING_OR_NIL, false}, {":background", STRING_OR_NIL, false}};
const std::vector<Keyword> png_format = {
    {":type", SYMBOL_V, true}, {":data", STRING_V, false}, {":file", STRING_V, false}, COMMON_KW,
    {":conversion", DONT_CHECK, false}, {":background", STRING_OR_NIL, false}};
const std::vector<Keyword> jpeg_format = {
    {":type", SYMBOL_V, true}, {":data", STRING_V, false}, {":file", STRING_V, false}, COMMON_KW,
    {":conversions", DONT_CHECK, false}, {":background", STRING_OR_NIL, false}};
const std::vector<Keyword> tiff_format = {
    {":type", SYMBOL_V, true}, {":data", STRING_V, false}, {":file", STRING_V, false}, COMMON_KW,
    {":conversions", DONT_CHECK, false}, {":background", STRING_OR_NIL, false},
    {":index", NON_NEGATIVE_INTEGER, false}};
const std::vector<Keyword> gif_format = {
    {":type", SYMBOL_V, true}, {":data", STRING_V, false}, {":file", STRING_V, false}, COMMON_KW,
    {":conversion", DONT_CHECK, false}, {":index", NON_NEGATIVE_INTEGER, false},
    {":background", STRING_OR_NIL, false}};
const std::vector<Keyword>& webp_format = gif_format;
const std::vector<Keyword> xpm_format = {
    {":type", SYMBOL_V, true}, {":file", STRING_V, false}, {":data", STRING_V, false}, COMMON_KW,
    {":conversion", DONT_CHECK, false}, {":color-symbols", DONT_CHECK, false},
    {":background", STRING_OR_NIL, false}};
const std::vector<Keyword> svg_format = {
    {":type", SYMBOL_V, true}, {":data", STRING_V, false}, {":file", STRING_V, false},
    {":base-uri", STRING_V, false}, {":css", STRING_V, false}, COMMON_KW, {":conversion", DONT_CHECK, false},
    {":foreground", STRING_OR_NIL, false}, {":background", STRING_OR_NIL, false}};

bool ranged_fixnum(Value v, int64_t lo, int64_t hi) { return fixnump(v) && xfixnum(v) >= lo && xfixnum(v) <= hi; }

bool imagep_shape(Value spec) { return consp(spec) && XCAR(spec) == Q<"image">; }

// image.c parse_image_spec.
bool parse_image_spec(Value spec, const std::vector<Keyword>& kws, std::vector<Parsed>& out, Value type) {
  out.assign(kws.size(), Parsed{});
  if (!imagep_shape(spec)) return false;
  Value plist = XCDR(spec);
  for (; consp(plist); plist = XCDR(plist)) {
    Value key = XCAR(plist);
    plist = XCDR(plist);
    if (!symbolp(key)) return false;
    if (!consp(plist)) return false;
    Value value = XCAR(plist);
    size_t i = 0;
    for (; i < kws.size(); ++i)
      if (symbol_name(key) == kws[i].name) break;
    if (i < kws.size()) {
      out[i].value = value;
      if (out[i].count) return false;
      out[i].count = true;
      switch (kws[i].type) {
        case STRING_V: if (!stringp(value)) return false; break;
        case STRING_OR_NIL: if (!stringp(value) && !nilp(value)) return false; break;
        case SYMBOL_V: if (!symbolp(value)) return false; break;
        case POSITIVE_INTEGER: if (!ranged_fixnum(value, 1, INT32_MAX)) return false; break;
        case NON_NEGATIVE_INTEGER_OR_PAIR:
          if (ranged_fixnum(value, 0, INT32_MAX)) break;
          if (consp(value) && ranged_fixnum(XCAR(value), 0, INT32_MAX) && ranged_fixnum(XCDR(value), 0, INT32_MAX))
            break;
          return false;
        case ASCENT_V:
          if (value == Q<"center"> || ranged_fixnum(value, 0, 100)) break;
          return false;
        case NON_NEGATIVE_INTEGER: if (!fixnump(value) || xfixnum(value) < 0) return false; break;
        case DONT_CHECK: break;
        case FUNCTION_V:
          if (nilp(funcall_lisp(Q<"functionp">, {value}))) return false;
          break;
        case NUMBER_V: if (!fixnump(value) && !floatp(value) && !bignump(value)) return false; break;
        case INTEGER_V: if (!ranged_fixnum(value, INT32_MIN, INT32_MAX)) return false; break;
        case BOOL_V: if (!nilp(value) && value != Qt) return false; break;
      }
      if (key == Q<":type"> && !(type == value || value == Q<"native-image">)) return false;
    }
    if (nilp(XCDR(plist))) {
      for (size_t j = 0; j < kws.size(); ++j)
        if (kws[j].mandatory && !out[j].count) return false;
      return true;
    }
  }
  return false;
}

// image.c check_image_size with an unknown frame (1024x1024 for float limits).
bool check_image_size(int64_t w, int64_t h) {
  if (w <= 0 || h <= 0) return false;
  Value m = find_symbol_value(Q<"max-image-size">);
  if (fixnump(m)) return w <= xfixnum(m) && h <= xfixnum(m);
  if (floatp(m)) return w <= xfloat(m) * 1024 && h <= xfloat(m) * 1024;
  return true;
}

// image.c xbm_scan / xbm_read_bitmap_data (header only: DATA == NULL).
enum { XBM_TK_IDENT = 256, XBM_TK_NUMBER, XBM_TK_OVERFLOW };
int xbm_scan(const char** s, const char* end, std::string& sval, int64_t* ival) {
  unsigned char c = 0;
  for (;;) {
    while (*s < end && (c = static_cast<unsigned char>(*(*s)++), std::isspace(c))) {}
    if (*s >= end) return 0;
    if (std::isdigit(c)) {
      int64_t value = 0;
      bool overflow = false;
      auto bump = [&](int64_t base, int d) { value = value * base + d; if (value > INT32_MAX) overflow = true; };
      if (c == '0' && *s < end) {
        c = static_cast<unsigned char>(*(*s)++);
        if (c == 'x' || c == 'X') {
          while (*s < end) {
            c = static_cast<unsigned char>(*(*s)++);
            int d = std::isxdigit(c) ? (std::isdigit(c) ? c - '0' : (std::tolower(c) - 'a' + 10)) : -1;
            if (d < 0) break;
            bump(16, d);
          }
        } else if ('0' <= c && c <= '7') {
          value = c - '0';
          while (*s < end && (c = static_cast<unsigned char>(*(*s)++), '0' <= c && c <= '7')) bump(8, c - '0');
        }
      } else {
        value = c - '0';
        while (*s < end && (c = static_cast<unsigned char>(*(*s)++), std::isdigit(c))) bump(10, c - '0');
      }
      if (*s < end) *s = *s - 1;
      *ival = value;
      return overflow ? XBM_TK_OVERFLOW : XBM_TK_NUMBER;
    }
    if (std::isalpha(c) || c == '_') {
      sval.assign(1, char(c));
      while (*s < end && (c = static_cast<unsigned char>(*(*s)++), std::isalnum(c) || c == '_')) sval.push_back(char(c));
      if (*s < end) *s = *s - 1;
      return XBM_TK_IDENT;
    }
    if (c == '/' && *s < end && **s == '*') {
      ++*s;
      while (*s < end && **s && (**s != '*' || (*s + 1 < end && *(*s + 1) != '/'))) ++*s;
      if (*s < end && **s) { *s += 2; continue; }
    }
    return c;
  }
}

bool xbm_header_ok(std::string_view contents) {
  const char* s = contents.data();
  const char* end = s + contents.size();
  std::string buffer;
  int64_t value = 0, width = -1, height = -1;
  int la = xbm_scan(&s, end, buffer, &value);
  auto match = [&] { la = xbm_scan(&s, end, buffer, &value); };
  while (la == '#') {
    match();
    if (!(la == XBM_TK_IDENT && buffer == "define")) return false;
    match();
    if (la != XBM_TK_IDENT) return false;
    match();
    if (la == XBM_TK_NUMBER) {
      size_t u = buffer.rfind('_');
      std::string q = u == std::string::npos ? buffer : buffer.substr(u + 1);
      if (q == "width") width = value;
      else if (q == "height") height = value;
    }
    if (la != XBM_TK_NUMBER) return false;
    match();
  }
  return check_image_size(width, height);
}

bool xbm_image_p(Value object) {
  std::vector<Parsed> kw;
  if (!parse_image_spec(object, xbm_format, kw, Q<"xbm">)) return false;
  if (kw[XBM_FILE].count) return !kw[XBM_DATA].count;
  if (kw[XBM_DATA].count && stringp(kw[XBM_DATA].value) && xbm_header_ok(xstring(kw[XBM_DATA].value)->sv()))
    return true;   // an in-memory XBM file
  if (!kw[XBM_DATA_WIDTH].count || !kw[XBM_DATA_HEIGHT].count || !kw[XBM_DATA].count) return false;
  Value data = kw[XBM_DATA].value;
  int64_t width = xfixnum(kw[XBM_DATA_WIDTH].value), height = xfixnum(kw[XBM_DATA_HEIGHT].value);
  int64_t stride = kw[XBM_STRIDE].count ? xfixnum(kw[XBM_STRIDE].value) : width;
  auto schars = [](Value s) { return xfixnum(funcall_lisp(Q<"length">, {s})); };
  if (vectorp(data)) {
    if (int64_t(xvector(data)->size) < height) return false;
    for (int64_t i = 0; i < height; ++i) {
      Value elt = xvector(data)->items()[i];
      if (stringp(elt)) {
        if (schars(elt) < stride / 8) return false;
      } else if (pvecp(elt, PVec::BoolVector)) {
        if (schars(elt) < width) return false;
      } else {
        return false;
      }
    }
  } else if (stringp(data)) {
    if (schars(data) < stride / 8 * height) return false;
  } else if (pvecp(data, PVec::BoolVector)) {
    if (height > 1 && stride != (width + 7) / 8 * 8) return false;
    if (schars(data) / height < stride) return false;
  } else {
    return false;
  }
  return true;
}

bool one_source(const std::vector<Keyword>& fmt, Value object, Value type) {
  std::vector<Parsed> kw;
  if (!parse_image_spec(object, fmt, kw, type)) return false;
  auto idx = [&](const char* n) {
    for (size_t i = 0; i < fmt.size(); ++i)
      if (std::strcmp(fmt[i].name, n) == 0) return i;
    return size_t(0);
  };
  return int(kw[idx(":file")].count) + int(kw[idx(":data")].count) == 1;
}

bool xpm_image_p(Value object) {
  std::vector<Parsed> kw;
  if (!parse_image_spec(object, xpm_format, kw, Q<"xpm">)) return false;
  if (int(kw[1].count) + int(kw[2].count) != 1) return false;   // :file, :data
  if (!kw[9].count) return true;                                // :color-symbols
  Value cs = kw[9].value;
  for (; consp(cs); cs = XCDR(cs)) {
    Value sym = XCAR(cs);
    if (!consp(sym) || !stringp(XCAR(sym)) || !stringp(XCDR(sym))) break;
  }
  return nilp(cs);
}

// image.c image_types (this build: svg webp png gif tiff jpeg xpm xbm pbm).
struct ImageType {
  const char* name;
  bool (*valid_p)(Value);
};
const ImageType image_types[] = {
    {"svg", [](Value o) { return one_source(svg_format, o, Q<"svg">); }},
    {"png", [](Value o) { return one_source(png_format, o, Q<"png">); }},
    {"gif", [](Value o) { return one_source(gif_format, o, Q<"gif">); }},
    {"tiff", [](Value o) { return one_source(tiff_format, o, Q<"tiff">); }},
    {"jpeg", [](Value o) { return one_source(jpeg_format, o, Q<"jpeg">); }},
    {"xpm", xpm_image_p},
    {"webp", [](Value o) { return one_source(webp_format, o, Q<"webp">); }},
    {"xbm", xbm_image_p},
    {"pbm", [](Value o) { return one_source(pbm_format, o, Q<"pbm">); }},
};

const ImageType* lookup_image_type(Value type) {
  if (!symbolp(type)) return nullptr;
  for (auto& t : image_types)
    if (symbol_name(type) == t.name) return &t;
  return nullptr;
}

// image.c valid_image_p.
bool valid_image_p(Value object) {
  if (!imagep_shape(object)) return false;
  for (Value tail = XCDR(object); consp(tail);) {
    if (XCAR(tail) == Q<":type">) {
      tail = XCDR(tail);
      if (consp(tail))
        if (const ImageType* t = lookup_image_type(XCAR(tail))) return t->valid_p(object);
      break;
    }
    tail = XCDR(tail);
    if (!consp(tail)) return false;
    tail = XCDR(tail);
  }
  return false;
}

// frame.c decode_window_system_frame.
Value window_system_frame(Value frame) {
  Value f = nilp(frame) ? funcall_lisp(Q<"selected-frame">, {}) : frame;
  FrameObj* fr = live_frame(f);
  if ((fr->kind == Qt || nilp(fr->kind)) && !elispp::host().text_frames_show_images())
    error("Window system frame should be used");
  return f;
}

Value host_query(const char* op, Value spec, Value frame, Value arg) {
  return elispp::host().image_query(intern(op), spec, frame, arg);
}

}  // namespace

EL_INIT(init_image) {
  DEFUN("imagep", (Value spec) -> bool { return valid_image_p(spec); });
  DEFUN("init-image-library", (Value type) -> bool { return lookup_image_type(type) != nullptr; });
  DEFUN("image-size", (Value spec, Opt<Value> pixels, Opt<Value> frame) -> Value {
    if (!valid_image_p(spec)) error("Invalid image specification");
    Value f = window_system_frame(frame.value_or(Qnil));
    return host_query("size", spec, f, pixels.value_or(Qnil));
  });
  DEFUN("image-mask-p", (Value spec, Opt<Value> frame) -> Value {
    if (!valid_image_p(spec)) error("Invalid image specification");
    Value f = window_system_frame(frame.value_or(Qnil));
    return host_query("mask-p", spec, f, Qnil);
  });
  DEFUN("image-metadata", (Value spec, Opt<Value> frame) -> Value {
    if (!valid_image_p(spec)) return Qnil;
    Value f = window_system_frame(frame.value_or(Qnil));
    return host_query("metadata", spec, f, Qnil);
  });
  DEFUN("clear-image-cache", (Opt<Value> filter, Opt<Value> animation_filter) -> Value {
    Value af = animation_filter.value_or(Qnil);
    if (!nilp(af)) {
      if (!consp(af)) wrong_type(Qconsp, af);
      host_query("clear-animation-cache", XCDR(af), Qnil, Qnil);
      return Qnil;
    }
    Value flt = filter.value_or(Qnil);
    if (flt == Qt) {
      // Clear the caches of all window-system frames.
      for (Value l = funcall_lisp(Q<"frame-list">, {}); consp(l); l = XCDR(l)) {
        FrameObj* fr = live_frame(XCAR(l));
        if (fr->kind != Qt && !nilp(fr->kind)) host_query("clear-cache", Qnil, XCAR(l), Qnil);
      }
    } else {
      Value f = nilp(flt) ? Qnil : flt;
      if (!stringp(f)) f = window_system_frame(f);
      host_query("clear-cache", Qnil, f, Qnil);
    }
    return Qnil;
  });
  DEFUN("image-flush", (Value spec, Opt<Value> frame) -> Value {
    if (!valid_image_p(spec)) error("Invalid image specification");
    Value fr = frame.value_or(Qnil);
    if (fr == Qt) {
      for (Value l = funcall_lisp(Q<"frame-list">, {}); consp(l); l = XCDR(l)) {
        FrameObj* f = live_frame(XCAR(l));
        if (f->kind != Qt && !nilp(f->kind)) host_query("flush", spec, XCAR(l), Qnil);
      }
    } else {
      host_query("flush", spec, window_system_frame(fr), Qnil);
    }
    return Qnil;
  });
  DEFUN("image-transforms-p", (Opt<Value> frame) -> Value {
    Value f = nilp(frame.value_or(Qnil)) ? funcall_lisp(Q<"selected-frame">, {}) : *frame;
    FrameObj* fr = live_frame(f);
    if (fr->kind == Qt || nilp(fr->kind)) return Qnil;
    return host_query("transforms", Qnil, f, Qnil);
  });
  DEFUN("image-cache-size", () -> Value {
    Value r = host_query("cache-size", Qnil, Qnil, Qnil);
    return nilp(r) ? make_fixnum(0) : r;
  });
}

}  // namespace el
