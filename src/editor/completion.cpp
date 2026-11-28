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
  auto consider = [&](Value elt_str, std::initializer_list<Value> pred_args) {
    if (!stringp(elt_str)) return;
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
    Value syms = Qnil;
    funcall_lisp(Q<"mapatoms">, {Q<"elispp--collect-sym">, coll});
    syms = find_symbol_value(Q<"elispp--collected">);
    set_internal(Q<"elispp--collected">, Qnil);
    GcRoot keep(syms);
    for (Value l = syms; consp(l); l = XCDR(l)) consider(cand_string(XCAR(l)), {XCAR(l)});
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
    if (fold) {
      bool elt_exact = matchsize == cs.size(), best_exact = matchsize == best.size();
      bool replace = (elt_exact && matchsize < best.size()) ||
                     (elt_exact == best_exact && compare_prefix(cs, prefix, prefix.size(), false) == Qt &&
                      !(compare_prefix(best, prefix, prefix.size(), false) == Qt));
      if (replace) {
        bestmatch = elt;
        keep.v = elt;
        best = cs;
      }
    }
    if (bestsize != cs.size() || bestsize != matchsize) ++matchcount;
    else if (!(equal(elt, bestmatch))) ++matchcount;
    bestsize = matchsize;
  });
  if (nilp(bestmatch)) return Qnil;
  if (fold && bestsize == prefix.size() && best.size() > bestsize) return string;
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
    if (flag == Qt) return funcall_lisp(Q<"all-completions">, {string, names, pred});
    if (flag == Q<"lambda">) return funcall_lisp(Q<"test-completion">, {string, names, pred});
    return Qnil;
  });
  DEFUN("minibufferp", (Opt<Value> buf, Opt<Value> live) -> bool { return false; });
  DEFUN("minibuffer-depth", () -> int64_t { return 0; });
  DEFUN("minibuffer-prompt", () -> Value { return Qnil; });
  DEFUN("minibuffer-prompt-end", () -> Value { return funcall_lisp(Q<"point-min">, {}); });
  DEFUN("minibuffer-contents", () -> Value { return funcall_lisp(Q<"buffer-string">, {}); });
  DEFUN("minibuffer-contents-no-properties", () -> Value {
    return funcall_lisp(Q<"buffer-substring-no-properties">, {funcall_lisp(Q<"point-min">, {}), funcall_lisp(Q<"point-max">, {})});
  });
  DEFUN("innermost-minibuffer-p", (Opt<Value> buf) -> bool { return false; });
  DEFUN("minibuffer-innermost-command-loop-p", (Opt<Value> buf) -> bool { return false; });
  DEFUN("abort-minibuffers", () -> Value { return Qnil; });
  DEFUN("set-minibuffer-window", (Value w) -> Value { return Qnil; });
  DEFUN("active-minibuffer-window", () -> Value { return Qnil; });
  // Reading from the minibuffer is the host's job; batch reads a line.
  DEFUN("read-from-minibuffer", (Str prompt, Opt<Value> initial, Opt<Value> keymap, Opt<Value> read,
                                 Opt<Value> hist, Opt<Value> dflt, Opt<Value> inherit) -> Value {
    extern Value read_stdin_line();
    funcall_lisp(Q<"princ">, {prompt});
    extern void flush_output();
    flush_output();   // the printer buffers stdout itself
    Value line = read_stdin_line();
    if (nilp(line)) xsignal1(Q<"end-of-file">, make_string_auto("Error reading from stdin"));
    if (read) return car(funcall_lisp(Q<"read-from-string">, {line}));
    return line;
  });
  DEFUN("read-string", (Str prompt, Opt<Value> initial, Opt<Value> hist, Opt<Value> dflt, Opt<Value> inherit) -> Value {
    Value r = funcall_lisp(Q<"read-from-minibuffer">, {prompt});
    if (xstring(r)->size == 0 && dflt) return consp(*dflt) ? XCAR(*dflt) : *dflt;
    return r;
  });
  DEFUN("read-no-blanks-input", (Str prompt, Opt<Value> initial, Opt<Value> inherit) -> Value {
    return funcall_lisp(Q<"read-from-minibuffer">, {prompt});
  });
  DEFUN("completing-read", (Str prompt, Value coll, Opt<Value> pred, Opt<Value> req, Opt<Value> initial,
                            Opt<Value> hist, Opt<Value> dflt, Opt<Value> inherit) -> Value {
    Value r = funcall_lisp(Q<"read-from-minibuffer">, {prompt});
    if (xstring(r)->size == 0 && dflt) return consp(*dflt) ? XCAR(*dflt) : *dflt;
    return r;
  });
  DEFUN("read-buffer", (Str prompt, Opt<Value> dflt, Opt<Value> req, Opt<Value> pred) -> Value {
    Value r = funcall_lisp(Q<"read-from-minibuffer">, {prompt});
    if (xstring(r)->size == 0 && dflt) return bufferp_val(*dflt) ? funcall_lisp(Q<"buffer-name">, {*dflt}) : *dflt;
    return r;
  });
  DEFUN("read-command", (Str prompt, Opt<Value> dflt) -> Value { return intern(xstring(funcall_lisp(Q<"read-from-minibuffer">, {prompt}))->sv()); });
  DEFUN("read-variable", (Str prompt, Opt<Value> dflt) -> Value { return intern(xstring(funcall_lisp(Q<"read-from-minibuffer">, {prompt}))->sv()); });
}

bool bufferp_val(Value v) { return pvecp(v, PVec::Buffer); }

}  // namespace el
