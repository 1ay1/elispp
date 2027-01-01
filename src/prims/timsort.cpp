// prims/timsort.cpp — a port of GNU Emacs's sort.c (timsort with powersort
// merge policy, galloping, KEY arrays), so `sort' makes exactly the same
// sequence of predicate calls as Emacs: the same results for inconsistent
// predicates, the same first `value<' type-mismatch, the same call counts.
//
// GC: the sequence, the keys and the merge temp storage all live in rooted
// GcVecs; the predicate runs Lisp, which can collect. Non-local exits are
// C++ exceptions: merge_lo/merge_hi copy elements still held in temp storage
// back into the sequence before rethrowing (sort.c's cleanup_mem), so the
// sequence always stays a permutation of the input.
#include <cstring>
#include "gc/heap.hpp"
#include "prims/defun.hpp"

namespace el {

bool value_less(Value a, Value b);   // lists.cpp
int compare_strings(Value a, Value b);   // strings.cpp

namespace {

void reverse_slice(Value* lo, Value* hi) {
  --hi;
  while (lo < hi) {
    Value t = *lo;
    *lo = *hi;
    *hi = t;
    ++lo;
    --hi;
  }
}

struct sortslice {
  Value* keys;
  Value* values;   // nullptr when the keys are the values
};

inline void ss_copy(sortslice* s1, ptrdiff_t i, sortslice* s2, ptrdiff_t j) {
  s1->keys[i] = s2->keys[j];
  if (s1->values) s1->values[i] = s2->values[j];
}
inline void ss_copy_incr(sortslice* dst, sortslice* src) {
  *dst->keys++ = *src->keys++;
  if (dst->values) *dst->values++ = *src->values++;
}
inline void ss_copy_decr(sortslice* dst, sortslice* src) {
  *dst->keys-- = *src->keys--;
  if (dst->values) *dst->values-- = *src->values--;
}
inline void ss_memcpy(sortslice* s1, ptrdiff_t i, sortslice* s2, ptrdiff_t j, ptrdiff_t n) {
  std::memcpy(&s1->keys[i], &s2->keys[j], sizeof(Value) * size_t(n));
  if (s1->values) std::memcpy(&s1->values[i], &s2->values[j], sizeof(Value) * size_t(n));
}
inline void ss_memmove(sortslice* s1, ptrdiff_t i, sortslice* s2, ptrdiff_t j, ptrdiff_t n) {
  std::memmove(&s1->keys[i], &s2->keys[j], sizeof(Value) * size_t(n));
  if (s1->values) std::memmove(&s1->values[i], &s2->values[j], sizeof(Value) * size_t(n));
}
inline void ss_advance(sortslice* s, ptrdiff_t n) {
  s->keys += n;
  if (s->values) s->values += n;
}

constexpr int MAX_MERGE_PENDING = 64;
constexpr ptrdiff_t GALLOP_WIN_MIN = 7;
constexpr ptrdiff_t MERGESTATE_TEMP_SIZE = 256;

struct stretch {
  sortslice base;
  ptrdiff_t len;
  int power;
};
struct reloc {
  sortslice* src;
  sortslice* dst;
  ptrdiff_t* size;
  int order;   // -1 in merge_lo, +1 in merge_hi, 0 otherwise
};

struct merge_state {
  Value* basekeys;
  ptrdiff_t listlen;
  int n;
  stretch pending[MAX_MERGE_PENDING];
  ptrdiff_t min_gallop;
  sortslice a;
  ptrdiff_t alloced;
  GcVec temp;   // backs `a' (keys, then values when keyed)
  reloc rl;
  Value predicate;   // nil: value<
  bool by_string = false;   // it is string-lessp itself
};

inline bool inorder(merge_state* ms, Value a, Value b) {
  if (nilp(ms->predicate)) return value_less(a, b);
  if (ms->by_string && stringp(a) && stringp(b)) return compare_strings(a, b) < 0;
  return !nilp(funcall_lisp(ms->predicate, {a, b}));
}

void binarysort(merge_state* ms, sortslice lo, const Value* hi, Value* start) {
  if (lo.keys == start) ++start;
  for (; start < hi; ++start) {
    Value* l = lo.keys;
    Value* r = start;
    Value pivot = *r;
    do {
      Value* p = l + ((r - l) >> 1);
      if (inorder(ms, pivot, *p)) r = p;
      else l = p + 1;
    } while (l < r);
    for (Value* p = start; p > l; --p) p[0] = p[-1];
    *l = pivot;
    if (lo.values) {
      ptrdiff_t offset = lo.values - lo.keys;
      Value* p = start + offset;
      pivot = *p;
      l += offset;
      for (Value* q = start + offset; q > l; --q) q[0] = q[-1];
      *l = pivot;
    }
  }
}

ptrdiff_t count_run(merge_state* ms, Value* lo, const Value* hi, bool* descending) {
  *descending = false;
  ++lo;
  ptrdiff_t n = 1;
  if (lo == hi) return n;
  n = 2;
  if (inorder(ms, lo[0], lo[-1])) {
    *descending = true;
    for (lo = lo + 1; lo < hi; ++lo, ++n)
      if (!inorder(ms, lo[0], lo[-1])) break;
  } else {
    for (lo = lo + 1; lo < hi; ++lo, ++n)
      if (inorder(ms, lo[0], lo[-1])) break;
  }
  return n;
}

ptrdiff_t gallop_left(merge_state* ms, const Value key, Value* a, const ptrdiff_t n, const ptrdiff_t hint) {
  a += hint;
  ptrdiff_t lastofs = 0, ofs = 1;
  if (inorder(ms, *a, key)) {
    const ptrdiff_t maxofs = n - hint;
    while (ofs < maxofs) {
      if (inorder(ms, a[ofs], key)) {
        lastofs = ofs;
        ofs = (ofs << 1) + 1;
      } else break;
    }
    if (ofs > maxofs) ofs = maxofs;
    lastofs += hint;
    ofs += hint;
  } else {
    const ptrdiff_t maxofs = hint + 1;
    while (ofs < maxofs) {
      if (inorder(ms, a[-ofs], key)) break;
      lastofs = ofs;
      ofs = (ofs << 1) + 1;
    }
    if (ofs > maxofs) ofs = maxofs;
    ptrdiff_t k = lastofs;
    lastofs = hint - ofs;
    ofs = hint - k;
  }
  a -= hint;
  ++lastofs;
  while (lastofs < ofs) {
    ptrdiff_t m = lastofs + ((ofs - lastofs) >> 1);
    if (inorder(ms, a[m], key)) lastofs = m + 1;
    else ofs = m;
  }
  return ofs;
}

ptrdiff_t gallop_right(merge_state* ms, const Value key, Value* a, const ptrdiff_t n, const ptrdiff_t hint) {
  a += hint;
  ptrdiff_t lastofs = 0, ofs = 1;
  if (inorder(ms, key, *a)) {
    const ptrdiff_t maxofs = hint + 1;
    while (ofs < maxofs) {
      if (inorder(ms, key, a[-ofs])) {
        lastofs = ofs;
        ofs = (ofs << 1) + 1;
      } else break;
    }
    if (ofs > maxofs) ofs = maxofs;
    ptrdiff_t k = lastofs;
    lastofs = hint - ofs;
    ofs = hint - k;
  } else {
    const ptrdiff_t maxofs = n - hint;
    while (ofs < maxofs) {
      if (inorder(ms, key, a[ofs])) break;
      lastofs = ofs;
      ofs = (ofs << 1) + 1;
    }
    if (ofs > maxofs) ofs = maxofs;
    lastofs += hint;
    ofs += hint;
  }
  a -= hint;
  ++lastofs;
  while (lastofs < ofs) {
    ptrdiff_t m = lastofs + ((ofs - lastofs) >> 1);
    if (inorder(ms, key, a[m])) ofs = m;
    else lastofs = m + 1;
  }
  return ofs;
}

void merge_init(merge_state* ms, const ptrdiff_t list_size, sortslice* lo, Value predicate) {
  bool keyed = lo->values != nullptr;
  ms->alloced = keyed ? std::min<ptrdiff_t>((list_size + 1) / 2, MERGESTATE_TEMP_SIZE / 2) : MERGESTATE_TEMP_SIZE;
  ms->temp.assign(size_t(keyed ? 2 * ms->alloced : ms->alloced), Qnil);
  ms->a.keys = ms->temp.data();
  ms->a.values = keyed ? ms->temp.data() + ms->alloced : nullptr;
  ms->n = 0;
  ms->min_gallop = GALLOP_WIN_MIN;
  ms->listlen = list_size;
  ms->basekeys = lo->keys;
  ms->predicate = predicate;
  ms->by_string = pvecp(predicate, PVec::Subr) && std::strcmp(static_cast<Subr*>(xvec(predicate))->name, "string-lessp") == 0;
  ms->rl = {nullptr, nullptr, nullptr, 0};
}

// cleanup_mem: on a non-local exit mid-merge, put the elements that only
// live in temp storage back into the list.
void reloc_restore(merge_state* ms) {
  if (ms->rl.order != 0 && *ms->rl.size > 0) {
    Value* src = ms->rl.src->values ? ms->rl.src->values : ms->rl.src->keys;
    Value* dst = ms->rl.dst->values ? ms->rl.dst->values : ms->rl.dst->keys;
    ptrdiff_t n = *ms->rl.size;
    ptrdiff_t shift = ms->rl.order == -1 ? 0 : n - 1;
    std::memcpy(dst - shift, src, sizeof(Value) * size_t(n));
  }
  ms->rl = {nullptr, nullptr, nullptr, 0};
}

void needmem(merge_state* ms, ptrdiff_t need) {
  if (need <= ms->alloced) return;
  bool keyed = ms->a.values != nullptr;
  ms->temp.assign(size_t(keyed ? 2 * need : need), Qnil);
  ms->alloced = need;
  ms->a.keys = ms->temp.data();
  ms->a.values = keyed ? ms->temp.data() + need : nullptr;
}

void merge_lo(merge_state* ms, sortslice ssa, ptrdiff_t na, sortslice ssb, ptrdiff_t nb) {
  needmem(ms, na);
  ss_memcpy(&ms->a, 0, &ssa, 0, na);
  sortslice dest = ssa;
  ssa = ms->a;
  ms->rl = {&ssa, &dest, &na, -1};
  try {
    ss_copy_incr(&dest, &ssb);
    --nb;
    if (nb == 0) goto Succeed;
    if (na == 1) goto CopyB;
    {
      ptrdiff_t min_gallop = ms->min_gallop;
      for (;;) {
        ptrdiff_t acount = 0, bcount = 0;
        for (;;) {
          if (inorder(ms, ssb.keys[0], ssa.keys[0])) {
            ss_copy_incr(&dest, &ssb);
            ++bcount;
            acount = 0;
            --nb;
            if (nb == 0) goto Succeed;
            if (bcount >= min_gallop) break;
          } else {
            ss_copy_incr(&dest, &ssa);
            ++acount;
            bcount = 0;
            --na;
            if (na == 1) goto CopyB;
            if (acount >= min_gallop) break;
          }
        }
        ++min_gallop;
        do {
          min_gallop -= min_gallop > 1;
          ms->min_gallop = min_gallop;
          ptrdiff_t k = gallop_right(ms, ssb.keys[0], ssa.keys, na, 0);
          acount = k;
          if (k) {
            ss_memcpy(&dest, 0, &ssa, 0, k);
            ss_advance(&dest, k);
            ss_advance(&ssa, k);
            na -= k;
            if (na == 1) goto CopyB;
            if (na == 0) goto Succeed;
          }
          ss_copy_incr(&dest, &ssb);
          --nb;
          if (nb == 0) goto Succeed;
          k = gallop_left(ms, ssa.keys[0], ssb.keys, nb, 0);
          bcount = k;
          if (k) {
            ss_memmove(&dest, 0, &ssb, 0, k);
            ss_advance(&dest, k);
            ss_advance(&ssb, k);
            nb -= k;
            if (nb == 0) goto Succeed;
          }
          ss_copy_incr(&dest, &ssa);
          --na;
          if (na == 1) goto CopyB;
        } while (acount >= GALLOP_WIN_MIN || bcount >= GALLOP_WIN_MIN);
        ++min_gallop;
        ms->min_gallop = min_gallop;
      }
    }
  } catch (...) {
    reloc_restore(ms);
    throw;
  }
Succeed:
  ms->rl = {nullptr, nullptr, nullptr, 0};
  if (na) ss_memcpy(&dest, 0, &ssa, 0, na);
  return;
CopyB:
  ms->rl = {nullptr, nullptr, nullptr, 0};
  ss_memmove(&dest, 0, &ssb, 0, nb);
  ss_copy(&dest, nb, &ssa, 0);
}

void merge_hi(merge_state* ms, sortslice ssa, ptrdiff_t na, sortslice ssb, ptrdiff_t nb) {
  needmem(ms, nb);
  sortslice dest = ssb;
  ss_advance(&dest, nb - 1);
  ss_memcpy(&ms->a, 0, &ssb, 0, nb);
  sortslice basea = ssa;
  sortslice baseb = ms->a;
  ssb.keys = ms->a.keys + nb - 1;
  if (ssb.values) ssb.values = ms->a.values + nb - 1;
  ss_advance(&ssa, na - 1);
  ms->rl = {&baseb, &dest, &nb, 1};
  try {
    ss_copy_decr(&dest, &ssa);
    --na;
    if (na == 0) goto Succeed;
    if (nb == 1) goto CopyA;
    {
      ptrdiff_t min_gallop = ms->min_gallop;
      for (;;) {
        ptrdiff_t acount = 0, bcount = 0;
        for (;;) {
          if (inorder(ms, ssb.keys[0], ssa.keys[0])) {
            ss_copy_decr(&dest, &ssa);
            ++acount;
            bcount = 0;
            --na;
            if (na == 0) goto Succeed;
            if (acount >= min_gallop) break;
          } else {
            ss_copy_decr(&dest, &ssb);
            ++bcount;
            acount = 0;
            --nb;
            if (nb == 1) goto CopyA;
            if (bcount >= min_gallop) break;
          }
        }
        ++min_gallop;
        do {
          min_gallop -= min_gallop > 1;
          ms->min_gallop = min_gallop;
          ptrdiff_t k = gallop_right(ms, ssb.keys[0], basea.keys, na, na - 1);
          k = na - k;
          acount = k;
          if (k) {
            ss_advance(&dest, -k);
            ss_advance(&ssa, -k);
            ss_memmove(&dest, 1, &ssa, 1, k);
            na -= k;
            if (na == 0) goto Succeed;
          }
          ss_copy_decr(&dest, &ssb);
          --nb;
          if (nb == 1) goto CopyA;
          k = gallop_left(ms, ssa.keys[0], baseb.keys, nb, nb - 1);
          k = nb - k;
          bcount = k;
          if (k) {
            ss_advance(&dest, -k);
            ss_advance(&ssb, -k);
            ss_memcpy(&dest, 1, &ssb, 1, k);
            nb -= k;
            if (nb == 1) goto CopyA;
            if (nb == 0) goto Succeed;
          }
          ss_copy_decr(&dest, &ssa);
          --na;
          if (na == 0) goto Succeed;
        } while (acount >= GALLOP_WIN_MIN || bcount >= GALLOP_WIN_MIN);
        ++min_gallop;
        ms->min_gallop = min_gallop;
      }
    }
  } catch (...) {
    reloc_restore(ms);
    throw;
  }
Succeed:
  ms->rl = {nullptr, nullptr, nullptr, 0};
  if (nb) ss_memcpy(&dest, -(nb - 1), &baseb, 0, nb);
  return;
CopyA:
  ms->rl = {nullptr, nullptr, nullptr, 0};
  ss_memmove(&dest, 1 - na, &ssa, 1 - na, na);
  ss_advance(&dest, -na);
  ss_advance(&ssa, -na);
  ss_copy(&dest, 0, &ssb, 0);
}

void merge_at(merge_state* ms, const ptrdiff_t i) {
  sortslice ssa = ms->pending[i].base;
  ptrdiff_t na = ms->pending[i].len;
  sortslice ssb = ms->pending[i + 1].base;
  ptrdiff_t nb = ms->pending[i + 1].len;
  ms->pending[i].len = na + nb;
  if (i == ms->n - 3) ms->pending[i + 1] = ms->pending[i + 2];
  --ms->n;
  ptrdiff_t k = gallop_right(ms, *ssb.keys, ssa.keys, na, 0);
  ss_advance(&ssa, k);
  na -= k;
  if (na == 0) return;
  nb = gallop_left(ms, ssa.keys[na - 1], ssb.keys, nb, nb - 1);
  if (nb == 0) return;
  if (na <= nb) merge_lo(ms, ssa, na, ssb, nb);
  else merge_hi(ms, ssa, na, ssb, nb);
}

int powerloop(const ptrdiff_t s1, const ptrdiff_t n1, const ptrdiff_t n2, const ptrdiff_t n) {
  ptrdiff_t a = 2 * s1 + n1;
  ptrdiff_t b = a + n1 + n2;
  int result = 0;
  for (;;) {
    ++result;
    if (a >= n) {
      a -= n;
      b -= n;
    } else if (b >= n) {
      break;
    }
    a <<= 1;
    b <<= 1;
  }
  return result;
}

void found_new_run(merge_state* ms, const ptrdiff_t n2) {
  if (ms->n) {
    stretch* p = ms->pending;
    ptrdiff_t s1 = p[ms->n - 1].base.keys - ms->basekeys;
    ptrdiff_t n1 = p[ms->n - 1].len;
    int power = powerloop(s1, n1, n2, ms->listlen);
    while (ms->n > 1 && p[ms->n - 2].power > power) merge_at(ms, ms->n - 2);
    p[ms->n - 1].power = power;
  }
}

void merge_force_collapse(merge_state* ms) {
  stretch* p = ms->pending;
  while (ms->n > 1) {
    ptrdiff_t n = ms->n - 2;
    if (n > 0 && p[n - 1].len < p[n + 1].len) --n;
    merge_at(ms, n);
  }
}

ptrdiff_t merge_compute_minrun(ptrdiff_t n) {
  ptrdiff_t r = 0;
  while (n >= 64) {
    r |= n & 1;
    n >>= 1;
  }
  return n + r;
}

void reverse_sortslice(sortslice* s, const ptrdiff_t n) {
  reverse_slice(s->keys, &s->keys[n]);
  if (s->values) reverse_slice(s->values, &s->values[n]);
}

// sort.c resolve_fun: resolve a symbol's function once (not autoloads).
Value resolve_fun(Value fun) {
  if (symbolp(fun)) {
    Value f = xsymbol(fun)->function;
    if (symbolp(f) && !nilp(f)) {
      for (int guard = 0; symbolp(f) && !nilp(f) && guard < 100; ++guard) f = xsymbol(f)->function;
    }
    if (!nilp(f) && !(consp(f) && XCAR(f) == Qautoload)) fun = f;
  }
  return fun;
}

}  // namespace

// Sort SEQ[0..LENGTH) in place. PREDICATE nil means value<, KEYFUNC nil
// means identity. SEQ must be rooted (a GcVec's storage).
void tim_sort(Value predicate, Value keyfunc, Value* seq, const ptrdiff_t length, bool reverse) {
  if (predicate == Q<"value<">) predicate = Qnil;
  if (!nilp(predicate)) predicate = resolve_fun(predicate);
  if (keyfunc == Q<"identity">) keyfunc = Qnil;
  GcRoot kp(predicate), kk(keyfunc);

  if (reverse && 0 < length) reverse_slice(seq, seq + length);   // preserve stability

  sortslice lo;
  GcVec keys;
  if (nilp(keyfunc)) {
    lo.keys = seq;
    lo.values = nullptr;
  } else {
    keyfunc = resolve_fun(keyfunc);
    keys.assign(size_t(length), Qnil);
    lo.keys = keys.data();
    lo.values = seq;
  }
  merge_state ms;
  merge_init(&ms, length, &lo, predicate);
  if (!nilp(keyfunc))
    for (ptrdiff_t i = 0; i < length; i++) keys[size_t(i)] = funcall_lisp(keyfunc, {seq[i]});

  const ptrdiff_t minrun = merge_compute_minrun(length);
  ptrdiff_t nremaining = length;
  do {
    bool descending;
    ptrdiff_t n = count_run(&ms, lo.keys, lo.keys + nremaining, &descending);
    if (descending) reverse_sortslice(&lo, n);
    if (n < minrun) {
      const ptrdiff_t force = std::min(nremaining, minrun);
      binarysort(&ms, lo, lo.keys + force, lo.keys + n);
      n = force;
    }
    found_new_run(&ms, n);
    ms.pending[ms.n].base = lo;
    ms.pending[ms.n].len = n;
    ++ms.n;
    ss_advance(&lo, n);
    nremaining -= n;
  } while (nremaining);

  merge_force_collapse(&ms);
  if (reverse) reverse_slice(seq, seq + length);
}

}  // namespace el
