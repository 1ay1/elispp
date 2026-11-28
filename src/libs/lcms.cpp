// libs/lcms.cpp — lcms.c: CIEDE2000, CAM02-UCS and friends via lcms2.
#include <cmath>
#include "libs/libobj.hpp"
#include "prims/defun.hpp"
#if ELISPP_HAVE_LCMS2
#include <lcms2.h>
#endif

namespace el {

namespace {
#if ELISPP_HAVE_LCMS2
struct Jab { double J, a, b; };

[[noreturn]] void signal_error(const char* s, Value arg) {
  if (!consp(arg) && !nilp(arg)) arg = list1(arg);
  xsignal(Qerror, cons(make_string_auto(s), arg));
}
double fl(Value v) { return floatp(v) ? xfloat(v) : double(xfixnum(v)); }
bool num(Value v) { return fixnump(v) || floatp(v); }

// Parse a list of N numbers (scaled); if EXACT, the list must end after N.
bool parse3(Value l, double* out, double scale, bool exact) {
  for (int i = 0; i < 3; i++) {
    if (!(consp(l) && num(XCAR(l)))) return false;
    out[i] = scale * fl(XCAR(l));
    l = XCDR(l);
  }
  return !exact || nilp(l);
}
bool parse_xyz(Value l, cmsCIEXYZ* c) {
  double d[3];
  if (!consp(l) || !parse3(l, d, 100.0, false)) return false;
  c->X = d[0], c->Y = d[1], c->Z = d[2];
  return true;
}

const cmsCIEXYZ illuminant_d65 = {95.0455, 100.0, 108.8753};

void default_vc(const cmsCIEXYZ* wp, cmsViewingConditions* vc) {
  vc->whitePoint = *wp;
  vc->Yb = 20;
  vc->La = 100;
  vc->surround = AVG_SURROUND;
  vc->D_value = 1.0;
}

bool parse_vc(Value view, const cmsCIEXYZ* wp, cmsViewingConditions* vc) {
  auto f = [&](double& field) {
    if (!(consp(view) && num(XCAR(view)))) return false;
    field = fl(XCAR(view)); view = XCDR(view); return true;
  };
  if (!f(vc->Yb) || !f(vc->La)) return false;
  if (!(consp(view) && fixnump(XCAR(view)) && xfixnum(XCAR(view)) >= 0)) return false;
  {
    int64_t s = xfixnum(XCAR(view));
    if (s < 1 || s > 4) args_out_of_range(XCAR(view), make_fixnum(4));  // check_integer_range
    vc->surround = int(s);
    view = XCDR(view);
  }
  if (!f(vc->D_value)) return false;
  if (!nilp(view)) return false;
  vc->whitePoint = *wp;
  return true;
}

void setup(Value wpv, Value view, cmsCIEXYZ* xyzw, cmsViewingConditions* vc) {
  if (nilp(wpv)) *xyzw = illuminant_d65;
  else if (!parse_xyz(wpv, xyzw)) signal_error("Invalid white point", wpv);
  if (nilp(view)) default_vc(xyzw, vc);
  else if (!(consp(view) && parse_vc(view, xyzw, vc))) signal_error("Invalid viewing conditions", view);
}

void xyz_to_jch(const cmsCIEXYZ* xyz, cmsJCh* jch, const cmsViewingConditions* vc) {
  cmsHANDLE h = cmsCIECAM02Init(0, vc);
  cmsCIECAM02Forward(h, xyz, jch);
  cmsCIECAM02Done(h);
}
void jch_to_xyz(const cmsJCh* jch, cmsCIEXYZ* xyz, const cmsViewingConditions* vc) {
  cmsHANDLE h = cmsCIECAM02Init(0, vc);
  cmsCIECAM02Reverse(h, jch, xyz);
  cmsCIECAM02Done(h);
}
double deg2rad(double d) { return M_PI * d / 180.0; }
double rad2deg(double r) { return 180.0 * r / M_PI; }
void jch_to_jab(const cmsJCh* jch, Jab* jab, double FL, double c1, double c2) {
  double Mp = 43.86 * log(1.0 + c2 * (jch->C * sqrt(sqrt(FL))));
  jab->J = 1.7 * jch->J / (1.0 + (c1 * jch->J));
  jab->a = Mp * cos(deg2rad(jch->h));
  jab->b = Mp * sin(deg2rad(jch->h));
}
void jab_to_jch(const Jab* jab, cmsJCh* jch, double FL, double c1, double c2) {
  jch->J = jab->J / (1.0 + c1 * (100.0 - jab->J));
  jch->h = atan2(jab->b, jab->a);
  double Mp = hypot(jab->a, jab->b);
  jch->h = rad2deg(jch->h);
  if (jch->h < 0.0) jch->h += 360.0;
  jch->C = (exp(c2 * Mp) - 1.0) / (c2 * sqrt(sqrt(FL)));
}
double compute_FL(const cmsViewingConditions& vc) {
  double k = 1.0 / (1.0 + (5.0 * vc.La));
  double k4 = k * k * k * k;
  return vc.La * k4 + 0.1 * (1 - k4) * (1 - k4) * cbrt(5.0 * vc.La);
}
Value l3(double a, double b, double c) { return list3(make_float(a), make_float(b), make_float(c)); }
Value ov(const Opt<Value>& o) { return o ? *o : Qnil; }
double weight(const Opt<Value>& o) {
  if (!o || nilp(*o)) return 1.0;
  double d;
  if (!(num(*o) && (d = fl(*o)))) wrong_type(Q<"numberp">, *o);
  return d;
}
#endif
}  // namespace

EL_INIT(init_lcms) {
  DEFUN("lcms2-available-p", () -> bool { return ELISPP_HAVE_LCMS2; });
#if ELISPP_HAVE_LCMS2
  DEFUN("lcms-cie-de2000", (Value c1, Value c2, Opt<Value> kL, Opt<Value> kC, Opt<Value> kH) -> Value {
    double a[3], b[3];
    if (!(consp(c1) && parse3(c1, a, 1.0, false))) signal_error("Invalid color", c1);
    if (!(consp(c2) && parse3(c2, b, 1.0, false))) signal_error("Invalid color", c1);
    cmsCIELab L1{a[0], a[1], a[2]}, L2{b[0], b[1], b[2]};
    double Kl = weight(kL), Kc = weight(kC);
    // Emacs tests NILP (kL) for kH (sic).
    double Kh = (!kL || nilp(*kL)) ? 1.0 : weight(kH);
    return make_float(cmsCIE2000DeltaE(&L1, &L2, Kl, Kc, Kh));
  });
  DEFUN("lcms-xyz->jch", (Value color, Opt<Value> wp, Opt<Value> view) -> Value {
    cmsViewingConditions vc; cmsJCh jch; cmsCIEXYZ xyz, xyzw;
    if (!parse_xyz(color, &xyz)) signal_error("Invalid color", color);
    setup(ov(wp), ov(view), &xyzw, &vc);
    xyz_to_jch(&xyz, &jch, &vc);
    return l3(jch.J, jch.C, jch.h);
  });
  DEFUN("lcms-jch->xyz", (Value color, Opt<Value> wp, Opt<Value> view) -> Value {
    cmsViewingConditions vc; cmsJCh jch; cmsCIEXYZ xyz, xyzw;
    double d[3];
    if (!(consp(color) && parse3(color, d, 1.0, true))) signal_error("Invalid color", color);
    jch.J = d[0], jch.C = d[1], jch.h = d[2];
    setup(ov(wp), ov(view), &xyzw, &vc);
    jch_to_xyz(&jch, &xyz, &vc);
    return l3(xyz.X / 100.0, xyz.Y / 100.0, xyz.Z / 100.0);
  });
  DEFUN("lcms-jch->jab", (Value color, Opt<Value> wp, Opt<Value> view) -> Value {
    cmsViewingConditions vc; cmsJCh jch; cmsCIEXYZ xyzw; Jab jab;
    double d[3];
    if (!(consp(color) && parse3(color, d, 1.0, true))) signal_error("Invalid color", color);
    jch.J = d[0], jch.C = d[1], jch.h = d[2];
    setup(ov(wp), ov(view), &xyzw, &vc);
    jch_to_jab(&jch, &jab, compute_FL(vc), 0.007, 0.0228);
    return l3(jab.J, jab.a, jab.b);
  });
  DEFUN("lcms-jab->jch", (Value color, Opt<Value> wp, Opt<Value> view) -> Value {
    cmsViewingConditions vc; cmsJCh jch; cmsCIEXYZ xyzw; Jab jab;
    double d[3];
    if (!(consp(color) && parse3(color, d, 1.0, false))) signal_error("Invalid color", color);
    jab.J = d[0], jab.a = d[1], jab.b = d[2];
    setup(ov(wp), ov(view), &xyzw, &vc);
    jab_to_jch(&jab, &jch, compute_FL(vc), 0.007, 0.0228);
    return l3(jch.J, jch.C, jch.h);
  });
  DEFUN("lcms-cam02-ucs", (Value c1, Value c2, Opt<Value> wp, Opt<Value> view) -> Value {
    cmsViewingConditions vc; cmsJCh j1, j2; cmsCIEXYZ x1, x2, xyzw; Jab a1, a2;
    if (!parse_xyz(c1, &x1)) signal_error("Invalid color", c1);
    if (!parse_xyz(c2, &x2)) signal_error("Invalid color", c2);
    if (nilp(ov(wp))) xyzw = illuminant_d65;
    else if (!parse_xyz(*wp, &xyzw)) signal_error("Invalid white point", *wp);
    if (nilp(ov(view))) default_vc(&xyzw, &vc);
    else if (!(consp(*view) && parse_vc(*view, &xyzw, &vc))) signal_error("Invalid view conditions", *view);
    xyz_to_jch(&x1, &j1, &vc);
    xyz_to_jch(&x2, &j2, &vc);
    double FL = compute_FL(vc);
    jch_to_jab(&j1, &a1, FL, 0.007, 0.0228);
    jch_to_jab(&j2, &a2, FL, 0.007, 0.0228);
    return make_float(hypot(a2.J - a1.J, hypot(a2.a - a1.a, a2.b - a1.b)));
  });
  DEFUN("lcms-temp->white-point", (Value temperature) -> Value {
    if (!num(temperature)) wrong_type(Q<"numberp">, temperature);
    cmsCIExyY w; cmsCIEXYZ wp;
    if (!cmsWhitePointFromTemp(&w, fl(temperature))) signal_error("Invalid temperature", temperature);
    cmsxyY2XYZ(&wp, &w);
    return l3(wp.X, wp.Y, wp.Z);
  });
  funcall_lisp(Q<"provide">, {Q<"lcms2">});
#endif
}

}  // namespace el
