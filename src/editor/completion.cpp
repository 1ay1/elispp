// editor/completion.cpp — try-completion, all-completions, test-completion.
//
// A port of minibuf.c's algorithms, including the completion-ignore-case
// rules for choosing which candidate's case to return.
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value function_owner(Value);
bool bufferp_val(Value v);
template <class F> static void each_candidate(Value coll, F&& f);

static bool ignore_case() {
  Value v = find_symbol_value(Q<"completion-ignore-case">);
  return !nilp(v) && !(v == Qunbound);
}

static Value cand_string(Value x) {
  if (symbolp(x)) return xsymbol(x)->name;
  return x;
}

// Like Fcompare_strings on prefixes [0,n): t if equal, else ±(1+index).
static Value compare_prefix(const std::vector<int64_t>& a, const std::vector<int64_t>& b, size_t n, bool fold) {
  for (size_t i = 0; i < n; ++i) {
    int64_t x = i < a.size() ? a[i] : -1, y = i < b.size() ? b[i] : -1;
    if (fold) { x = upcase_char(x); y = upcase_char(y); }
    if (x != y) return make_fixnum(x < y ? -int64_t(i + 1) : int64_t(i + 1));
  }
  return Qt;
}

static bool regexps_match(Value s) {
  Value rl = find_symbol_value(Q<"completion-regexp-list">);
  if (!consp(rl)) return true;
  size_t depth = specpdl.size();
  specbind(Q<"case-fold-search">, boolv(ignore_case()));
  bool ok = true;
  for (Value l = rl; consp(l) && ok; l = XCDR(l))
    if (stringp(XCAR(l)) && nilp(funcall_lisp(Q<"string-match-p">, {XCAR(l), s}))) ok = false;
  unbind_to(depth);
  return ok;
}

// Calls f(element-string, pred-args...) for each candidate of COLLECTION,
// after applying PRED with the right calling convention for its type.
template <class F>
static void each_match(Value coll, Value pred, const std::vector<int64_t>& prefix, F&& f) {
  bool fold = ignore_case();
  // Fast reject (no case folding): compare the internal bytes of the
  // prefix first. Equal chars have equal internal encodings, so a byte
  // mismatch within the prefix's bytes means no match.
  std::string pbytes;
  bool fast = !fold;
  if (fast) {
    for (int64_t c : prefix) {
      if (c < 0x80) pbytes.push_back(char(c));
      else { fast = false; break; }   // keep the exact path for non-ASCII prefixes
    }
  }
  auto consider = [&](Value elt_str, std::initializer_list<Value> pred_args) {
    if (!stringp(elt_str)) return;
    if (fast) {
      std::string_view sv = xstring(elt_str)->sv();
      if (sv.size() < pbytes.size() || sv.compare(0, pbytes.size(), pbytes) != 0) return;
    }
    std::vector<int64_t> cs = string_to_chars(elt_str);
    if (cs.size() < prefix.size()) return;
    if (!(compare_prefix(cs, prefix, prefix.size(), fold) == Qt)) return;
    if (!regexps_match(elt_str)) return;
    if (!nilp(pred)) {
      Value buf[2];
      int64_t n = 0;
      for (Value a : pred_args) buf[n++] = a;
      if (nilp(funcall(pred, buf, n))) return;
    }
    f(elt_str, cs);
  };
  if (listp(coll)) {
    for (Value l = coll; consp(l); l = XCDR(l)) {
      Value e = XCAR(l);
      consider(cand_string(consp(e) ? XCAR(e) : e), {e});
    }
  } else if (pvecp(coll, PVec::Obarray)) {
    extern void obarray_symbols(Value ob, GcVec& out);   // obarray.cpp, mapatoms order
    GcVec syms;
    obarray_symbols(coll, syms);
    for (Value s : syms) consider(cand_string(s), {s});
  } else if (pvecp(coll, PVec::HashTable)) {
    Value pairs = Qnil;
    funcall_lisp(Q<"maphash">, {Q<"elispp--collect-pair">, coll});
    pairs = nreverse_list(find_symbol_value(Q<"elispp--collected">));
    set_internal(Q<"elispp--collected">, Qnil);
    GcRoot keep(pairs);
    for (Value l = pairs; consp(l); l = XCDR(l)) consider(cand_string(XCAR(XCAR(l))), {XCAR(XCAR(l)), XCDR(XCAR(l))});
  } else {
    wrong_type(Qsequencep, coll);
  }
}

static bool function_collection(Value coll) {
  if (listp(coll) && !nilp(coll)) return consp(coll) && XCAR(coll) == Qlambda;
  if (nilp(coll)) return false;
  return !pvecp(coll, PVec::Obarray) && !pvecp(coll, PVec::HashTable) && !nilp(funcall_lisp(Q<"functionp">, {coll}));
}

static Value try_completion(Value string, Value coll, Value pred) {
  check_string(string);
  if (function_collection(coll)) return funcall_lisp(coll, {string, pred, Qnil});
  bool fold = ignore_case();
  std::vector<int64_t> prefix = string_to_chars(string);
  Value bestmatch = Qnil;
  std::vector<int64_t> best;
  size_t bestsize = 0;
  int matchcount = 0;
  GcRoot keep(bestmatch);
  struct Stop {};
  try {
    each_match(coll, pred, prefix, [&](Value elt, const std::vector<int64_t>& cs) {
      if (nilp(bestmatch)) {
        matchcount = 1;
        bestmatch = elt;
        keep.v = elt;
        best = cs;
        bestsize = cs.size();
        return;
      }
      size_t compare = std::min(bestsize, cs.size());
      Value tem = compare_prefix(best, cs, compare, fold);
      size_t matchsize = tem == Qt ? compare : size_t(std::llabs(xfixnum(tem)) - 1);
      std::vector<int64_t> old_best = best;
      if (fold) {
        // An exact match except for case wins; among equally exact
        // matches, prefer one that keeps the case of the input.
        bool elt_exact = matchsize == cs.size(), best_exact = matchsize == best.size();
        if ((elt_exact && matchsize < best.size()) ||
            (elt_exact == best_exact && compare_prefix(cs, prefix, prefix.size(), false) == Qt &&
             !(compare_prefix(best, prefix, prefix.size(), false) == Qt))) {
          bestmatch = elt;
          keep.v = elt;
          best = cs;
        }
      }
      if (bestsize != cs.size() || bestsize != matchsize ||
          (fold && !(compare_prefix(old_best, cs, compare, false) == Qt)))
        matchcount += matchcount <= 1;   // don't count the same string twice
      bestsize = matchsize;
      if (matchsize <= prefix.size() && !fold && matchcount > 1) throw Stop{};
    });
  } catch (Stop&) {
  }
  if (nilp(bestmatch)) return Qnil;
  if (matchcount == 1 && equal(bestmatch, string)) return Qt;
  return Fsubstring(bestmatch, make_fixnum(0), make_fixnum(int64_t(bestsize)));
}

EL_INIT(init_completion) {
  defvar_lisp("completion-ignore-case", Qnil);
  defvar_lisp("completion-regexp-list", Qnil);
  defvar_lisp("minibuffer-completion-table", Qnil);
  defvar_lisp("minibuffer-completion-predicate", Qnil);
  defvar_lisp("minibuffer-completion-confirm", Qnil);
  defvar_lisp("minibuffer-allow-text-properties", Qnil);
  defvar_lisp("minibuffer-help-form", Qnil);
  defvar_lisp("minibuffer-history-variable", Q<"minibuffer-history">);
  defvar_lisp("minibuffer-history-position", Qnil);
  defvar_lisp("minibuffer-auto-raise", Qnil);
  defvar_lisp("minibuffer-setup-hook", Qnil);
  defvar_lisp("minibuffer-exit-hook", Qnil);
  defvar_lisp("history-length", make_fixnum(100));
  defvar_lisp("history-delete-duplicates", Qnil);
  defvar_lisp("history-add-new-input", Qt);
  defvar_lisp("enable-recursive-minibuffers", Qnil);
  defvar_lisp("read-buffer-function", Qnil);
  defvar_lisp("read-buffer-completion-ignore-case", Qnil);
  defvar_lisp("read-minibuffer-restore-windows", Qt);
  defvar_lisp("read-expression-history", Qnil);
  defvar_lisp("minibuffer-history", Qnil);
  defvar_lisp("completing-read-function", Q<"completing-read-default">);
  defvar_lisp("elispp--collected", Qnil);
  // Collection helpers for obarray/hash-table traversal.
  DEFUN("elispp--collect-sym", (Value s) -> Value {
    set_internal(Q<"elispp--collected">, cons(s, find_symbol_value(Q<"elispp--collected">)));
    return Qnil;
  });
  DEFUN("elispp--collect-pair", (Value k, Value v) -> Value {
    set_internal(Q<"elispp--collected">, cons(cons(k, v), find_symbol_value(Q<"elispp--collected">)));
    return Qnil;
  });

  DEFUN("try-completion", (Value string, Value coll, Opt<Value> pred) -> Value {
    return try_completion(string, coll, pred.value_or(Qnil));
  });
  DEFUN("all-completions", (Value string, Value coll, Opt<Value> pred, Opt<Value> hide) -> Value {
    check_string(string);
    if (function_collection(coll)) return funcall_lisp(coll, {string, pred.value_or(Qnil), Qt});
    GcVec out;
    each_match(coll, pred.value_or(Qnil), string_to_chars(string),
               [&](Value elt, const std::vector<int64_t>&) { out.push_back(elt); });
    Value r = Qnil;
    for (size_t i = out.size(); i-- > 0;) r = cons(out[i], r);
    return r;
  });
  DEFUN("test-completion", (Value string, Value coll, Opt<Value> pred) -> Value {
    check_string(string);
    if (function_collection(coll)) return funcall_lisp(coll, {string, pred.value_or(Qnil), Q<"lambda">});
    bool fold = ignore_case();
    std::vector<int64_t> s = string_to_chars(string);
    bool found = false;
    each_match(coll, pred.value_or(Qnil), s, [&](Value elt, const std::vector<int64_t>& cs) {
      if (cs.size() == s.size() && compare_prefix(cs, s, s.size(), fold) == Qt) found = true;
    });
    return boolv(found);
  });
  DEFUN("internal-complete-buffer", (Value string, Value pred, Value flag) -> Value {
    Value names = Qnil;
    for (Value l = funcall_lisp(Q<"buffer-list">, {}); consp(l); l = XCDR(l))
      names = cons(cons(funcall_lisp(Q<"buffer-name">, {XCAR(l)}), XCAR(l)), names);
    names = nreverse_list(names);
    GcRoot keep(names);
    if (nilp(flag)) return funcall_lisp(Q<"try-completion">, {string, names, pred});
    if (flag == Qt) {
      Value res = funcall_lisp(Q<"all-completions">, {string, names, pred});
      // minibuf.c: with nothing typed the internal buffers (" *temp*") are
      // left out, unless there are no others
      if (stringp(string) && xstring(string)->sv().empty()) {
        GcRoot keep_res(res);
        Value shown = Qnil;
        GcRoot keep_shown(shown);
        for (Value l = res; consp(l); l = XCDR(l))
          if (!(stringp(XCAR(l)) && xstring(XCAR(l))->sv().starts_with(' '))) shown = cons(XCAR(l), shown);
        if (!nilp(shown)) return nreverse_list(shown);
      }
      return res;
    }
    if (flag == Q<"lambda">) return funcall_lisp(Q<"test-completion">, {string, names, pred});
    if (flag == Q<"metadata">) {
      Value md = Qnil;
      GcRoot keep_md(md);
      Value sort = cons(Q<"cycle-sort-function">, Q<"identity">);
      md = cons(sort, md);
      Value cat = cons(Q<"category">, Q<"buffer">);
      md = cons(cat, md);
      return cons(Q<"metadata">, md);
    }
    return Qnil;
  });
  DEFUN("read-no-blanks-input", (Str prompt, Opt<Value> initial, Opt<Value> inherit) -> Value {
    return funcall_lisp(Q<"read-from-minibuffer">, {prompt});
  });
}

bool bufferp_val(Value v) { return pvecp(v, PVec::Buffer); }

}  // namespace el
