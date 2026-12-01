// prims/timefns.cpp — time values and conversions, a port of timefns.c.
//
// Lisp timestamps are exact rationals: an integer (seconds), a float, a
// pair (TICKS . HZ), or the old (HI LO US PS) list. Arithmetic is done on
// (TICKS . HZ) with GMP so nothing is lost; conversion to double rounds
// correctly. Time zones follow tzlookup: nil local, t/0 UTC, `wall', a TZ
// string, an integer offset or (OFFSET ABBR); they are applied by switching
// TZ around localtime_r/mktime (glibc has no localtime_rz). Formatting is a
// port of gnulib's nstrftime, which Emacs uses for its padding and width
// flags, %N, %:z and friends.
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <langinfo.h>
#ifndef ALTMON_1   // glibc's standalone month names; elsewhere the ordinary ones
#define ALTMON_1 MON_1
#endif
#include <locale.h>
#include <string>
#include "core/platform.hpp"
#include "core/bignum.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

using ulong_t = unsigned long;
static constexpr int LO_TIME_BITS = 16;
static constexpr int64_t TRILLION = 1000000000000;
static constexpr int64_t TIMESPEC_HZ = 1000000000;

struct Mpz {
  mpz_t z;
  Mpz() { mpz_init(z); }
  explicit Mpz(Value v) { mpz_init(z); integer_to_mpz(v, z); }
  ~Mpz() { mpz_clear(z); }
  Mpz(const Mpz&) = delete;
  Value value() const { return make_bignum_from_mpz(z); }
};

struct TicksHz { Value ticks, hz; };

static bool current_time_list() {
  Value v = find_symbol_value(Q<"current-time-list">);
  return !nilp(v) && !(v == Qunbound);
}

[[noreturn]] static void time_overflow() { error("Specified time is not representable"); }
[[noreturn]] static void time_spec_invalid() { error("Invalid time specification"); }
[[noreturn]] static void invalid_hz(Value hz) { xsignal2(Qerror, make_string_auto("Invalid time frequency"), hz); }

static bool natnump(Value v) {
  if (fixnump(v)) return xfixnum(v) >= 0;
  if (!integerp(v)) return false;
  Mpz z(v);
  return mpz_sgn(z.z) >= 0;
}

// ------------------------------------------------------------ conversions
// NUMERATOR / DENOMINATOR, rounded to nearest double (DENOMINATOR > 0).
static double frac_to_double(Value num, Value den) {
  if (fixnump(num) && fixnump(den) && xfixnum(num) % xfixnum(den) == 0) return double(xfixnum(num) / xfixnum(den));
  Mpz n(num), d(den);
  long ndig = long(mpz_sizeinbase(n.z, 2)), ddig = long(mpz_sizeinbase(d.z, 2));
  if (mpz_sgn(n.z) == 0) return 0.0;
  long scale = ddig - ndig + DBL_MANT_DIG;
  Mpz sn, sd;
  if (scale < 0) {
    mpz_mul_2exp(sd.z, d.z, mp_bitcnt_t(-scale));
    mpz_set(sn.z, n.z);
  } else {
    long maxscale = DBL_MANT_DIG - DBL_MIN_EXP;
    if (scale > maxscale) scale = maxscale;
    mpz_mul_2exp(sn.z, n.z, mp_bitcnt_t(scale));
    mpz_set(sd.z, d.z);
  }
  Mpz q, r;
  mpz_tdiv_qr(q.z, r.z, sn.z, sd.z);
  // Round to nearest, ties to even, at the precision a double keeps.
  int incr;
  if (mpz_sizeinbase(q.z, 2) <= size_t(DBL_MANT_DIG)) {
    Mpz r2;
    mpz_mul_2exp(r2.z, r.z, 1);
    mpz_abs(r2.z, r2.z);
    int cmp = mpz_cmp(r2.z, sd.z);
    incr = cmp > 0 || (cmp == 0 && mpz_odd_p(q.z));
  } else {
    int lowbit = mpz_tstbit(q.z, 0);
    bool exact = mpz_sgn(r.z) == 0;
    incr = lowbit && (!exact || mpz_tstbit(q.z, 1));
  }
  if (incr) (mpz_sgn(q.z) < 0 ? mpz_sub_ui : mpz_add_ui)(q.z, q.z, 1);
  double result = mpz_get_d(q.z);
  return ldexp(result, int(-scale));
}

// TICKS/HZ exactly equal to finite double T (frequency = 2^scale).
static TicksHz decode_float_time(double t) {
  if (t == 0) return {make_fixnum(0), make_fixnum(1)};
  int exp;
  frexp(t, &exp);
  // Smallest scale making t * 2^scale an integer; at most DBL_MANT_DIG - exp.
  int scale = DBL_MANT_DIG - exp;
  int min_exp = DBL_MIN_EXP - DBL_MANT_DIG;
  if (exp - DBL_MANT_DIG < min_exp) scale = -min_exp;
  if (scale < 0) scale = 0;
  double scaled = ldexp(t, scale);
  Value ticks = double_to_integer(scaled);
  Mpz hz;
  mpz_ui_pow_ui(hz.z, 2, unsigned(scale));
  return {ticks, hz.value()};
}

static TicksHz timespec_th(struct timespec ts) {
  Mpz z;
  mpz_set_si(z.z, ts.tv_sec);
  mpz_mul_ui(z.z, z.z, TIMESPEC_HZ);
  mpz_add_ui(z.z, z.z, ulong_t(ts.tv_nsec));
  return {z.value(), make_fixnum(TIMESPEC_HZ)};
}

static struct timespec current_timespec() {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts;
}

// Decode (HIGH LOW USEC PSEC) with resolution HZ (1, 10^6 or 10^12).
static TicksHz decode_time_components(Value high, Value low, Value usec, Value psec, int64_t hz) {
  if (!(fixnump(usec) && fixnump(psec))) time_spec_invalid();
  if (!(integerp(high) && integerp(low))) time_spec_invalid();
  int64_t us = xfixnum(usec), ps = xfixnum(psec);
  us += ps / 1000000 - (ps % 1000000 < 0);
  int64_t s_from_us_ps = us / 1000000 - (us % 1000000 < 0);
  ps = ps % 1000000 + 1000000 * (ps % 1000000 < 0);
  us = us % 1000000 + 1000000 * (us % 1000000 < 0);
  Mpz s(low), h(high);
  mpz_add_ui(s.z, s.z, 0);
  if (s_from_us_ps >= 0) mpz_add_ui(s.z, s.z, ulong_t(s_from_us_ps));
  else mpz_sub_ui(s.z, s.z, ulong_t(-s_from_us_ps));
  mpz_addmul_ui(s.z, h.z, 1UL << LO_TIME_BITS);
  Mpz t;
  if (hz == TRILLION) {
    mpz_set_ui(t.z, ulong_t(us * 1000000 + ps));
    mpz_addmul_ui(t.z, s.z, ulong_t(TRILLION));
  } else if (hz == 1000000) {
    mpz_set_ui(t.z, ulong_t(us));
    mpz_addmul_ui(t.z, s.z, 1000000);
  } else {
    mpz_swap(t.z, s.z);
  }
  return {t.value(), make_integer(hz)};
}

// decode_lisp_time with CFORM_TICKS_HZ. SECS_ONLY ignores sub-second parts
// of old-format list timestamps.
static TicksHz decode_lisp_time(Value t, bool secs_only = false) {
  if (nilp(t)) return timespec_th(current_timespec());
  if (consp(t)) {
    Value high = XCAR(t), low = XCDR(t);
    Value usec = make_fixnum(0), psec = make_fixnum(0);
    if (consp(low)) {
      int64_t hz = 1;
      Value low_tail = XCDR(low);
      low = XCAR(low);
      if (!secs_only) {
        if (consp(low_tail)) {
          usec = XCAR(low_tail);
          low_tail = XCDR(low_tail);
          if (consp(low_tail)) {
            psec = XCAR(low_tail);
            hz = TRILLION;
          } else {
            hz = 1000000;
          }
        } else if (!nilp(low_tail)) {
          usec = low_tail;
          hz = 1000000;
        }
      }
      return decode_time_components(high, low, usec, psec, hz);
    }
    // (TICKS . HZ)
    if (!(integerp(high) && (fixnump(low) ? xfixnum(low) > 0 : integerp(low) && natnump(low)))) time_spec_invalid();
    return {high, low};
  }
  if (integerp(t)) return {t, make_fixnum(1)};
  if (floatp(t)) {
    double d = xfloat(t);
    if (!std::isfinite(d)) {
      if (std::isnan(d)) time_spec_invalid();
      time_overflow();
    }
    return decode_float_time(d);
  }
  time_spec_invalid();
}

// floor(T.ticks * HZ / T.hz).
static Value ticks_hz_hz_ticks(TicksHz t, Value hz) {
  if (t.hz == hz) return t.ticks;
  if (fixnump(hz)) {
    if (xfixnum(hz) <= 0) invalid_hz(hz);
  } else if (!(integerp(hz) && natnump(hz))) {
    invalid_hz(hz);
  }
  Mpz r(t.ticks), h(hz), th(t.hz);
  mpz_mul(r.z, r.z, h.z);
  mpz_fdiv_q(r.z, r.z, th.z);
  return r.value();
}
static Value ticks_hz_seconds(TicksHz t) { return ticks_hz_hz_ticks(t, make_fixnum(1)); }

// (HI LO US PS), dropping excess precision.
static Value ticks_hz_list4(Value ticks, Value hz) {
  Mpz z(ticks), h(hz);
  mpz_mul_ui(z.z, z.z, ulong_t(TRILLION));
  mpz_fdiv_q(z.z, z.z, h.z);
  unsigned long fullps = mpz_fdiv_q_ui(z.z, z.z, ulong_t(TRILLION));
  int64_t us = int64_t(fullps / 1000000), ps = int64_t(fullps % 1000000);
  Mpz lo;
  mpz_fdiv_r_2exp(lo.z, z.z, LO_TIME_BITS);
  mpz_fdiv_q_2exp(z.z, z.z, LO_TIME_BITS);
  return list({z.value(), lo.value(), make_fixnum(us), make_fixnum(ps)});
}

static bool trillion_factor(Value hz) { return fixnump(hz) && xfixnum(hz) > 0 && TRILLION % xfixnum(hz) == 0; }

static Value make_lisp_time(struct timespec t) {
  if (current_time_list()) {
    int64_t s = t.tv_sec, ns = t.tv_nsec;
    return list({make_integer(s >> LO_TIME_BITS), make_fixnum(s & ((1 << LO_TIME_BITS) - 1)),
                 make_fixnum(ns / 1000), make_fixnum(ns % 1000 * 1000)});
  }
  TicksHz th = timespec_th(t);
  return cons(th.ticks, th.hz);
}

// ticks/hz -> timespec (floor), with overflow check.
static struct timespec ticks_hz_to_timespec(Value ticks, Value hz) {
  Mpz t(ticks), h(hz), q, r;
  mpz_fdiv_qr(q.z, r.z, t.z, h.z);
  if (!mpz_fits_slong_p(q.z)) time_overflow();
  struct timespec ts;
  ts.tv_sec = time_t(mpz_get_si(q.z));
  mpz_mul_ui(r.z, r.z, TIMESPEC_HZ);
  mpz_fdiv_q(r.z, r.z, h.z);
  ts.tv_nsec = long(mpz_get_si(r.z));
  return ts;
}
static struct timespec lisp_time_argument(Value t) {
  TicksHz th = decode_lisp_time(t);
  return ticks_hz_to_timespec(th.ticks, th.hz);
}
static time_t lisp_seconds_argument(Value t) {
  TicksHz th = decode_lisp_time(t, true);
  Value s = ticks_hz_seconds(th);
  if (!fixnump(s)) time_overflow();
  return time_t(xfixnum(s));
}

// ------------------------------------------------------------ arithmetic
static Value time_arith(Value a, Value b, bool subtract) {
  TicksHz ta = decode_lisp_time(a), tb = decode_lisp_time(b);
  GcRoot k1(ta.ticks), k2(ta.hz), k3(tb.ticks), k4(tb.hz);
  Value ticks, hz;
  if (ta.hz == tb.hz || (fixnump(ta.hz) && fixnump(tb.hz) && xfixnum(ta.hz) == xfixnum(tb.hz))) {
    hz = ta.hz;
    Mpz x(ta.ticks), y(tb.ticks);
    (subtract ? mpz_sub : mpz_add)(x.z, x.z, y.z);
    ticks = x.value();
  } else {
    Mpz da(ta.hz), db(tb.hz);
    bool da_lt_db = mpz_cmp(da.z, db.z) < 0;
    Mpz hzmin;
    mpz_set(hzmin.z, da_lt_db ? da.z : db.z);
    Mpz g, fa, fb, ihz, iticks;
    mpz_gcd(g.z, da.z, db.z);
    mpz_divexact(fa.z, da.z, g.z);
    mpz_divexact(fb.z, db.z, g.z);
    mpz_mul(ihz.z, fa.z, db.z);
    Mpz na(ta.ticks), nb(tb.ticks);
    mpz_mul(iticks.z, fb.z, na.z);
    (subtract ? mpz_submul : mpz_addmul)(iticks.z, fa.z, nb.z);
    Mpz ig;
    mpz_gcd(ig.z, iticks.z, ihz.z);
    if (mpz_cmp_ui(ig.z, 1) > 0) {
      mpz_divexact(iticks.z, iticks.z, ig.z);
      mpz_divexact(ihz.z, ihz.z, ig.z);
      if (mpz_cmp(ihz.z, hzmin.z) < 0) {
        Mpz rescale;
        mpz_cdiv_q(rescale.z, hzmin.z, ihz.z);
        mpz_mul(iticks.z, iticks.z, rescale.z);
        mpz_mul(ihz.z, ihz.z, rescale.z);
      }
    }
    hz = ihz.value();
    ticks = iticks.value();
  }
  if (fixnump(hz) && xfixnum(hz) == 1) return ticks;
  if (!current_time_list() || (consp(a) && !consp(XCDR(a))) || (consp(b) && !consp(XCDR(b))) || !trillion_factor(hz))
    return cons(ticks, hz);
  return ticks_hz_list4(ticks, hz);
}

static int time_cmp(Value a, Value b) {
  if (a == b) return 0;
  TicksHz ta = decode_lisp_time(a), tb = decode_lisp_time(b);
  Mpz x(ta.ticks), y(tb.ticks), ha(ta.hz), hb(tb.hz);
  mpz_mul(x.z, x.z, hb.z);
  mpz_mul(y.z, y.z, ha.z);
  int c = mpz_cmp(x.z, y.z);
  return c < 0 ? -1 : c > 0;
}

// ------------------------------------------------------------ time zones
// A zone resolved to a TZ value; empty means "leave TZ unset".
struct Zone {
  bool local = false;          // Emacs local time (current TZ setting)
  bool unset = false;          // `wall': TZ unset
  bool utc = false;            // t or 0: gmtime, zone "GMT"
  std::string tz;
};

[[noreturn]] static void invalid_time_zone_specification(Value zone) {
  xsignal2(Qerror, make_string_auto("Invalid time zone specification"), zone);
}

static Zone tzlookup(Value zone) {
  Zone z;
  if (nilp(zone)) {
    z.local = true;
    return z;
  }
  if ((fixnump(zone) && xfixnum(zone) == 0) || zone == Qt) {
    z.tz = "UTC0";
    z.utc = true;
    return z;
  }
  bool plain_integer = fixnump(zone);
  if (zone == Q<"wall">) {
    z.unset = true;
  } else if (stringp(zone)) {
    z.tz = std::string(xstring(zone)->sv());
  } else if (plain_integer || (consp(zone) && fixnump(XCAR(zone)) && consp(XCDR(zone)))) {
    Value abbr = Qnil;
    if (!plain_integer) {
      abbr = XCAR(XCDR(zone));
      zone = XCAR(zone);
    }
    int64_t off = xfixnum(zone), abszone = off < 0 ? -off : off, hour = abszone / 3600;
    int hour_remainder = int(abszone % 3600);
    int min = hour_remainder / 60, sec = hour_remainder % 60;
    char trailing[64];
    snprintf(trailing, sizeof trailing, "%s%lld:%02d:%02d", off < 0 ? "" : "-", (long long)hour, min, sec);
    if (plain_integer) {
      int prec = 2;
      int64_t numzone = hour;
      if (hour_remainder != 0) {
        prec += 2, numzone = 100 * numzone + min;
        if (sec != 0) prec += 2, numzone = 100 * numzone + sec;
      }
      char head[64];
      snprintf(head, sizeof head, "<%+.*lld>", prec, (long long)(off < 0 ? -numzone : numzone));
      z.tz = std::string(head) + trailing;
    } else {
      if (!stringp(abbr)) invalid_time_zone_specification(zone);
      z.tz = "<" + std::string(xstring(abbr)->sv()) + ">" + trailing;
    }
  } else {
    invalid_time_zone_specification(zone);
  }
  return z;
}

// Run F with TZ set for ZONE.
template <class F>
static auto with_zone(const Zone& z, F&& f) {
  if (z.local) return f();
  const char* old = getenv("TZ");
  std::string saved = old ? old : "";
  bool had = old != nullptr;
  if (z.unset) unsetenv("TZ");
  else setenv("TZ", z.tz.c_str(), 1);
  tzset();
  struct Restore {
    std::string& s;
    bool h;
    ~Restore() {
      if (h) setenv("TZ", s.c_str(), 1);
      else unsetenv("TZ");
      tzset();
    }
  } restore{saved, had};
  return f();
}

static bool localtime_zone(const Zone& z, time_t t, struct tm* tm) {
  if (z.utc) return gmtime_r(&t, tm) != nullptr;
  return with_zone(z, [&] { return localtime_r(&t, tm) != nullptr; });
}

// ------------------------------------------------------------ strftime
// A port of gnulib nstrftime (C locale names; Emacs's behaviour).
namespace {
enum PadStyle { ZERO_PAD, ALWAYS_ZERO_PAD, SIGN_PAD, SPACE_PAD, NO_PAD };

constexpr int TM_YEAR_BASE = 1900;
bool isleap(int64_t y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }
int iso_week_days(int yday, int wday) {
  int big_enough_multiple_of_7 = (366 / 7 + 2) * 7;
  return yday - (yday - wday + 4 + big_enough_multiple_of_7) % 7 + 4 - 1;
}
const char* const weekday_names[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
const char* const month_names[] = {"January", "February", "March", "April", "May", "June",
                                   "July", "August", "September", "October", "November", "December"};

// LC_TIME locale: `system-time-locale', else the environment's (Emacs
// calls setlocale (LC_ALL, "") at startup; elispp keeps the C locale for
// everything else, so only time formatting consults this).
locale_t time_locale() {
  static locale_t loc = nullptr;
  static std::string loc_name = "\x01";
  Value stl = find_symbol_value(Q<"system-time-locale">);
  std::string want = stringp(stl) ? std::string(xstring(stl)->sv()) : "";
  if (loc && want == loc_name) return loc;
  locale_t nl = newlocale(LC_TIME_MASK, want.c_str(), nullptr);
  if (!nl) nl = newlocale(LC_TIME_MASK, "C", nullptr);
  if (loc) freelocale(loc);
  loc = nl;
  loc_name = want;
  return loc;
}
std::string langinfo(nl_item item, const char* fallback) {
  const char* s = nl_langinfo_l(item, time_locale());
  return s && *s ? s : fallback;
}

struct Strftime {
  std::string out;
  const struct tm* tp;
  int ns;
  const std::string& zone_name;

  void add(int64_t width, PadStyle pad, std::string_view s, bool upcase = false, bool downcase = false) {
    int64_t w = pad == NO_PAD || width < 0 ? 0 : width;
    if (int64_t(s.size()) < w) out.append(size_t(w - int64_t(s.size())), pad == ALWAYS_ZERO_PAD || pad == SIGN_PAD ? '0' : ' ');
    for (char c : s) out.push_back(upcase ? char(std::toupper(uint8_t(c))) : downcase ? char(std::tolower(uint8_t(c))) : c);
  }

  void run(std::string_view format, bool upcase_all, PadStyle yr_spec, int64_t width_arg) {
    int hour12 = tp->tm_hour;
    if (hour12 > 12) hour12 -= 12;
    else if (hour12 == 0) hour12 = 12;
    for (size_t fi = 0; fi < format.size(); ++fi) {
      int64_t width = -1;
      if (format[fi] != '%') {
        out.push_back(format[fi]);
        continue;
      }
      size_t percent = fi;
      PadStyle pad = ZERO_PAD;
      bool to_lowcase = false, to_uppcase = upcase_all, change_case = false;
      for (;;) {
        char c = fi + 1 < format.size() ? format[++fi] : '\0';
        if (c == '_') pad = SPACE_PAD;
        else if (c == '-') pad = NO_PAD;
        else if (c == '+') pad = SIGN_PAD;
        else if (c == '0') pad = ALWAYS_ZERO_PAD;
        else if (c == '^') to_uppcase = true;
        else if (c == '#') change_case = true;
        else break;
      }
      if (fi < format.size() && std::isdigit(uint8_t(format[fi]))) {
        width = 0;
        while (fi < format.size() && std::isdigit(uint8_t(format[fi]))) {
          if (width < INT32_MAX / 10) width = width * 10 + (format[fi] - '0');
          ++fi;
        }
      }
      char modifier = 0;
      if (fi < format.size() && (format[fi] == 'E' || format[fi] == 'O')) modifier = format[fi++];
      char fc = fi < format.size() ? format[fi] : '\0';

      int digits = 0;
      int64_t number_value = 0;
      uint64_t u_number_value = 0;
      bool negative_number = false, always_output_a_sign = false;
      int tz_colon_mask = 0;

      auto bad_format = [&] { out.append(format.substr(percent, fi - percent + 1)); };
      auto cpy = [&](std::string_view s) { add(width, pad, s, to_uppcase, to_lowcase); };

      // Shared numeric formatting (do_number_body).
      auto number_body = [&] {
        if (modifier == 'O' && !negative_number) {}   // C locale: no alternative digits
        char buf[64];
        char* bufp = buf + sizeof buf;
        if (negative_number) u_number_value = uint64_t(0) - u_number_value;
        do {
          if (tz_colon_mask & 1) *--bufp = ':';
          tz_colon_mask >>= 1;
          *--bufp = char(u_number_value % 10 + '0');
          u_number_value /= 10;
        } while (u_number_value != 0 || tz_colon_mask != 0);
        // do_number_sign_and_padding
        if (pad == ZERO_PAD) pad = ALWAYS_ZERO_PAD;
        if (width < 0) width = digits;
        char sign_char = negative_number ? '-' : always_output_a_sign ? '+' : 0;
        int64_t numlen = int64_t(buf + sizeof buf - bufp);
        int64_t shortage = width - !!sign_char - numlen;
        int64_t padding = pad == NO_PAD || shortage <= 0 ? 0 : shortage;
        if (sign_char) {
          if (pad == SPACE_PAD) {
            out.append(size_t(padding), ' ');
            width -= padding;
          }
          out.push_back(sign_char);
          --width;
        }
        std::string_view num(bufp, size_t(numlen));
        add(width, pad, num);
      };
      auto do_number = [&](int d, int64_t v) {
        digits = d;
        number_value = v;
        negative_number = v < 0;
        u_number_value = uint64_t(v);
        always_output_a_sign = false;
        tz_colon_mask = 0;
        number_body();
      };
      auto do_number_spacepad = [&](int d, int64_t v) {
        if (pad == ZERO_PAD) pad = SPACE_PAD;
        do_number(d, v);
      };
      auto do_yearish = [&](int d, bool negative, uint64_t v) {
        digits = d;
        negative_number = negative;
        u_number_value = v;
        if (pad == ZERO_PAD) pad = yr_spec;
        always_output_a_sign = pad == SIGN_PAD && ((digits == 2 ? 99u : 9999u) < u_number_value || digits < width);
        tz_colon_mask = 0;
        number_body();
      };
      auto do_signed_number = [&](int d, bool negative, uint64_t v) {
        digits = d;
        negative_number = negative;
        u_number_value = v;
        always_output_a_sign = false;
        tz_colon_mask = 0;
        number_body();
      };
      auto do_tz_offset = [&](int d, int mask, int64_t v) {
        digits = d;
        tz_colon_mask = mask;
        u_number_value = uint64_t(v);
        always_output_a_sign = true;
        number_body();
      };
      auto subformat_width = [&](std::string_view sub, int64_t subwidth) {
        Strftime s2{std::string(), tp, ns, zone_name};
        s2.run(sub, to_uppcase, pad == ZERO_PAD ? yr_spec : pad, subwidth);
        add(width, pad, s2.out);
      };
      auto subformat = [&](std::string_view sub) { subformat_width(sub, -1); };

      switch (fc) {
        case '%':
          if (modifier != 0) { bad_format(); break; }
          out.push_back('%');
          break;
        case 'a':
          if (modifier) { bad_format(); break; }
          if (change_case) { to_uppcase = true; to_lowcase = false; }
          cpy(langinfo(nl_item(ABDAY_1 + tp->tm_wday), std::string(weekday_names[tp->tm_wday], 3).c_str()));
          break;
        case 'A':
          if (modifier) { bad_format(); break; }
          if (change_case) { to_uppcase = true; to_lowcase = false; }
          cpy(langinfo(nl_item(DAY_1 + tp->tm_wday), weekday_names[tp->tm_wday]));
          break;
        case 'b':
        case 'h':
          if (change_case) { to_uppcase = true; to_lowcase = false; }
          if (modifier == 'E') { bad_format(); break; }
          cpy(langinfo(nl_item((modifier == 'O' ? ALTMON_1 : ABMON_1) + tp->tm_mon),
                       std::string(month_names[tp->tm_mon], 3).c_str()));
          break;
        case 'B':
          if (modifier == 'E') { bad_format(); break; }
          if (change_case) { to_uppcase = true; to_lowcase = false; }
          cpy(langinfo(nl_item((modifier == 'O' ? ALTMON_1 : MON_1) + tp->tm_mon), month_names[tp->tm_mon]));
          break;
        case 'c': {
          if (modifier == 'O') { bad_format(); break; }
          std::string f = modifier == 'E' ? langinfo(ERA_D_T_FMT, "") : "";
          if (f.empty()) f = langinfo(D_T_FMT, "%a %b %e %H:%M:%S %Y");
          subformat(f);
          break;
        }
        case 'C': {
          if (modifier == 'E') { bad_format(); break; }
          bool negative_year = tp->tm_year < -TM_YEAR_BASE;
          bool zero_thru_1899 = !negative_year && tp->tm_year < 0;
          int century = ((tp->tm_year - 99 * zero_thru_1899) / 100 + TM_YEAR_BASE / 100);
          do_yearish(2, negative_year, uint64_t(negative_year ? -century : century));
          break;
        }
        case 'x': {
          if (modifier == 'O') { bad_format(); break; }
          std::string f = modifier == 'E' ? langinfo(ERA_D_FMT, "") : "";
          if (f.empty()) f = langinfo(D_FMT, "%m/%d/%y");
          subformat(f);
          break;
        }
        case 'D':
          if (modifier) { bad_format(); break; }
          subformat("%m/%d/%y");
          break;
        case 'd':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, tp->tm_mday);
          break;
        case 'e':
          if (modifier == 'E') { bad_format(); break; }
          do_number_spacepad(2, tp->tm_mday);
          break;
        case 'F': {
          if (modifier) { bad_format(); break; }
          int64_t subwidth;
          if (pad == ZERO_PAD && width < 0) {
            pad = SIGN_PAD;
            subwidth = 4;
          } else {
            subwidth = width - 6;
            if (subwidth < 0) subwidth = 0;
          }
          subformat_width("%Y-%m-%d", subwidth);
          break;
        }
        case 'H':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, tp->tm_hour);
          break;
        case 'I':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, hour12);
          break;
        case 'k':
          if (modifier == 'E') { bad_format(); break; }
          do_number_spacepad(2, tp->tm_hour);
          break;
        case 'l':
          if (modifier == 'E') { bad_format(); break; }
          do_number_spacepad(2, hour12);
          break;
        case 'j':
          if (modifier == 'E') { bad_format(); break; }
          do_signed_number(3, tp->tm_yday < -1, uint64_t(int64_t(tp->tm_yday) + 1));
          break;
        case 'M':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, tp->tm_min);
          break;
        case 'm':
          if (modifier == 'E') { bad_format(); break; }
          do_signed_number(2, tp->tm_mon < -1, uint64_t(int64_t(tp->tm_mon) + 1));
          break;
        case 'N': {
          if (modifier == 'E') { bad_format(); break; }
          int n = ns, ndigs = 9;
          if (width <= 0) width = 9;
          while (width < ndigs || (1 < ndigs && n % 10 == 0)) ndigs--, n /= 10;
          char buf[16];
          for (int j = ndigs; 0 < j; j--) buf[j - 1] = char(n % 10 + '0'), n /= 10;
          if (pad == ZERO_PAD) pad = ALWAYS_ZERO_PAD;
          out.append(buf, size_t(ndigs));
          int64_t rest = width - ndigs;
          if (rest > 0 && pad != NO_PAD) out.append(size_t(rest), pad == SPACE_PAD ? ' ' : '0');
          break;
        }
        case 'n': out.push_back('\n'); break;
        case 'P':
          to_lowcase = true;
          [[fallthrough]];
        case 'p': {
          if (change_case) { to_uppcase = false; to_lowcase = true; }
          bool pm = tp->tm_hour > 11;
          cpy(langinfo(pm ? PM_STR : AM_STR, ""));
          break;
        }
        case 'q': do_signed_number(1, false, uint64_t(((tp->tm_mon * 11) >> 5) + 1)); break;
        case 'R': subformat("%H:%M"); break;
        case 'r': subformat(langinfo(T_FMT_AMPM, "%I:%M:%S %p")); break;
        case 'S':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, tp->tm_sec);
          break;
        case 's': {
          struct tm ltm = *tp;
          time_t t = time_t(int64_t(timegm(&ltm)) - tp->tm_gmtoff);
          bool neg = t < 0;
          std::string s = std::to_string(neg ? -(long long)t : (long long)t);
          digits = 1;
          // do_number_sign_and_padding with the digits already formed.
          if (pad == ZERO_PAD) pad = ALWAYS_ZERO_PAD;
          if (width < 0) width = digits;
          int64_t shortage = width - neg - int64_t(s.size());
          int64_t padding = pad == NO_PAD || shortage <= 0 ? 0 : shortage;
          if (neg) {
            if (pad == SPACE_PAD) { out.append(size_t(padding), ' '); width -= padding; }
            out.push_back('-');
            --width;
          }
          add(width, pad, s);
          break;
        }
        case 'X': {
          if (modifier == 'O') { bad_format(); break; }
          std::string f = modifier == 'E' ? langinfo(ERA_T_FMT, "") : "";
          if (f.empty()) f = langinfo(T_FMT, "%H:%M:%S");
          subformat(f);
          break;
        }
        case 'T': subformat("%H:%M:%S"); break;
        case 't': out.push_back('\t'); break;
        case 'u': do_number(1, (tp->tm_wday - 1 + 7) % 7 + 1); break;
        case 'U':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, (tp->tm_yday - tp->tm_wday + 7) / 7);
          break;
        case 'V':
        case 'g':
        case 'G': {
          if (modifier == 'E') { bad_format(); break; }
          int year = tp->tm_year + (tp->tm_year < 0 ? TM_YEAR_BASE % 400 : TM_YEAR_BASE % 400 - 400);
          int year_adjust = 0;
          int days = iso_week_days(tp->tm_yday, tp->tm_wday);
          if (days < 0) {
            year_adjust = -1;
            days = iso_week_days(tp->tm_yday + (365 + isleap(year - 1)), tp->tm_wday);
          } else {
            int d = iso_week_days(tp->tm_yday - (365 + isleap(year)), tp->tm_wday);
            if (0 <= d) {
              year_adjust = 1;
              days = d;
            }
          }
          if (fc == 'g') {
            int yy = (tp->tm_year % 100 + year_adjust) % 100;
            do_yearish(2, false, uint64_t(0 <= yy ? yy : tp->tm_year < -TM_YEAR_BASE - year_adjust ? -yy : yy + 100));
          } else if (fc == 'G') {
            do_yearish(4, tp->tm_year < -TM_YEAR_BASE - year_adjust,
                       uint64_t(int64_t(tp->tm_year) + TM_YEAR_BASE + year_adjust));
          } else {
            do_number(2, days / 7 + 1);
          }
          break;
        }
        case 'W':
          if (modifier == 'E') { bad_format(); break; }
          do_number(2, (tp->tm_yday - (tp->tm_wday - 1 + 7) % 7 + 7) / 7);
          break;
        case 'w':
          if (modifier == 'E') { bad_format(); break; }
          do_number(1, tp->tm_wday);
          break;
        case 'Y': {
          int64_t y = int64_t(tp->tm_year) + TM_YEAR_BASE;
          do_yearish(4, tp->tm_year < -TM_YEAR_BASE, uint64_t(y < 0 ? -y : y));
          break;
        }
        case 'y': {
          int yy = tp->tm_year % 100;
          if (yy < 0) yy = tp->tm_year < -TM_YEAR_BASE ? -yy : yy + 100;
          do_yearish(2, false, uint64_t(yy));
          break;
        }
        case 'Z':
          if (change_case) { to_uppcase = false; to_lowcase = true; }
          cpy(zone_name);
          break;
        case ':':
        case 'z': {
          size_t colons = 0;
          if (fc == ':') {
            colons = 1;
            while (fi + colons < format.size() && format[fi + colons] == ':') ++colons;
            if (fi + colons >= format.size() || format[fi + colons] != 'z') { bad_format(); break; }
            fi += colons;
          }
          if (tp->tm_isdst < 0) break;
          long diff = tp->tm_gmtoff;
          negative_number = diff < 0;
          if (diff == 0) negative_number = !zone_name.empty() && zone_name[0] == '-';
          long hour_diff = diff / 60 / 60, min_diff = diff / 60 % 60, sec_diff = diff % 60;
          auto tz_hh_mm = [&] { do_tz_offset(6, 04, hour_diff * 100 + min_diff); };
          auto tz_hh_mm_ss = [&] { do_tz_offset(9, 024, hour_diff * 10000 + min_diff * 100 + sec_diff); };
          switch (colons) {
            case 0: do_tz_offset(5, 0, hour_diff * 100 + min_diff); break;
            case 1: tz_hh_mm(); break;
            case 2: tz_hh_mm_ss(); break;
            case 3:
              if (sec_diff != 0) tz_hh_mm_ss();
              else if (min_diff != 0) tz_hh_mm();
              else do_tz_offset(3, 0, hour_diff);
              break;
            default: bad_format();
          }
          break;
        }
        case '\0':
          // % at the end of the format.
          --fi;
          [[fallthrough]];
        default:
          bad_format();
          break;
      }
    }
    (void)width_arg;
  }
};
}  // namespace

static Value format_time_string(std::string_view format, struct timespec t, Value zone, struct tm* tmp) {
  Zone z = tzlookup(zone);
  time_t tsec = t.tv_sec;
  struct tm tm;
  if (!tmp) tmp = &tm;
  std::string out;
  bool ok = with_zone(z, [&] {
    if (!(z.utc ? gmtime_r(&tsec, tmp) : localtime_r(&tsec, tmp))) return false;
    std::string zname = tmp->tm_zone ? tmp->tm_zone : "";
    // Emacs's format string may contain NULs: format each piece.
    size_t start = 0;
    for (;;) {
      size_t nul = format.find('\0', start);
      std::string_view piece = format.substr(start, nul == std::string_view::npos ? std::string_view::npos : nul - start);
      Strftime s{std::string(), tmp, int(t.tv_nsec), zname};
      s.run(piece, false, ZERO_PAD, -1);
      out += s.out;
      if (nul == std::string_view::npos) break;
      out.push_back('\0');
      start = nul + 1;
    }
    return true;
  });
  if (!ok) time_overflow();
  Value s = make_string(out, false);
  Value lcs = find_symbol_value(Q<"locale-coding-system">);
  if (lcs == Qunbound) lcs = Qnil;
  return funcall_lisp(Q<"decode-coding-string">, {s, nilp(lcs) ? Q<"utf-8"> : lcs});
}

// ------------------------------------------------------------ primitives
static int check_tm_member(Value obj, int offset) {
  if (!fixnump(obj)) wrong_type(Q<"fixnump">, obj);
  int64_t n = xfixnum(obj) - offset;
  if (n < INT32_MIN || n > INT32_MAX) time_overflow();
  return int(n);
}

EL_INIT_PRIO(init_timefns, 120) {
  DEFUN("current-time", () -> Value { return make_lisp_time(current_timespec()); });
  DEFUN("time-convert", (Value time, Opt<Value> formarg) -> Value {
    TicksHz t = decode_lisp_time(time);
    GcRoot k1(t.ticks), k2(t.hz);
    Value form = formarg ? *formarg : current_time_list() ? Q<"list"> : Qt;
    if (form == Q<"list">) return ticks_hz_list4(t.ticks, t.hz);
    if (form == Q<"integer">) return integerp(time) ? time : ticks_hz_seconds(t);
    if (form == Qt) form = t.hz;
    if (consp(time) && XCDR(time) == form) return time;
    return cons(ticks_hz_hz_ticks(t, form), form);
  });
  DEFUN("float-time", (Opt<Value> t) -> double {
    Value v = t.value_or(Qnil);
    if (floatp(v)) return xfloat(v);
    TicksHz th = decode_lisp_time(v);
    return frac_to_double(th.ticks, th.hz);
  });
  DEFUN("time-add", (Value a, Value b) -> Value { return time_arith(a, b, false); });
  DEFUN("time-subtract", (Value a, Value b) -> Value {
    if (a == b) {
      struct timespec z{0, 0};
      return make_lisp_time(z);
    }
    return time_arith(a, b, true);
  });
  DEFUN("time-less-p", (Value a, Value b) -> bool { return time_cmp(a, b) < 0; });
  DEFUN("time-equal-p", (Value a, Value b) -> bool {
    // A nil arg compares unequal to a non-nil arg (current time is a moving target).
    if (nilp(a) != nilp(b)) return false;
    return time_cmp(a, b) == 0;
  });
  DEFUN("format-time-string", (Str fmt, Opt<Value> time, Opt<Value> zone) -> Value {
    struct timespec t = lisp_time_argument(time.value_or(Qnil));
    Value lcs = find_symbol_value(Q<"locale-coding-system">);
    if (lcs == Qunbound) lcs = Qnil;
    Value enc = funcall_lisp(Q<"encode-coding-string">, {fmt.value(), nilp(lcs) ? Q<"utf-8"> : lcs, Qt});
    return format_time_string(xstring(enc)->sv(), t, zone.value_or(Qnil), nullptr);
  });
  DEFUN("decode-time", (Opt<Value> time, Opt<Value> zone, Opt<Value> form) -> Value {
    Value specified = time.value_or(Qnil);
    time_t time_spec;
    Value hz;
    TicksHz th{Qnil, Qnil};
    GcRoot k1(th.ticks), k2(th.hz);
    if (form && *form == Qt) {
      th = decode_lisp_time(specified);
      time_spec = ticks_hz_to_timespec(th.ticks, th.hz).tv_sec;
      hz = th.hz;
    } else {
      time_spec = lisp_seconds_argument(specified);
      hz = make_fixnum(1);
    }
    struct tm local_tm;
    if (!localtime_zone(tzlookup(zone.value_or(Qnil)), time_spec, &local_tm)) time_overflow();
    Value year = make_integer(int64_t(local_tm.tm_year) + TM_YEAR_BASE);
    Value sec;
    if (fixnump(hz) && xfixnum(hz) == 1) {
      sec = make_fixnum(local_tm.tm_sec);
    } else {
      Mpz t(th.ticks), h(hz), r;
      mpz_fdiv_r(r.z, t.z, h.z);
      mpz_addmul_ui(r.z, h.z, ulong_t(local_tm.tm_sec));
      sec = cons(r.value(), hz);
    }
    return list({sec, make_fixnum(local_tm.tm_min), make_fixnum(local_tm.tm_hour), make_fixnum(local_tm.tm_mday),
                 make_fixnum(local_tm.tm_mon + 1), year, make_fixnum(local_tm.tm_wday),
                 local_tm.tm_isdst < 0 ? make_fixnum(-1) : local_tm.tm_isdst == 0 ? Qnil : Qt,
                 make_fixnum(local_tm.tm_gmtoff)});
  });
  DEFUN("encode-time", (Value time, Rest r) -> Value {
    struct tm tm{};
    Value zone = Qnil;
    Value a = time;
    Value secarg, minarg, hourarg, mdayarg, monarg, yeararg;
    tm.tm_isdst = -1;
    int64_t nargs = r.n + 1;
    if (nargs == 1) {
      Value tail = a;
      for (int i = 0; i < 6; ++i, tail = XCDR(tail))
        if (!consp(tail)) wrong_type(Qconsp, tail);
      secarg = XCAR(a); a = XCDR(a);
      minarg = XCAR(a); a = XCDR(a);
      hourarg = XCAR(a); a = XCDR(a);
      mdayarg = XCAR(a); a = XCDR(a);
      monarg = XCAR(a); a = XCDR(a);
      yeararg = XCAR(a); a = XCDR(a);
      if (!nilp(a)) {
        if (!consp(a)) wrong_type(Qconsp, a);
        a = XCDR(a);
        if (!consp(a)) wrong_type(Qconsp, a);
        Value dstflag = XCAR(a);
        a = XCDR(a);
        if (!consp(a)) wrong_type(Qconsp, a);
        zone = XCAR(a);
        if (symbolp(dstflag) && !fixnump(zone) && !consp(zone)) tm.tm_isdst = !nilp(dstflag);
      }
    } else if (nargs < 6) {
      xsignal2(Qwrong_number_of_arguments, Q<"encode-time">, make_fixnum(nargs));
    } else {
      if (6 < nargs) zone = r[nargs - 2];
      secarg = time;
      minarg = r[0];
      hourarg = r[1];
      mdayarg = r[2];
      monarg = r[3];
      yeararg = r[4];
    }
    TicksHz th = decode_lisp_time(secarg);
    GcRoot k1(th.ticks), k2(th.hz);
    Value hz = th.hz, sec, subsecticks;
    if (fixnump(hz) && xfixnum(hz) == 1) {
      sec = th.ticks;
      subsecticks = make_fixnum(0);
    } else {
      Mpz t(th.ticks), h(hz), q, rr;
      mpz_fdiv_qr(q.z, rr.z, t.z, h.z);
      sec = q.value();
      subsecticks = rr.value();
    }
    GcRoot k3(sec), k4(subsecticks);
    tm.tm_sec = check_tm_member(sec, 0);
    tm.tm_min = check_tm_member(minarg, 0);
    tm.tm_hour = check_tm_member(hourarg, 0);
    tm.tm_mday = check_tm_member(mdayarg, 0);
    tm.tm_mon = check_tm_member(monarg, 1);
    tm.tm_year = check_tm_member(yeararg, TM_YEAR_BASE);
    tm.tm_wday = -1;
    Zone z = tzlookup(zone);
    time_t value = with_zone(z, [&] { return mktime(&tm); });
    if (tm.tm_wday < 0) time_overflow();
    if (fixnump(hz) && xfixnum(hz) == 1)
      return current_time_list() ? list2(make_integer(int64_t(value) >> LO_TIME_BITS),
                                         make_fixnum(int64_t(value) & ((1 << LO_TIME_BITS) - 1)))
                                 : make_integer(int64_t(value));
    Value secticks = ticks_hz_hz_ticks({make_integer(int64_t(value)), make_fixnum(1)}, hz);
    Mpz st(secticks), ss(subsecticks);
    mpz_add(st.z, st.z, ss.z);
    return cons(st.value(), hz);
  });
  DEFUN("current-time-string", (Opt<Value> time, Opt<Value> zone) -> Value {
    time_t value = lisp_seconds_argument(time.value_or(Qnil));
    struct tm tm;
    if (!localtime_zone(tzlookup(zone.value_or(Qnil)), value, &tm)) time_overflow();
    static const char wday_name[][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char mon_name[][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char buf[96];
    int len = snprintf(buf, sizeof buf, "%s %s%3d %02d:%02d:%02d %lld", wday_name[tm.tm_wday], mon_name[tm.tm_mon],
                       tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (long long)tm.tm_year + TM_YEAR_BASE);
    return make_unibyte_string(std::string_view(buf, size_t(len)));
  });
  DEFUN("current-time-zone", (Opt<Value> time, Opt<Value> zone) -> Value {
    struct timespec value{lisp_seconds_argument(time.value_or(Qnil)), 0};
    struct tm local_tm;
    Value zone_name = format_time_string("%Z", value, zone.value_or(Qnil), &local_tm);
    long offset = local_tm.tm_gmtoff;
    if (xstring(zone_name)->size == 0) {
      // No zone name: use the numeric zone.
      long hour = offset / 3600;
      int min_sec = int(offset % 3600);
      std::string s(1, offset < 0 ? '-' : '+');
      char b[32];
      snprintf(b, sizeof b, "%.2ld", hour < 0 ? -hour : hour);
      s += b;
      if (min_sec) {
        int amin_sec = min_sec < 0 ? -min_sec : min_sec;
        int min = amin_sec / 60, sec = amin_sec % 60;
        s.push_back(char('0' + min / 10));
        s.push_back(char('0' + min % 10));
        if (sec) {
          s.push_back(char('0' + sec / 10));
          s.push_back(char('0' + sec % 10));
        }
      }
      zone_name = make_unibyte_string(s);
    }
    return list2(make_fixnum(offset), zone_name);
  });
  DEFUN("set-time-zone-rule", (Value tz) -> Value {
    Zone z = tzlookup(nilp(tz) ? Q<"wall"> : tz);
    if (z.unset) unsetenv("TZ");
    else setenv("TZ", z.tz.c_str(), 1);
    tzset();
    return Qnil;
  });
}

}  // namespace el
