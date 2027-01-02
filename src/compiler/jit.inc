// jit.inc — machine code for the plain stretches of byte-code (part of bytecode.cpp).
//
// What a loop over numbers or a list spends in the interpreter is not the
// adding and the comparing: it is fetching each instruction, going to its
// handler, and moving every operand through the Lisp stack. So the stretches
// of a function made only of plain instructions (stack moves, constants,
// small-integer arithmetic and comparisons, eq and the type tests, car/cdr,
// aref/aset of a vector, a plain variable, and the jumps between them) are
// turned into x86-64 code when the function is first run:
//
//  * The stack stays the Lisp stack: rbx is the interpreter's `sp' whenever
//    control is at an instruction another one jumps to, so the interpreter
//    and the machine code can hand over at any such place, either way.
//  * In between, a push is not made: the compiler remembers that the slot
//    "is constant 2" or "is a copy of slot 3" and writes it only if something
//    still needs it at the end of the stretch (it mostly does not: the next
//    instruction consumed it).
//  * Whatever is not the fast case (a float, a bignum, an overflow, a wrong
//    type, C-g) writes the pending slots and returns to the interpreter at
//    that instruction, which does it as ever.
//  * The only thing it calls is a primitive (`call' of a symbol that names
//    one, and the instructions that are one: length, memq, cons ...), through
//    call_primitive below: every slot is in memory first, as the collector wants,
//    and a C++ exception from the primitive is kept and thrown again by the
//    interpreter, since nothing could unwind it through this code. A call of
//    a Lisp function is the interpreter's (its frames are inline there).
//
// ELISPP_NO_JIT=1 turns it off; -DELISPP_NO_JIT builds without it.
#if ELISPP_JIT

namespace jit {

struct Ret { uint64_t pc; Value* sp; };                 // (rax, rdx): where the interpreter goes on, and its sp
using Enter = Ret (*)(void* entry, Value* sp, const Value* K);
constexpr uint32_t QUIT = 0x80000000u;                  // in Ret::pc: a loop came round with quit_pending set
constexpr uint32_t GUARD = 0x40000000u;                 // in Ret::pc: not the fast case (a float, an overflow, a wrong type)
constexpr uint32_t THROWN = 0x20000000u;                // in Ret::pc: a primitive threw (PENDING)
constexpr uint32_t PC = 0x1FFFFFFFu;
constexpr uint64_t NO_VALUE = 15;                       // what call_primitive returns then: no Lisp object has these bits
static std::exception_ptr pending;
static Subr* op_subr[256];                              // list, concat, insert: the primitive BlistN, BconcatN, BinsertN call

// The interpreter's call of a primitive, for machine code.
static Value call_primitive(Value* args, int64_t n, Subr* s) {
  Value* const top = vm_sp;
  try {
    if (quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    vm_sp = args + n;
    Value r;
    {
      SubrFrame bt(make_vec_value(s), args, n);
      c_barrier += s->barrier;
      r = s->fn(args, n);
      c_barrier -= s->barrier;
    }
    vm_sp = top;
    return r;
  } catch (...) {
    pending = std::current_exception();
    return Value{NO_VALUE};
  }
}
// The instructions that make or search a list, as the interpreter does them.
static Value call_op(Value* a, int64_t op) {
  try {
    switch (op) {
      case Bcons: return cons(a[0], a[1]);
      case Blist1: return cons(a[0], Qnil);
      case Blist2: return list2(a[0], a[1]);
      case Blist3: return list3(a[0], a[1], a[2]);
      case Blist4: return cons(a[0], list3(a[1], a[2], a[3]));
      case Bmemq: return memq_value(a[0], a[1]);
      case Bassq: return assq_value(a[0], a[1]);
      case Bequal: return boolv(a[0] == a[1] || equal(a[0], a[1]));
      // (numbers that are no small integers, for a function that met them: jit_generic)
      case Bplus: return fast_add2(a[0], a[1]);
      case Bdiff: return fast_sub2(a[0], a[1]);
      case Bmult: return arith_mul2(a[0], a[1]);
      case Badd1: return fast_add1(check_number(a[0]));
      case Bsub1: return fast_sub1(check_number(a[0]));
      case Bquo: return funcall(Q<"/">, a, 2);
      case Brem: return funcall(Q<"%">, a, 2);
      case Beqlsign: return boolv(fast_numeq(a[0], a[1]));
      case Bgtr: return boolv(fast_gt(a[0], a[1]));
      case Blss: return boolv(fast_lt(a[0], a[1]));
      case Bleq: return boolv(fast_le(a[0], a[1]));
      case Bgeq: return boolv(fast_ge(a[0], a[1]));
      case Baref:   // (of what is no vector: a string mostly)
        if (stringp(a[0]) && fixnump(a[1]) && xfixnum(a[1]) >= 0 && xfixnum(a[1]) < xstring(a[0])->size && !xstring(a[0])->multibyte())
          return make_fixnum(xstring(a[0])->data[xfixnum(a[1])]);
        return op_slow(Q<"aref">, a, 2);
      default: return fixnump(a[0]) && consp(a[1]) ? nth_value(a[0], a[1]) : op_slow(Q<"nth">, a, 2);   // Bnth
    }
  } catch (...) {
    pending = std::current_exception();
    return Value{NO_VALUE};
  }
}
static int op_args(uint8_t o) {
  switch (o) {
    case Blist1: return 1;
    case Bcons: case Blist2: case Bmemq: case Bassq: case Bequal: case Bnth: return 2;
    case Blist3: return 3;
    case Blist4: return 4;
    default: return -1;
  }
}
static bool callable(const Subr* s, int64_t n) {
  return s && s->max_args != UNEVALLED && n >= s->min_args && (s->max_args == MANY || n == s->max_args);
}
static uint32_t hot = 500;                              // runs and loop turns before a function is compiled (ELISPP_JIT_HOT)
constexpr uint32_t REGEN = 100;                         // ... before it is compiled again with every kind of number in mind
constexpr uint32_t MISSES = 3000;                       // returns of the GUARD kind before it is the interpreter's again
constexpr size_t ARENA = size_t(64) << 20;
static uint8_t* arena = nullptr;
static size_t arena_used = 0;
static Enter enter = nullptr;
static void* entry_label = nullptr;                     // exec's op_jit
static void* warm_label = nullptr;                      // exec's op_warm
static int min_run = 8;
static bool off = false;

enum Reg { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum CC { O = 0, NO, B, AE, E, NE, BE, A, S, NS, PE, PO, L, GE, LE, G };

struct Label { int32_t at = -1; int32_t uses = -1; };   // (its uses: a chain through the code, each holding the one before)

struct Asm {
  std::vector<uint8_t> c;
  void b(int x) { c.push_back(uint8_t(x)); }
  void d32(uint32_t x) { for (int i = 0; i < 4; ++i) b(int(x >> (8 * i))); }
  void q64(uint64_t x) { for (int i = 0; i < 8; ++i) b(int(x >> (8 * i))); }
  void rex(int w, int reg, int rm) { int r = 0x40 | (w << 3) | ((reg >> 3) << 2) | (rm >> 3); if (r != 0x40) b(r); }
  // [base + disp]: BASE is never rsp or r12 (those need a SIB byte)
  void mem(int reg, int base, int32_t disp) {
    if (disp == 0 && (base & 7) != 5) b(((reg & 7) << 3) | (base & 7));
    else if (disp >= -128 && disp <= 127) { b(0x40 | ((reg & 7) << 3) | (base & 7)); b(disp & 255); }
    else { b(0x80 | ((reg & 7) << 3) | (base & 7)); d32(uint32_t(disp)); }
  }
  void rr(int reg, int rm) { b(0xC0 | ((reg & 7) << 3) | (rm & 7)); }
  void load(int dst, int base, int32_t disp) { rex(1, dst, base); b(0x8B); mem(dst, base, disp); }
  void store(int base, int32_t disp, int src) { rex(1, src, base); b(0x89); mem(src, base, disp); }
  void mov(int dst, int src) { if (dst == src) return; rex(1, src, dst); b(0x89); rr(src, dst); }
  void mov32(int dst, int src) { rex(0, src, dst); b(0x89); rr(src, dst); }
  void imm(int dst, uint64_t v) {
    if (v <= 0xFFFFFFFFu) { rex(0, 0, dst); b(0xB8 | (dst & 7)); d32(uint32_t(v)); }
    else if (int64_t(v) == int64_t(int32_t(v))) { rex(1, 0, dst); b(0xC7); rr(0, dst); d32(uint32_t(v)); }
    else { rex(1, 0, dst); b(0xB8 | (dst & 7)); q64(v); }
  }
  void store_imm(int base, int32_t disp, int32_t v) { rex(1, 0, base); b(0xC7); mem(0, base, disp); d32(uint32_t(v)); }
  enum { ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39, TEST = 0x85 };
  void alu(int op, int dst, int src) { rex(1, src, dst); b(op); rr(src, dst); }
  void alu32(int op, int dst, int src) { rex(0, src, dst); b(op); rr(src, dst); }
  void alu_i(int n, int dst, int32_t v) {   // n: 0 add, 1 or, 4 and, 5 sub, 7 cmp
    rex(1, 0, dst);
    if (v >= -128 && v <= 127) { b(0x83); rr(n, dst); b(v & 255); } else { b(0x81); rr(n, dst); d32(uint32_t(v)); }
  }
  void cmp_mem(int reg, int base, int32_t disp) { rex(1, reg, base); b(0x3B); mem(reg, base, disp); }
  void test_low(int reg, int mask) { rex(0, 0, reg); b(0xF7); rr(0, reg); d32(uint32_t(mask)); }
  void lea32(int dst, int base, int32_t disp) { rex(0, dst, base); b(0x8D); mem(dst, base, disp); }
  void lea(int dst, int base, int32_t disp) { rex(1, dst, base); b(0x8D); mem(dst, base, disp); }
  void imul(int dst, int src) { rex(1, dst, src); b(0x0F); b(0xAF); rr(dst, src); }
  void imul_i(int dst, int src, int32_t v) { rex(1, dst, src); b(0x69); rr(dst, src); d32(uint32_t(v)); }
  void shift(int n, int reg, int by) { rex(1, 0, reg); b(0xC1); rr(n, reg); b(by); }   // n: 4 shl, 5 shr, 7 sar
  void cmov(int cc, int dst, int src) { rex(1, dst, src); b(0x0F); b(0x40 | cc); rr(dst, src); }
  void cmp_byte(int base, int32_t disp, int v) { rex(0, 0, base); b(0x80); mem(7, base, disp); b(v); }
  void sib8(int op, int reg, int base, int idx, int32_t disp) {   // [base + idx*8 + disp]
    b(0x48 | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (base >> 3));
    b(op);
    b(0x80 | ((reg & 7) << 3) | 4);
    b(0xC0 | ((idx & 7) << 3) | (base & 7));
    d32(uint32_t(disp));
  }
  void use(Label& l) { int32_t here = int32_t(c.size()); d32(uint32_t(l.uses)); l.uses = here; }
  void jcc(int cc, Label& l) { b(0x0F); b(0x80 | cc); use(l); }
  void jmp(Label& l) { b(0xE9); use(l); }
  void bind(Label& l) { l.at = int32_t(c.size()); }
  bool resolve(Label& l) {
    if (l.uses < 0) return true;
    if (l.at < 0) return false;
    for (int32_t u = l.uses; u >= 0;) {
      int32_t next;
      std::memcpy(&next, c.data() + u, 4);
      uint32_t rel = uint32_t(l.at - (u + 4));
      std::memcpy(c.data() + u, &rel, 4);
      u = next;
    }
    l.uses = -1;
    return true;
  }
};

// (KONST: a constant that each closure made from the function has its own of,
// the variables it closed over: read from the constants vector, which r14 is)
enum Kind : uint8_t { MEM, CONST, SLOT, KONST };
struct Item {
  Kind k = MEM;
  bool fix = false;     // known to be a small integer
  uint64_t bits = 0;    // CONST
  int32_t slot = 0;     // SLOT: the position it copies (always below its own, and in memory); KONST: which constant
};
struct Stub {
  Label l;
  int d;
  uint32_t first, count;   // its pending slots: POOL[first .. first + count)
  uint32_t pc;
  int op = -1;             // >= 0: no return to the interpreter, but call_op(OP) on the slots from ARGS, and back to JOIN
  int args = 0;
  Label join = {};
  int target = -1;         // >= 0: ... or, its answer being the one a branch waits for, to TARGET if it is IF_TRUE
  bool if_true = false;
  int adj = 0;             // (rbx is ADJ slots further by then)
  uint32_t from = 0;
};
struct Tramp { Label l; uint32_t target; };
constexpr int NONE = INT32_MIN;

static bool fits32(uint64_t v) { return int64_t(v) == int64_t(int32_t(v)); }

struct Compiler {
  BcProgram& P;
  const Value* K;
  size_t n;
  Asm a;
  std::vector<Label> lab;
  std::vector<uint8_t> is_label, is_entry, simple;
  std::vector<Stub> stubs;
  std::vector<Tramp> tramps;
  std::vector<Item> pool;
  Label exit_l, thrown_l;
  // Positions count from rbx in slots: the interpreter's sp is rbx + 8 * d.
  int d = 0;
  std::vector<Item> vs;        // what the top vs.size() positions hold
  int rax_pos = NONE;          // the position whose value rax also holds
  std::vector<int> fixed;      // memory positions known to hold a small integer
  int cur = -1;                // the stub of the instruction being compiled
  int slow = -1;               // ... or the one that does it in full instead of leaving (GENERIC: numbers of any kind)
  bool generic = false;
  uint32_t op_pc = 0;
  bool dead = false;

  Compiler(BcProgram& p, const Value* k) : P(p), K(k), n(p.insns.size()) {}

  uint8_t op(size_t i) const { return P.insns[i].op; }
  uint32_t arg(size_t i) const { return P.insns[i].arg; }

  bool is_simple(size_t i) const {
    const Insn& in = P.insns[i];
    if (in.op == Bprim) return callable(prim_subr[in.prim], in.nargs);
    if (in.op == BlistN || in.op == BconcatN || in.op == BinsertN) return callable(op_subr[in.op], in.arg);
    return plain_op(in.op) && ((in.op != Bvarref && in.op != Bvarset) || (in.arg >= P.nclosed && symbolp(K[in.arg])));
  }
  static bool plain_op(uint8_t o) {
    switch (o) {
      case Bstack_ref: case Bconstant: case Bdup: case Bdiscard: case BdiscardN: case Bstack_set:
      case Bgoto: case Bgotoifnil: case Bgotoifnonnil: case Bgotoifnilelsepop: case Bgotoifnonnilelsepop:
      case Badd1: case Bsub1: case Bplus: case Bdiff: case Bmult: case Bquo: case Brem:
      case Beqlsign: case Bgtr: case Blss: case Bleq: case Bgeq:
      case Beq: case Bnot: case Bconsp: case Bsymbolp: case Bstringp: case Blistp: case Bintegerp:
      case Bcar: case Bcdr: case Bcar_safe: case Bcdr_safe: case Bsetcar: case Bsetcdr: case Baref: case Baset:
      case Bvarref: case Bvarset:
      case Bcall:   // (of a primitive: compile() looks, when it knows what is called)
        return true;
      default: return op_args(o) >= 0;
    }
  }
  static bool is_jump(uint8_t o) {
    return o == Bgoto || o == Bgotoifnil || o == Bgotoifnonnil || o == Bgotoifnilelsepop || o == Bgotoifnonnilelsepop;
  }

  // ---- the stack as the compiler knows it
  Item* itemp(int pos) {
    int idx = int(vs.size()) - 1 - (d - pos);
    return idx >= 0 && idx < int(vs.size()) ? &vs[size_t(idx)] : nullptr;
  }
  Item item(int pos) { Item* p = itemp(pos); return p ? *p : Item{}; }
  void forget_fixed(int pos) { for (size_t k = 0; k < fixed.size(); ++k) if (fixed[k] == pos) { fixed[k] = fixed.back(); fixed.pop_back(); return; } }
  int home(int pos) { Item it = item(pos); return it.k == SLOT ? it.slot : it.k == MEM ? pos : NONE; }
  bool known_fix(int pos) {
    if (item(pos).fix) return true;
    int m = home(pos);
    return m != NONE && std::find(fixed.begin(), fixed.end(), m) != fixed.end();
  }
  void mark_fix(int pos) {
    if (Item* p = itemp(pos)) p->fix = true;
    int m = home(pos);
    if (m != NONE && std::find(fixed.begin(), fixed.end(), m) == fixed.end() && fixed.size() < 16) fixed.push_back(m);
  }
  void push(Item it) { ++d; vs.push_back(it); forget_fixed(d); if (rax_pos == d) rax_pos = NONE; }
  void pop() { if (rax_pos == d) rax_pos = NONE; if (!vs.empty()) vs.pop_back(); --d; }
  void load_pos(int reg, int pos) {
    Item it = item(pos);
    if (rax_pos == pos) a.mov(reg, RAX);
    else if (it.k == CONST) a.imm(reg, it.bits);
    else if (it.k == KONST) a.load(reg, R14, 8 * it.slot);
    else a.load(reg, RBX, 8 * (it.k == SLOT ? it.slot : pos));
    if (reg == RAX) rax_pos = pos;
  }
  static void write_item(Asm& a, const Item& it, int pos) {   // (rsi is its own)
    if (it.k == CONST) {
      if (fits32(it.bits)) a.store_imm(RBX, 8 * pos, int32_t(it.bits));
      else { a.imm(RSI, it.bits); a.store(RBX, 8 * pos, RSI); }
    } else if (it.k == SLOT || it.k == KONST) {
      a.load(RSI, it.k == SLOT ? RBX : R14, 8 * it.slot);
      a.store(RBX, 8 * pos, RSI);
    }
  }
  void materialize(size_t idx) {
    Item& it = vs[idx];
    if (it.k == MEM) return;
    int pos = d - int(vs.size() - 1 - idx);
    write_item(a, it, pos);
    bool f = it.fix || (it.k == SLOT && std::find(fixed.begin(), fixed.end(), it.slot) != fixed.end());
    it = Item{MEM, f, 0, 0};
  }
  // Everything into memory and rbx to the interpreter's sp: the state at a label, a jump, an exit.
  void flush() {
    for (size_t k = 0; k < vs.size(); ++k) {
      materialize(k);
      if (vs[k].fix && fixed.size() < 16) { int pos = d - int(vs.size() - 1 - k); forget_fixed(pos); fixed.push_back(pos); }
    }
    vs.clear();
    if (d != 0) {
      a.lea(RBX, RBX, 8 * d);
      if (rax_pos != NONE) rax_pos -= d;
      for (int& f : fixed) f -= d;
      d = 0;
    }
  }
  void reset() { d = 0; vs.clear(); rax_pos = NONE; fixed.clear(); }

  // ---- leaving for the interpreter
  Label& guard() {   // where a check of the instruction being compiled fails: before it changed anything
    if (slow >= 0) return stubs[size_t(slow)].l;
    if (cur < 0) {
      cur = int(stubs.size());
      stubs.push_back({Label{}, d, uint32_t(pool.size()), uint32_t(vs.size()), op_pc | GUARD});
      pool.insert(pool.end(), vs.begin(), vs.end());
    }
    return stubs[size_t(cur)].l;
  }
  size_t slow_call(int op, int args) {   // (as guard(): before the instruction changed anything)
    stubs.push_back({Label{}, d, uint32_t(pool.size()), uint32_t(vs.size()), op_pc, op, args});
    pool.insert(pool.end(), vs.begin(), vs.end());
    return stubs.size() - 1;
  }
  void numbers(int op, int args) { if (generic) slow = int(slow_call(op, args)); }
  void join() { if (slow >= 0) a.bind(stubs[size_t(slow)].join); }
  void exit_here(uint32_t pc) {
    flush();
    a.imm(RAX, pc);
    a.jmp(exit_l);
    dead = true;
  }
  void quit_check(uint32_t target) {   // (flushed) before a jump back
    a.imm(R11, uint64_t(reinterpret_cast<uintptr_t>(&quit_pending)));
    a.cmp_byte(R11, 0, 0);
    stubs.push_back({Label{}, 0, 0, 0, target | QUIT});
    a.jcc(NE, stubs.back().l);
  }
  void branch(int cc, uint32_t target, size_t from) {   // (flushed)
    if (target <= from) { tramps.push_back({Label{}, target}); a.jcc(cc, tramps.back().l); }
    else a.jcc(cc, lab[target]);
  }

  // ---- pieces of instructions
  // The primitive S on the N slots from position FIRST (everything is in
  // memory: flush() was called); its value takes the place of slot RESULT.
  void call(Subr* s, int first, int nargs, int result) {
    a.lea(RDI, RBX, 8 * first);
    if (s) {
      a.imm(RSI, uint64_t(nargs));
      a.imm(RDX, uint64_t(reinterpret_cast<uintptr_t>(s)));
      a.imm(RAX, uint64_t(reinterpret_cast<uintptr_t>(&call_primitive)));
    } else {   // (one of call_op's: NARGS is the instruction)
      a.imm(RSI, uint64_t(nargs));
      a.imm(RAX, uint64_t(reinterpret_cast<uintptr_t>(&call_op)));
    }
    a.b(0xFF); a.b(0xD0);   // call rax
    a.alu_i(7, RAX, int32_t(NO_VALUE));
    a.jcc(E, thrown_l);
    rax_pos = NONE;
    d = result - 1;
    result_rax(false);
    if (!s) return;
    // (what it ran may have turned symbols with positions on: `eq' and `symbolp' are the interpreter's then)
    a.imm(R11, uint64_t(reinterpret_cast<uintptr_t>(&symbols_with_pos_enabled_flag)));
    a.cmp_byte(R11, 0, 0);
    stubs.push_back({Label{}, d, uint32_t(pool.size()), uint32_t(vs.size()), op_pc + 1});
    pool.insert(pool.end(), vs.begin(), vs.end());
    a.jcc(NE, stubs.back().l);
  }
  void result_rax(bool fix) {
    push(Item{MEM, fix, 0, 0});
    a.store(RBX, 8 * d, RAX);
    rax_pos = d;
  }
  void guard_fix(int reg, int pos) {
    if (known_fix(pos)) return;
    a.test_low(reg, 3);
    a.jcc(NE, guard());
    if (slow < 0) mark_fix(pos);
  }
  void guard_fix2(int ra, int pa, int rb, int pb) {
    bool fa = known_fix(pa), fb = known_fix(pb);
    if (!fa && !fb) {
      a.mov32(RSI, ra);
      a.alu32(Asm::OR, RSI, rb);
      a.test_low(RSI, 3);
      a.jcc(NE, guard());
      if (slow < 0) mark_fix(pa), mark_fix(pb);
    } else if (!fa) guard_fix(ra, pa);
    else if (!fb) guard_fix(rb, pb);
  }
  // A test and what follows it: the branch itself when the next instruction
  // is one on its answer, else t or nil. TEST sets the flags, CC is "true".
  template <class F> void cond(size_t& i, int npop, int cc, F&& test) {
    bool fuse = i + 1 < n && !is_label[i + 1] && (op(i + 1) == Bgotoifnil || op(i + 1) == Bgotoifnonnil);
    for (int k = 0; k < npop; ++k) pop();
    if (fuse) {
      const int adj = d;
      flush();
      test();
      branch(op(i + 1) == Bgotoifnonnil ? cc : cc ^ 1, arg(i + 1), i + 1);
      if (slow >= 0) {
        Stub& s = stubs[size_t(slow)];
        s.target = int(arg(i + 1)), s.if_true = op(i + 1) == Bgotoifnonnil, s.adj = adj, s.from = uint32_t(i + 1);
        join();
      }
      ++i;
    } else {
      test();
      rax_pos = NONE;
      a.mov(RAX, R12);
      a.cmov(cc, RAX, R13);
      join();
      result_rax(false);
    }
  }
  // Operands of a two-argument number op: a in rax, b in rdx or as an immediate.
  bool second_imm(int32_t* v) {
    Item b = item(d);
    if (b.k == CONST && b.fix && fits32(b.bits)) { *v = int32_t(b.bits); return true; }
    return false;
  }
  void stack_set(int k) {
    if (k == 0) { pop(); return; }
    const int t = d - k;
    Item top = item(d);
    if (top.k == SLOT && top.slot == t) { pop(); return; }
    for (size_t x = 0; x + 1 < vs.size(); ++x)   // copies of the old value take it now
      if (vs[x].k == SLOT && vs[x].slot == t) materialize(x);
    Item* dst = itemp(t);
    bool fix = known_fix(d);
    if (dst && (top.k == CONST || top.k == KONST || (top.k == SLOT && top.slot < t))) {
      *dst = top;
      dst->fix = fix;
      if (rax_pos == d) rax_pos = t; else if (rax_pos == t) rax_pos = NONE;
      forget_fixed(t);
      pop();
      return;
    }
    if (top.k == CONST && fits32(top.bits)) {
      a.store_imm(RBX, 8 * t, int32_t(top.bits));
      if (rax_pos == t) rax_pos = NONE;
    } else {
      int r = RSI;
      if (rax_pos == d) r = RAX; else load_pos(RSI, d);
      a.store(RBX, 8 * t, r);
      rax_pos = r == RAX ? t : rax_pos == t ? NONE : rax_pos;
    }
    if (dst) *dst = Item{MEM, fix, 0, 0};
    forget_fixed(t);
    if (fix && fixed.size() < 16) fixed.push_back(t);
    int keep = rax_pos;
    pop();
    rax_pos = keep;
  }

  bool analyse() {
    simple.assign(n, 0);
    is_label.assign(n, 0);
    is_entry.assign(n, 0);
    bool any = false;
    std::vector<uint8_t> loop_head(n, 0);
    for (size_t i = 0; i < n; ++i) {
      simple[i] = is_simple(i);
      if (is_jump(op(i))) {
        if (arg(i) >= n) return false;
        is_label[arg(i)] = 1;
        if (arg(i) <= i) loop_head[arg(i)] = 1;
      }
    }
    // Which calls are of a primitive: the constants on the stack, followed
    // through each straight stretch (compile() looks again, the same way).
    std::vector<int32_t> st;   // per slot: the constant it is, or -1
    auto drop = [&](size_t k) { st.resize(st.size() > k ? st.size() - k : 0); };
    for (size_t i = 0; i < n; ++i) {
      if (is_label[i] || !simple[i]) { st.clear(); if (!simple[i]) continue; }
      const Insn& in = P.insns[i];
      switch (in.op) {
        case Bconstant: st.push_back(in.arg < P.nclosed ? -1 : int32_t(in.arg)); break;
        case Bstack_ref: st.push_back(in.arg < st.size() ? st[st.size() - 1 - in.arg] : -1); break;
        case Bdup: st.push_back(st.empty() ? -1 : st.back()); break;
        case Bvarref: st.push_back(-1); break;
        case Bdiscard: case Bvarset: case Bgotoifnil: case Bgotoifnonnil: case Bgotoifnilelsepop: case Bgotoifnonnilelsepop: drop(1); break;
        case Bgoto: case BdiscardN: st.clear(); break;
        case Bstack_set:
          if (in.arg > 0 && in.arg < st.size()) st[st.size() - 1 - in.arg] = st.back();
          drop(1);
          break;
        case Bcall: {
          const size_t nargs = in.arg;
          const int32_t k = nargs < st.size() ? st[st.size() - 1 - nargs] : -1;
          Value def = k >= 0 && symbolp(K[k]) && !nilp(K[k]) ? xsymbol(K[k])->function : Qnil;
          simple[i] = subrp(def) && !(def == vm_throw_subr) && callable(xsubr(def), int64_t(nargs));
          if (!simple[i]) { st.clear(); break; }
          drop(nargs + 1);
          st.push_back(-1);
          break;
        }
        case Bprim: drop(in.nargs); st.push_back(-1); break;
        case BlistN: case BconcatN: case BinsertN: drop(in.arg); st.push_back(-1); break;
        case Baset: drop(3); st.push_back(-1); break;
        case Badd1: case Bsub1: case Bnot: case Bconsp: case Bsymbolp: case Bstringp: case Blistp: case Bintegerp:
        case Bcar: case Bcdr: case Bcar_safe: case Bcdr_safe: case Blist1:
          drop(1); st.push_back(-1); break;
        default: drop(op_args(in.op) >= 0 ? size_t(op_args(in.op)) : 2); st.push_back(-1); break;
      }
    }
    // An entry is worth its hand-over when a good run of plain instructions
    // follows it, or a loop made of nothing else.
    std::vector<uint32_t> seen(n, 0);
    uint32_t epoch = 0;
    auto weight = [&](size_t i) {
      ++epoch;
      int w = 0;
      for (size_t j = i; j < n && simple[j] && w < 64;) {
        if (seen[j] == epoch) return 1000;
        seen[j] = epoch;
        ++w;
        j = op(j) == Bgoto ? arg(j) : j + 1;
      }
      return w;
    };
    for (size_t i = 0; i < n; ++i) {
      if (!simple[i]) continue;
      bool candidate = i == 0 || !simple[i - 1] || loop_head[i];
      if (candidate && weight(i) >= min_run) is_entry[i] = is_label[i] = 1, any = true;
    }
    return any;
  }

  bool compile() {
    lab.resize(n);
    a.c.reserve(n * 20 + 64);
    stubs.reserve(n / 2 + 4);
    dead = true;
    const int car_off = -int(T_CONS), cdr_off = 8 - int(T_CONS);
    for (size_t i = 0; i < n; ++i) {
      if (is_label[i]) {
        if (!dead) flush();
        a.bind(lab[i]);
        reset();
        dead = false;
      }
      if (dead) continue;
      const Insn& in = P.insns[i];
      if (!simple[i]) { exit_here(uint32_t(i)); continue; }
      op_pc = uint32_t(i);
      cur = -1;
      slow = -1;
      switch (in.op) {
        case Bstack_ref: case Bdup: {
          int src = d - (in.op == Bdup ? 0 : int(in.arg));
          Item it = item(src);
          if (it.k == MEM) it = Item{SLOT, known_fix(src), 0, src};
          bool same = rax_pos == src;
          push(it);
          if (same) rax_pos = d;
          break;
        }
        case Bconstant:
          if (in.arg < P.nclosed) push(Item{KONST, false, 0, int32_t(in.arg)});
          else push(Item{CONST, fixnump(K[in.arg]), K[in.arg].bits, 0});
          break;
        case Bdiscard: pop(); break;
        case BdiscardN: {
          uint32_t k = in.arg;
          if (k & 0x80) {
            k &= 0x7F;
            if (k) { stack_set(int(k)); for (uint32_t x = 1; x < k; ++x) pop(); }
          } else for (uint32_t x = 0; x < k; ++x) pop();
          break;
        }
        case Bstack_set: stack_set(int(in.arg)); break;
        case Bgoto:
          flush();
          if (in.arg <= i) quit_check(in.arg);
          a.jmp(lab[in.arg]);
          dead = true;
          break;
        case Bgotoifnil: case Bgotoifnonnil:
          load_pos(RCX, d);
          pop();
          flush();
          a.alu(Asm::CMP, RCX, R12);
          branch(in.op == Bgotoifnil ? E : NE, in.arg, i);
          break;
        case Bgotoifnilelsepop: case Bgotoifnonnilelsepop:
          load_pos(RCX, d);
          flush();
          a.alu(Asm::CMP, RCX, R12);
          branch(in.op == Bgotoifnilelsepop ? E : NE, in.arg, i);
          pop();
          break;
        case Badd1: case Bsub1:
          numbers(in.op, d);
          load_pos(RAX, d);
          guard_fix(RAX, d);
          rax_pos = NONE;
          a.alu_i(in.op == Badd1 ? 0 : 5, RAX, 4);
          a.jcc(O, guard());
          join();
          pop();
          result_rax(slow < 0);
          break;
        case Bplus: case Bdiff: {
          int32_t v;
          numbers(in.op, d - 1);
          if (second_imm(&v)) {
            load_pos(RAX, d - 1);
            guard_fix(RAX, d - 1);
            rax_pos = NONE;
            a.alu_i(in.op == Bplus ? 0 : 5, RAX, v);
          } else {
            load_pos(RDX, d);
            load_pos(RAX, d - 1);
            guard_fix2(RAX, d - 1, RDX, d);
            rax_pos = NONE;
            a.alu(in.op == Bplus ? Asm::ADD : Asm::SUB, RAX, RDX);
          }
          a.jcc(O, guard());
          join();
          pop(); pop();
          result_rax(slow < 0);
          break;
        }
        case Bmult: {
          int32_t v;
          numbers(in.op, d - 1);
          if (second_imm(&v)) {
            load_pos(RAX, d - 1);
            guard_fix(RAX, d - 1);
            rax_pos = NONE;
            a.imul_i(RAX, RAX, v >> 2);
          } else {
            load_pos(RDX, d);
            load_pos(RAX, d - 1);
            guard_fix2(RAX, d - 1, RDX, d);
            rax_pos = NONE;
            a.shift(7, RDX, 2);
            a.imul(RAX, RDX);
          }
          a.jcc(O, guard());
          join();
          pop(); pop();
          result_rax(slow < 0);
          break;
        }
        case Bquo: case Brem:
          numbers(in.op, d - 1);
          load_pos(RCX, d);
          load_pos(RAX, d - 1);
          guard_fix2(RAX, d - 1, RCX, d);
          rax_pos = NONE;
          a.alu(Asm::TEST, RCX, RCX);
          a.jcc(E, guard());
          a.b(0x48); a.b(0x99);                 // cqo
          a.b(0x48); a.b(0xF7); a.b(0xF9);      // idiv rcx
          if (in.op == Brem) a.mov(RAX, RDX);
          else { a.imul_i(RAX, RAX, 4); a.jcc(O, guard()); }
          join();
          pop(); pop();
          result_rax(slow < 0);
          break;
        case Beqlsign: case Bgtr: case Blss: case Bleq: case Bgeq: {
          int cc = in.op == Beqlsign ? E : in.op == Bgtr ? G : in.op == Blss ? L : in.op == Bleq ? LE : GE;
          int32_t v;
          numbers(in.op, d - 1);
          bool im = second_imm(&v);
          if (im) {
            load_pos(RAX, d - 1);
            guard_fix(RAX, d - 1);
          } else {
            load_pos(RDX, d);
            load_pos(RAX, d - 1);
            guard_fix2(RAX, d - 1, RDX, d);
          }
          cond(i, 2, cc, [&] { if (im) a.alu_i(7, RAX, v); else a.alu(Asm::CMP, RAX, RDX); });
          break;
        }
        case Beq:
          load_pos(RDX, d);
          load_pos(RAX, d - 1);
          cond(i, 2, E, [&] { a.alu(Asm::CMP, RAX, RDX); });
          break;
        case Bnot:
          load_pos(RCX, d);
          cond(i, 1, E, [&] { a.alu(Asm::CMP, RCX, R12); });
          break;
        case Bconsp: case Bstringp: case Bsymbolp: {
          int tag = in.op == Bconsp ? T_CONS : in.op == Bstringp ? T_STRING : T_SYMBOL;
          load_pos(RCX, d);
          cond(i, 1, E, [&] { a.lea32(RSI, RCX, -tag); a.test_low(RSI, 15); });
          break;
        }
        case Blistp:
          load_pos(RCX, d);
          cond(i, 1, E, [&] {
            Label yes;
            a.lea32(RSI, RCX, -int(T_CONS));
            a.test_low(RSI, 15);
            a.jcc(E, yes);
            a.alu(Asm::CMP, RCX, R12);
            a.bind(yes);
            a.resolve(yes);
          });
          break;
        case Bintegerp:
          load_pos(RCX, d);
          a.lea32(RSI, RCX, -int(T_VEC));   // (a bignum is the interpreter's to tell)
          a.test_low(RSI, 15);
          a.jcc(E, guard());
          cond(i, 1, E, [&] { a.test_low(RCX, 3); });
          break;
        case Bcar: case Bcdr: {
          Label is_cons, done;
          load_pos(RCX, d);
          rax_pos = NONE;
          a.lea32(RSI, RCX, -int(T_CONS));
          a.test_low(RSI, 15);
          a.jcc(E, is_cons);
          a.alu(Asm::CMP, RCX, R12);
          a.jcc(NE, guard());
          a.mov(RAX, RCX);
          a.jmp(done);
          a.bind(is_cons);
          a.load(RAX, RCX, in.op == Bcar ? car_off : cdr_off);
          a.bind(done);
          a.resolve(is_cons);
          a.resolve(done);
          pop();
          result_rax(false);
          break;
        }
        case Bcar_safe: case Bcdr_safe: {
          Label done;
          load_pos(RCX, d);
          rax_pos = NONE;
          a.mov(RAX, R12);
          a.lea32(RSI, RCX, -int(T_CONS));
          a.test_low(RSI, 15);
          a.jcc(NE, done);
          a.load(RAX, RCX, in.op == Bcar_safe ? car_off : cdr_off);
          a.bind(done);
          a.resolve(done);
          pop();
          result_rax(false);
          break;
        }
        case Bsetcar: case Bsetcdr: {
          bool fix = known_fix(d);
          load_pos(RCX, d - 1);
          load_pos(RAX, d);
          a.lea32(RSI, RCX, -int(T_CONS));
          a.test_low(RSI, 15);
          a.jcc(NE, guard());
          a.store(RCX, in.op == Bsetcar ? car_off : cdr_off, RAX);
          rax_pos = NONE;
          pop(); pop();
          result_rax(fix);
          break;
        }
        case Baref: case Baset: {
          const int vec = in.op == Baref ? d - 1 : d - 2, idx = vec + 1;
          bool fix = in.op == Baset && known_fix(d);
          load_pos(RCX, vec);
          load_pos(RDX, idx);
          if (in.op == Baset) load_pos(RAX, d);
          // (aref of anything else, a string above all, is call_op's: no reason to leave)
          const size_t slow = in.op == Baref ? slow_call(Baref, vec) : size_t(-1);
          auto other = [&]() -> Label& { return in.op == Baref ? stubs[slow].l : guard(); };
          a.lea32(RSI, RCX, -int(T_VEC));
          a.test_low(RSI, 15);
          a.jcc(NE, other());
          a.cmp_byte(RCX, -int(T_VEC) + int(offsetof(VecLike, type)), int(PVec::Record));   // a vector or a record
          a.jcc(A, other());
          if (!known_fix(idx)) { a.test_low(RDX, 3); a.jcc(NE, other()); if (in.op == Baset) mark_fix(idx); }
          a.shift(5, RDX, 2);   // (a negative index is a huge one)
          a.cmp_mem(RDX, RCX, -int(T_VEC) + int(offsetof(VecLike, size)));
          a.jcc(AE, other());
          rax_pos = NONE;
          a.sib8(in.op == Baref ? 0x8B : 0x89, RAX, RCX, RDX, -int(T_VEC) + int(sizeof(VecLike)));
          if (in.op == Baref) a.bind(stubs[slow].join);
          for (int k = in.op == Baref ? 2 : 3; k > 0; --k) pop();
          result_rax(fix);
          break;
        }
        case Bvarref: {
          Symbol* s = xsymbol(K[in.arg]);
          rax_pos = NONE;
          a.imm(R11, uint64_t(reinterpret_cast<uintptr_t>(s)));
          a.cmp_byte(R11, int(offsetof(Symbol, redirect)), int(Redirect::Plain));
          a.jcc(NE, guard());
          a.load(RAX, R11, int(offsetof(Symbol, val)));
          a.imm(RSI, Qunbound.bits);
          a.alu(Asm::CMP, RAX, RSI);
          a.jcc(E, guard());
          result_rax(false);
          break;
        }
        case Bvarset: {
          Symbol* s = xsymbol(K[in.arg]);
          load_pos(RAX, d);
          a.imm(R11, uint64_t(reinterpret_cast<uintptr_t>(s)));
          a.cmp_byte(R11, int(offsetof(Symbol, redirect)), int(Redirect::Plain));
          a.jcc(NE, guard());
          a.cmp_byte(R11, int(offsetof(Symbol, trap)), int(Trap::None));
          a.jcc(NE, guard());
          a.store(R11, int(offsetof(Symbol, val)), RAX);
          pop();
          break;
        }
        case Bcall: {
          // (of a symbol that names a primitive now: one check that it still does)
          const int nargs = int(in.arg);
          Item f = item(d - nargs);
          Value fn = Value{f.bits};
          Value def = f.k == CONST && symbolp(fn) && !nilp(fn) ? xsymbol(fn)->function : Qnil;
          if (!subrp(def) || def == vm_throw_subr || !callable(xsubr(def), nargs)) { exit_here(uint32_t(i)); break; }
          flush();
          a.imm(R11, uint64_t(reinterpret_cast<uintptr_t>(xsymbol(fn))));
          a.imm(RSI, def.bits);
          a.cmp_mem(RSI, R11, int(offsetof(Symbol, function)));
          a.jcc(NE, guard());
          call(xsubr(def), 1 - nargs, nargs, -nargs);
          break;
        }
        default: {
          if (int k = op_args(in.op); k >= 0) {
            flush();
            call(nullptr, 1 - k, int(in.op), 1 - k);
            break;
          }
          const int nargs = in.op == Bprim ? int(in.nargs) : int(in.arg);
          Subr* s = in.op == Bprim ? prim_subr[in.prim] : op_subr[in.op];
          if (!callable(s, nargs)) return false;
          flush();
          call(s, 1 - nargs, nargs, 1 - nargs);
          break;
        }
      }
    }
    if (!dead) return false;   // (byte-code ends in a return or a jump)
    for (size_t si = 0, ti = 0; si < stubs.size() || ti < tramps.size();) {
      for (; ti < tramps.size(); ++ti) {
        a.bind(tramps[ti].l);
        const uint32_t target = tramps[ti].target;
        quit_check(target);
        a.jmp(lab[target]);
      }
      for (; si < stubs.size(); ++si) {
        const Stub s = stubs[si];
        a.bind(stubs[si].l);
        for (uint32_t k = 0; k < s.count; ++k) write_item(a, pool[s.first + k], s.d - int(s.count - 1 - k));
        if (s.op >= 0) {
          a.lea(RDI, RBX, 8 * s.args);
          a.imm(RSI, uint64_t(s.op));
          a.imm(RAX, uint64_t(reinterpret_cast<uintptr_t>(&call_op)));
          a.b(0xFF); a.b(0xD0);   // call rax
          a.alu_i(7, RAX, int32_t(NO_VALUE));
          a.jcc(E, thrown_l);
          if (s.target >= 0) {   // (the branch the comparison was for)
            if (s.adj != 0) a.lea(RBX, RBX, 8 * s.adj);
            a.alu(Asm::CMP, RAX, R12);
            branch(s.if_true ? NE : E, uint32_t(s.target), s.from);
          }
          a.jmp(stubs[si].join);
          continue;
        }
        if (s.d != 0) a.lea(RBX, RBX, 8 * s.d);
        a.imm(RAX, s.pc);
        a.jmp(exit_l);
      }
    }
    a.bind(thrown_l);
    a.imm(RAX, THROWN);
    a.bind(exit_l);
    a.mov(RDX, RBX);
    a.b(0x41); a.b(0x5F);   // pop r15
    a.b(0x41); a.b(0x5E);   // pop r14
    a.b(0x41); a.b(0x5D);   // pop r13
    a.b(0x41); a.b(0x5C);   // pop r12
    a.b(0x5B);              // pop rbx
    a.b(0xC3);              // ret
    if (!a.resolve(thrown_l)) return false;
    for (Label& l : lab) if (!a.resolve(l)) return false;
    for (Tramp& t : tramps) if (!a.resolve(t.l)) return false;
    for (Stub& s : stubs) if (!a.resolve(s.l) || !a.resolve(s.join)) return false;
    return a.resolve(exit_l);
  }
};

static bool init() {
  static bool done = false, ok = false;
  if (done) return ok;
  done = true;
  if (std::getenv("ELISPP_NO_JIT")) return false;
  op_subr[BlistN] = subr_list;
  op_subr[BconcatN] = subr_concat;
  op_subr[BinsertN] = subr_insert;
  if (const char* m = std::getenv("ELISPP_JIT_MIN")) min_run = std::max(1, atoi(m));
  if (const char* m = std::getenv("ELISPP_JIT_HOT")) hot = uint32_t(std::max(1, atoi(m)));
  void* p = mmap(nullptr, ARENA, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return false;
  arena = static_cast<uint8_t*>(p);
  Asm a;
  a.b(0x53);                // push rbx
  a.b(0x41); a.b(0x54);     // push r12
  a.b(0x41); a.b(0x55);     // push r13
  a.b(0x41); a.b(0x56);     // push r14
  a.b(0x41); a.b(0x57);     // push r15 (and the stack is aligned for the calls)
  a.mov(RBX, RSI);
  a.mov(R14, RDX);
  a.imm(R12, Qnil.bits);
  a.imm(R13, Qt.bits);
  a.b(0xFF); a.b(0xE7);     // jmp rdi
  constexpr size_t from = 16;   // (UBSan reads what is just before a function it calls)
  std::memcpy(arena + from, a.c.data(), a.c.size());
  enter = reinterpret_cast<Enter>(reinterpret_cast<void*>(arena + from));
  arena_used = (from + a.c.size() + 15) & ~size_t(15);
  return ok = true;
}

// Whether byte-code is compiled at all here (asked once per program, when it is linked).
static bool usable() { return !off && (init() || !(off = true)); }

// Compile P (whose constants are K) and make its entries the interpreter's.
static void compile(BcProgram& P, const Value* K) {
  if (off) return;
  if (!init()) { off = true; return; }
  if (P.insns.size() < size_t(min_run)) return;
  Compiler c(P, K);
  c.generic = P.jit_generic;
  if (!c.analyse() || !c.compile()) return;
  size_t size = c.a.c.size();
  if (arena_used + size + 16 > ARENA) { off = true; return; }
  uint8_t* at = arena + arena_used;
  std::memcpy(at, c.a.c.data(), size);
  arena_used += (size + 15) & ~size_t(15);
  if (const char* dir = std::getenv("ELISPP_JIT_DUMP")) {   // each blob to DIR/jit-N.bin, for objdump -D -b binary -mi386:x86-64
    static int count = 0;
    std::string name = std::string(dir) + "/jit-" + std::to_string(count++) + ".bin";
    if (FILE* f = fopen(name.c_str(), "wb")) { fwrite(at, 1, size, f); fclose(f); }
    fprintf(stderr, "jit: %s %zu insns %zu bytes at %p, entries:", name.c_str(), P.insns.size(), size, static_cast<void*>(at));
    for (size_t i = 0; i < P.insns.size(); ++i) if (c.is_entry[i]) fprintf(stderr, " %zu@%x", i, unsigned(c.lab[i].at));
    fprintf(stderr, "\n  ops:");
    for (size_t i = 0; i < P.insns.size(); ++i) fprintf(stderr, " %zu:%d/%u%s", i, int(P.insns[i].op), P.insns[i].arg, c.simple[i] ? "" : "!");
    fprintf(stderr, "\n");
  }
  P.native.assign(P.insns.size(), nullptr);
  for (size_t i = 0; i < P.insns.size(); ++i)
    if (c.is_entry[i]) {
      P.native[i] = at + c.lab[i].at;
      P.insns[i].label = entry_label;
    }
}

}  // namespace jit
#endif
