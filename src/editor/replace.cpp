// editor/replace.cpp — replace-region-contents (editfns.c): replace a
// region with another text non-destructively, changing only the runs that
// differ (a Myers diff, like compareseq), so markers, point, properties and
// overlays in unchanged text stay put.
#include <algorithm>
#include <chrono>
#include <vector>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "prims/defun.hpp"

namespace el {

void replace_range_text(BufferObj* b, int64_t from, int64_t to, BufferObj* src, int64_t sbeg, int64_t send);

// Myers' O(ND) diff over A[0..n) and B[0..m). Sets del[i] / ins[j] for the
// elements not in the common subsequence. Returns false if the edit
// distance exceeds MAX_D (the caller then replaces the whole range).
static bool myers(const char32_t* a, int64_t n, const char32_t* bb, int64_t m, int64_t max_d,
                  std::vector<char>& del, std::vector<char>& ins) {
  int64_t off = n + m + 1;
  std::vector<int64_t> v(size_t(2 * off + 1), 0);
  std::vector<std::vector<int64_t>> trace;   // trace[d][k + d] = V[k] before step d
  int64_t found = -1;
  for (int64_t d = 0; d <= std::min(max_d, n + m); ++d) {
    trace.emplace_back(v.begin() + (off - d), v.begin() + (off + d + 1));
    for (int64_t k = -d; k <= d; k += 2) {
      int64_t x;
      if (k == -d || (k != d && v[size_t(off + k - 1)] < v[size_t(off + k + 1)])) x = v[size_t(off + k + 1)];
      else x = v[size_t(off + k - 1)] + 1;
      int64_t y = x - k;
      while (x < n && y < m && a[x] == bb[y]) ++x, ++y;
      v[size_t(off + k)] = x;
      if (x >= n && y >= m) { found = d; break; }
    }
    if (found >= 0) break;
  }
  if (found < 0) return false;
  // Backtrack: trace[d] is V before step d.
  int64_t x = n, y = m;
  for (int64_t d = found; d > 0; --d) {
    const std::vector<int64_t>& tv = trace[size_t(d)];
    auto pv = [&](int64_t k) { return tv[size_t(k + d)]; };
    int64_t k = x - y;
    int64_t pk = (k == -d || (k != d && pv(k - 1) < pv(k + 1))) ? k + 1 : k - 1;
    int64_t px = pv(pk), py = px - pk;
    while (x > px && y > py) --x, --y;   // snake
    if (pk == k + 1) ins[size_t(--y)] = 1;   // came down: insertion of b[y]
    else del[size_t(--x)] = 1;               // came right: deletion of a[x]
    x = px, y = py;
  }
  return true;
}

EL_INIT_PRIO(init_replace, 200) {
  DEFUN("replace-region-contents", (Value beg, Value end, Value source, Opt<Value> max_secs, Opt<Value> max_costs,
                                    Opt<Value> inherit) -> Value {
    BufferObj* a = current_buffer();
    int64_t min_a = position_arg(beg), e = position_arg(end);
    if (min_a > e) std::swap(min_a, e);
    if (min_a < a->begv || e > a->zv) args_out_of_range(beg, end);
    GcRoot keep_src(source);
    if (!nilp(funcall_lisp(Q<"functionp">, {source}))) {
      // editfns.c: call SOURCE with the buffer narrowed to the region,
      // inside save-excursion/save-restriction.
      Value r = funcall_lisp(Q<"eval">, {list({Q<"save-excursion">, list({Q<"save-restriction">,
        list3(Q<"narrow-to-region">, make_fixnum(min_a), make_fixnum(e)),
        list2(Q<"funcall">, list2(Qquote, source))})}), Qt});
      source = r;
    }
    Value tmpbuf = Qnil;
    GcRoot keep_tmp(tmpbuf);
    BufferObj* b;
    int64_t min_b, end_b;
    if (stringp(source)) {
      tmpbuf = funcall_lisp(Q<"generate-new-buffer">, {make_string_auto(" *replace-tmp*"), Qt});
      Value saved = current_buffer_value();
      funcall_lisp(Q<"set-buffer">, {tmpbuf});
      funcall_lisp(Q<"insert">, {source});
      funcall_lisp(Q<"set-buffer">, {saved});
      b = native_of<BufferObj>(tmpbuf);
      min_b = 1;
      end_b = b->z();
    } else if (pvecp(source, PVec::Buffer)) {
      b = native_of<BufferObj>(source);
      min_b = b->begv;
      end_b = b->zv;
    } else if (vectorp(source) && xvector(source)->size >= 3 && pvecp(xvector(source)->items()[0], PVec::Buffer)) {
      b = native_of<BufferObj>(xvector(source)->items()[0]);
      min_b = position_arg(xvector(source)->items()[1]);
      end_b = position_arg(xvector(source)->items()[2]);
      if (min_b > end_b || min_b < b->begv || end_b > b->zv)
        args_out_of_range(xvector(source)->items()[1], xvector(source)->items()[2]);
    } else {
      wrong_type(list3(Q<"or">, Qstring, Q<"buffer">), source);
    }
    struct Kill {
      Value& t;
      ~Kill() { if (!nilp(t)) funcall_lisp(Q<"kill-buffer">, {t}); }
    } kill{tmpbuf};
    if (!b->live) error("Selecting deleted buffer");
    int64_t size_a = e - min_a, size_b = end_b - min_b;
    if (size_a == 0 && size_b == 0) return Qt;
    bool zero = (max_secs && *max_secs == make_fixnum(0)) || (max_costs && *max_costs == make_fixnum(0));
    if (size_a == 0 || size_b == 0 || zero) {
      replace_range_text(a, min_a, e, b, min_b, end_b);
      return Qt;
    }
    if (a == b) error("Cannot replace a buffer with itself");

    // Common prefix and suffix need no diffing.
    const std::u32string text_a = a->text.substr(size_t(min_a - 1), size_t(size_a)), text_b = b->text.substr(size_t(min_b - 1), size_t(size_b));
    const char32_t *ta = text_a.data(), *tb = text_b.data();
    int64_t pre = 0;
    while (pre < size_a && pre < size_b && ta[pre] == tb[pre]) ++pre;
    int64_t suf = 0;
    while (suf < size_a - pre && suf < size_b - pre && ta[size_a - 1 - suf] == tb[size_b - 1 - suf]) ++suf;
    int64_t n = size_a - pre - suf, m = size_b - pre - suf;
    std::vector<char> del(size_t(size_a), 0), ins(size_t(size_b), 0);
    std::vector<char> dl(size_t(n), 0), il(size_t(m), 0);
    int64_t max_d = 3000;
    if (max_costs && fixnump(*max_costs)) max_d = std::max<int64_t>(1, std::min<int64_t>(max_d, xfixnum(*max_costs)));
    if (!myers(ta + pre, n, tb + pre, m, max_d, dl, il)) {
      std::fill(dl.begin(), dl.end(), 1);
      std::fill(il.begin(), il.end(), 1);
    }
    std::copy(dl.begin(), dl.end(), del.begin() + pre);
    std::copy(il.begin(), il.end(), ins.begin() + pre);

    funcall_lisp(Q<"undo-boundary">, {});
    size_t depth = specpdl_depth();
    bool hooks = nilp(find_symbol_value(Q<"inhibit-modification-hooks">));
    try {
      if (hooks) {
        modify_begin(a, min_a, min_a + size_a);
        specbind(Q<"inhibit-modification-hooks">, Qt);
      }
      // Walk backwards, so earlier positions stay valid.
      int64_t i = size_a, j = size_b;
      while (i >= 0 || j >= 0) {
        if ((i > 0 && del[size_t(i - 1)]) || (j > 0 && ins[size_t(j - 1)])) {
          int64_t end_a = min_a + i, eb = min_b + j;
          while (i > 0 && del[size_t(i - 1)]) --i;
          while (j > 0 && ins[size_t(j - 1)]) --j;
          replace_range_text(a, min_a + i, end_a, b, min_b + j, eb);
        }
        --i;
        --j;
      }
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    if (hooks) modify_end(a, min_a, min_a + size_b, size_a);
    return Qt;
  });
  DEFUN("replace-buffer-contents", (Value source, Opt<Value> max_secs, Opt<Value> max_costs) -> Value {
    BufferObj* a = current_buffer();
    return funcall_lisp(Q<"replace-region-contents">, {make_fixnum(a->begv), make_fixnum(a->zv),
                                                       funcall_lisp(Q<"get-buffer">, {source}),
                                                       max_secs.value_or(Qnil), max_costs.value_or(Qnil)});
  });
}

}  // namespace el
