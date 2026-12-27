// compiler/bytecode.cpp — GNU Emacs bytecode, pre-decoded and direct-threaded.
//
// A .elc function's byte string is decoded once into a flat array of
// {op, arg} instructions: operands extracted, opcode families normalized
// (varref0..7 -> varref with an index), jump targets resolved to
// instruction indices. Execution is a computed-goto loop over that array,
// so the per-instruction cost is one indirect jump with no operand
// decoding, cheaper than Emacs's exec_byte_code.
//
// The bytecode stack lives in the caller's VM frame (Code::nslots covers
// params + max stack depth), calls to other closures adopt their argument
// window in place, and condition-case/catch handlers are frame-local
// entries on the shared handler stack, resumed after a C++ exception
// unwinds back into this frame.
#include <memory>
#include <exception>
#include <utility>
#if !defined(ELISPP_NO_JIT) && defined(__x86_64__) && (defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__))
#  define ELISPP_JIT 1
#  include <sys/mman.h>
#else
#  define ELISPP_JIT 0
#endif
#include "compiler/nodes.hpp"
#include "compiler/vm_host.hpp"
#include "editor/buffer.hpp"
#include "prims/arith.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value save_state(int which);
void restore_state(int which, Value st);

enum : uint8_t {
  Bstack_ref = 0, Bvarref = 8, Bvarset = 16, Bvarbind = 24, Bcall = 32, Bunbind = 40,
  Bpophandler = 48, Bpushconditioncase = 49, Bpushcatch = 50,
  Bnth = 56, Bsymbolp, Bconsp, Bstringp, Blistp, Beq, Bmemq, Bnot, Bcar, Bcdr, Bcons, Blist1, Blist2, Blist3,
  Blist4, Blength, Baref, Baset, Bsymbol_value, Bsymbol_function, Bset, Bfset, Bget, Bsubstring, Bconcat2,
  Bconcat3, Bconcat4, Bsub1, Badd1, Beqlsign, Bgtr, Blss, Bleq, Bgeq, Bdiff, Bnegate, Bplus, Bmax, Bmin,
  Bmult, Bpoint, Bsave_current_buffer_OBSOLETE, Bgoto_char, Binsert, Bpoint_max, Bpoint_min, Bchar_after,
  Bfollowing_char, Bpreceding_char, Bcurrent_column, Bindent_to, Bscan_buffer_OBSOLETE, Beolp, Beobp, Bbolp,
  Bbobp, Bcurrent_buffer, Bset_buffer, Bsave_current_buffer, Bset_mark_OBSOLETE, Binteractive_p_OBSOLETE,
  Bforward_char, Bforward_word, Bskip_chars_forward, Bskip_chars_backward, Bforward_line, Bchar_syntax,
  Bbuffer_substring, Bdelete_region, Bnarrow_to_region, Bwiden, Bend_of_line,
  Bconstant2 = 129, Bgoto, Bgotoifnil, Bgotoifnonnil, Bgotoifnilelsepop, Bgotoifnonnilelsepop, Breturn,
  Bdiscard, Bdup, Bsave_excursion, Bsave_window_excursion_OBSOLETE, Bsave_restriction, Bcatch_OBSOLETE,
  Bunwind_protect, Bcondition_case_OBSOLETE, Btemp_output_buffer_setup, Btemp_output_buffer_show,
  Bset_marker = 147, Bmatch_beginning, Bmatch_end, Bupcase, Bdowncase, Bstringeqlsign, Bstringlss, Bequal,
  Bnthcdr, Belt, Bmember, Bassq, Bnreverse, Bsetcar, Bsetcdr, Bcar_safe, Bcdr_safe, Bnconc, Bquo, Brem,
  Bnumberp, Bintegerp,
  BlistN = 175, BconcatN, BinsertN, Bstack_set, Bstack_set2, BdiscardN = 182, Bswitch, Bconstant = 192,
  // Synthetic op for primitives called through the table below.
  Bprim = 128,
  // The host's (compiler/vm_host.hpp). Decoded, an operation of 187-189 is
  // an op of its own: Jop2 + N, Jop1 + N, Jop3 + N.
  Bhost_true = 184, Bhost_get, Bhost_put, Bhost_op2, Bhost_op1, Bhost_op3
};
constexpr int Jop2 = 193, Jop1 = Jop2 + VmHost::NOp2, Jop3 = Jop1 + VmHost::NOp1;
static_assert(Jop3 + VmHost::NOp3 <= 256);

VmHost vm_host;

struct Insn {
  void* label;     // direct threading: handler address (linked on first run)
  uint8_t op;
  uint8_t nargs;   // Bprim: argument count
  uint16_t prim;   // Bprim: index into prim table
  uint32_t arg;
};
static_assert(sizeof(Insn) == 16);

// Fused instructions. Half of what byte-code does is fetch an operand and
// then use it, or compare and then branch on the answer: two trips through
// the dispatch, and for a comparison a t or nil made only to be tested. So
// decode() marks the first of such a pair (Insn::prim, on an op that is no
// Bprim) and the loop does both at once and goes on two further. The second
// stays what it was: a jump into it finds it, and whatever the fast case
// does not cover (a float, a bignum, a symbol with position) is left to the
// two as written.
enum Fused : uint16_t {
  F_NONE = 0,
  F_SS, F_SC, F_CS,                         // stack-ref stack-ref | stack-ref constant | constant stack-ref
  F_S_GIN, F_S_GINN,                        // stack-ref, goto-if-nil | goto-if-not-nil
  F_S_CAR, F_S_CDR, F_S_ADD1, F_S_SUB1,     // stack-ref, car | cdr | 1+ | 1-
  F_C_PLUS, F_C_DIFF,                       // constant, + | -
  F_LSS_GIN, F_LSS_GINN, F_GTR_GIN, F_GTR_GINN, F_LEQ_GIN, F_LEQ_GINN, F_GEQ_GIN, F_GEQ_GINN,
  F_NUMEQ_GIN, F_NUMEQ_GINN, F_EQ_GIN, F_EQ_GINN,
  F_CONSP_GIN, F_CONSP_GINN, F_STRINGP_GIN, F_STRINGP_GINN, F_SYMBOLP_GIN, F_SYMBOLP_GINN,
  F_LISTP_GIN, F_LISTP_GINN,
  // three and four at once: (setq i (1+ i)), (setq l (cdr l)), (+ a b), (< i n) and its branch
  F_S_GINEP, F_S_GINNEP, F_C_MULT, F_S_ADD1_SET, F_S_SUB1_SET, F_S_CDR_SET, F_SS_PLUS, F_SS_DIFF, F_SC_PLUS, F_SC_DIFF, F_SS_LSS_GIN, F_SS_LSS_GINN, F_SS_GTR_GIN, F_SS_GTR_GINN, F_SS_LEQ_GIN, F_SS_LEQ_GINN, F_SS_GEQ_GIN, F_SS_GEQ_GINN, F_SS_NUMEQ_GIN, F_SS_NUMEQ_GINN, F_SS_EQ_GIN, F_SS_EQ_GINN, F_SC_LSS_GIN, F_SC_LSS_GINN, F_SC_GTR_GIN, F_SC_GTR_GINN, F_SC_LEQ_GIN, F_SC_LEQ_GINN, F_SC_GEQ_GIN, F_SC_GEQ_GINN, F_SC_NUMEQ_GIN, F_SC_NUMEQ_GINN, F_SC_EQ_GIN, F_SC_EQ_GINN,
  // ... and what the byte compiler's own run, font-lock and indentation do most after those
  F_CC, F_S_CALL, F_C_CALL, F_S_CARSAFE, F_DUP_GIN, F_DUP_GINN, F_SET_GOTO, F_DUP_SET, F_DISCARD_C, F_CAR_C, F_C_EQ_GIN, F_C_EQ_GINN, F_S_CONSP_GIN, F_S_CONSP_GINN,
  F_COUNT
};

struct BcProgram {
  std::vector<Insn> insns;
  std::vector<uint32_t> byte_to_insn;   // for `switch' jump tables (byte offsets)
  bool linked = false;
  uint32_t nclosed = 0;                 // its first constants are each closure's own (make-closure): how many
  std::vector<void*> native;            // per instruction: its machine code, where the interpreter may enter it (jit.inc)
  uint32_t heat = 0;                    // runs and loop turns so far, until it is compiled
  uint32_t misses = 0;                  // times its machine code met what it leaves to the interpreter
  bool jit_generic = false;             // compiled for numbers of any kind (it met floats): arithmetic never leaves
};

// ------------------------------------------------------------ primitive ops
// Ops that simply call a C primitive with a fixed number of stack args.
// Like Emacs, they call the original primitive even if the symbol's
// function was later redefined or advised.
struct PrimOp { uint8_t op; const char* name; int8_t nargs; };
static constexpr PrimOp kPrimOps[] = {
    {Blength, "length", 1}, {Bsymbol_value, "symbol-value", 1}, {Bsymbol_function, "symbol-function", 1},
    {Bset, "set", 2}, {Bfset, "fset", 2}, {Bget, "get", 2}, {Bsubstring, "substring", 3},
    {Bconcat2, "concat", 2}, {Bconcat3, "concat", 3}, {Bconcat4, "concat", 4},
    {Bmax, "max", 2}, {Bmin, "min", 2}, {Bpoint, "point", 0}, {Bgoto_char, "goto-char", 1},
    {Binsert, "insert", 1}, {Bpoint_max, "point-max", 0}, {Bpoint_min, "point-min", 0},
    {Bchar_after, "char-after", 1}, {Bfollowing_char, "following-char", 0},
    {Bpreceding_char, "preceding-char", 0}, {Bcurrent_column, "current-column", 0}, {Bindent_to, "indent-to", 1},
    {Beolp, "eolp", 0}, {Beobp, "eobp", 0}, {Bbolp, "bolp", 0}, {Bbobp, "bobp", 0},
    {Bcurrent_buffer, "current-buffer", 0}, {Bset_buffer, "set-buffer", 1}, {Bforward_char, "forward-char", 1},
    {Bforward_word, "forward-word", 1}, {Bskip_chars_forward, "skip-chars-forward", 2},
    {Bskip_chars_backward, "skip-chars-backward", 2}, {Bforward_line, "forward-line", 1},
    {Bchar_syntax, "char-syntax", 1}, {Bbuffer_substring, "buffer-substring", 2},
    {Bdelete_region, "delete-region", 2}, {Bnarrow_to_region, "narrow-to-region", 2}, {Bwiden, "widen", 0},
    {Bend_of_line, "end-of-line", 1}, {Bset_marker, "set-marker", 3}, {Bmatch_beginning, "match-beginning", 1},
    {Bmatch_end, "match-end", 1}, {Bupcase, "upcase", 1}, {Bdowncase, "downcase", 1},
    {Bstringeqlsign, "string=", 2}, {Bstringlss, "string<", 2}, {Bnthcdr, "nthcdr", 2}, {Belt, "elt", 2},
    {Bmember, "member", 2}, {Bnreverse, "nreverse", 1}, {Bnconc, "nconc", 2},
};
static constexpr size_t N_PRIMS = sizeof(kPrimOps) / sizeof(kPrimOps[0]);
static Subr* prim_subr[N_PRIMS];
static int16_t prim_index_of_op[256];
static Subr* subr_list = nullptr;
static Subr* subr_concat = nullptr;
static Subr* subr_insert = nullptr;

// bytecode.c record_in_backtrace: an inlined byte op that is about to signal
// shows up in the backtrace as a call of its function. Off the hot path: the
// fast checks fail first, then the primitive runs under a frame (and signals,
// or handles the rare non-error case such as aref on a string).
[[gnu::cold, gnu::noinline]] static Value op_slow(Value sym, Value* args, int64_t n) {
  // bytecode.c calls the C primitive (Faset, Fcar ...) directly, whatever
  // the symbol's current definition is: advice or redefinition must not be
  // dereferenced as a subr.
  // (a handful of symbols ask, again and again: the last ones are remembered)
  struct Known { uint64_t sym; Subr* subr; };
  static Known known[8];
  Known& k = known[(sym.bits >> 4) & 7];
  if (k.sym == sym.bits && k.subr) {
    SubrFrame bt(sym, args, n);
    c_barrier += k.subr->barrier;
    Value r = k.subr->fn(args, n);
    c_barrier -= k.subr->barrier;
    return r;
  }
  static std::unordered_map<uint64_t, Subr*> prims;
  Subr*& s = prims[sym.bits];
  if (s) k = {sym.bits, s};
  if (!s) {
    extern Value primitive_function(std::string_view name);
    Value o = primitive_function(symbol_name(sym));
    if (!subrp(o)) return funcall(sym, args, n);
    s = xsubr(o);
  }
  SubrFrame bt(sym, args, n);
  c_barrier += s->barrier;
  Value r = s->fn(args, n);
  c_barrier -= s->barrier;
  return r;
}

static void init_prim_table() {
  for (auto& x : prim_index_of_op) x = -1;
  for (size_t i = 0; i < N_PRIMS; ++i) {
    Value f = xsymbol(intern(kPrimOps[i].name))->function;
    prim_subr[i] = subrp(f) ? xsubr(f) : nullptr;
    prim_index_of_op[kPrimOps[i].op] = int16_t(i);
  }
  subr_list = xsubr(xsymbol(intern("list"))->function);
  subr_concat = xsubr(xsymbol(intern("concat"))->function);
  subr_insert = xsubr(xsymbol(intern("insert"))->function);
}

// ------------------------------------------------------------ decoding
[[noreturn]] static void bad_bytecode(const char* why) { error("Invalid byte code: %s", why); }

static void fuse(BcProgram& prog) {
  static const bool off = std::getenv("ELISPP_NO_FUSE") != nullptr;
  if (off) return;
  auto& v = prog.insns;
  for (size_t i = 0; i + 1 < v.size(); ++i) {
    const uint8_t a = v[i].op, b = v[i + 1].op;
    const bool gin = b == Bgotoifnil, ginn = b == Bgotoifnonnil;
    uint16_t f = F_NONE;
    int len = 2;
    if (a == Bstack_ref && i + 2 < v.size()) {
      const uint8_t c = v[i + 2].op;
      const uint8_t d = i + 3 < v.size() ? v[i + 3].op : 0;
      const bool operand2 = b == Bstack_ref || b == Bconstant;
      if (operand2 && (d == Bgotoifnil || d == Bgotoifnonnil)) {
        const uint16_t k = c == Blss ? F_SS_LSS_GIN : c == Bgtr ? F_SS_GTR_GIN : c == Bleq ? F_SS_LEQ_GIN : c == Bgeq ? F_SS_GEQ_GIN
                           : c == Beqlsign ? F_SS_NUMEQ_GIN : c == Beq ? F_SS_EQ_GIN : F_NONE;
        if (k) f = uint16_t(k + (b == Bconstant ? F_SC_LSS_GIN - F_SS_LSS_GIN : 0) + (d == Bgotoifnonnil ? 1 : 0)), len = 4;
      }
      if (!f && operand2 && (c == Bplus || c == Bdiff))
        f = b == Bstack_ref ? (c == Bplus ? F_SS_PLUS : F_SS_DIFF) : (c == Bplus ? F_SC_PLUS : F_SC_DIFF), len = 3;
      if (!f && c == Bstack_set && (b == Badd1 || b == Bsub1 || b == Bcdr))
        f = b == Badd1 ? F_S_ADD1_SET : b == Bsub1 ? F_S_SUB1_SET : F_S_CDR_SET, len = 3;
      if (!f && b == Bconsp && (c == Bgotoifnil || c == Bgotoifnonnil)) f = c == Bgotoifnil ? F_S_CONSP_GIN : F_S_CONSP_GINN, len = 3;
    }
    if (!f && a == Bconstant && b == Beq && i + 2 < v.size() && (v[i + 2].op == Bgotoifnil || v[i + 2].op == Bgotoifnonnil))
      f = v[i + 2].op == Bgotoifnil ? F_C_EQ_GIN : F_C_EQ_GINN, len = 3;
    if (f) {
    } else if (a == Bstack_ref) {
      f = b == Bstack_ref ? F_SS : b == Bconstant ? F_SC : gin ? F_S_GIN : ginn ? F_S_GINN
          : b == Bgotoifnilelsepop ? F_S_GINEP : b == Bgotoifnonnilelsepop ? F_S_GINNEP
          : b == Bcar ? F_S_CAR : b == Bcdr ? F_S_CDR : b == Badd1 ? F_S_ADD1 : b == Bsub1 ? F_S_SUB1
          : b == Bcall ? F_S_CALL : b == Bcar_safe ? F_S_CARSAFE : F_NONE;
    } else if (a == Bconstant) {
      f = b == Bstack_ref ? F_CS : b == Bplus ? F_C_PLUS : b == Bdiff ? F_C_DIFF : b == Bmult ? F_C_MULT : b == Bconstant ? F_CC : b == Bcall ? F_C_CALL : F_NONE;
    } else if (a == Bdup && (gin || ginn || b == Bstack_set)) {
      f = gin ? F_DUP_GIN : ginn ? F_DUP_GINN : F_DUP_SET;
    } else if (a == Bstack_set && b == Bgoto) {
      f = F_SET_GOTO;
    } else if (a == Bdiscard && b == Bconstant) {
      f = F_DISCARD_C;
    } else if (a == Bcar && b == Bconstant) {
      f = F_CAR_C;
    } else if (gin || ginn) {
      const uint16_t k = a == Blss ? F_LSS_GIN : a == Bgtr ? F_GTR_GIN : a == Bleq ? F_LEQ_GIN : a == Bgeq ? F_GEQ_GIN
                         : a == Beqlsign ? F_NUMEQ_GIN : a == Beq ? F_EQ_GIN : a == Bconsp ? F_CONSP_GIN
                         : a == Bstringp ? F_STRINGP_GIN : a == Bsymbolp ? F_SYMBOLP_GIN : a == Blistp ? F_LISTP_GIN : F_NONE;
      if (k) f = uint16_t(k + (ginn ? 1 : 0));
    }
    if (!f) continue;
    v[i].prim = f;
    i += size_t(len - 1);   // (the rest are part of this one: none starts a group of its own)
  }
}

static std::shared_ptr<BcProgram> decode(Value code_string) {
  String* s = xstring(code_string);
  std::string bytes;
  if (s->multibyte()) {
    for (int64_t c : string_to_chars(code_string)) bytes.push_back(char(char_byte8_p(c) ? char_to_byte8(c) : c));
  } else {
    bytes.assign(s->sv());
  }
  const uint8_t* b = reinterpret_cast<const uint8_t*>(bytes.data());
  size_t n = bytes.size();
  auto prog = std::make_shared<BcProgram>();
  prog->byte_to_insn.assign(n + 1, UINT32_MAX);
  std::vector<size_t> jump_insns;
  size_t pc = 0;
  auto fetch = [&]() -> uint32_t {
    if (pc >= n) bad_bytecode("truncated");
    return b[pc++];
  };
  auto fetch2 = [&]() -> uint32_t {
    uint32_t lo = fetch();
    return lo | (fetch() << 8);
  };
  while (pc < n) {
    prog->byte_to_insn[pc] = uint32_t(prog->insns.size());
    uint8_t op = b[pc++];
    Insn in{nullptr, op, 0, 0, 0};
    if (op < Bpophandler) {
      uint8_t family = op & ~7, sub = op & 7;
      in.op = family;
      in.arg = sub < 6 ? sub : sub == 6 ? fetch() : fetch2();
      if (family == Bstack_ref && in.arg == 0) bad_bytecode("stack-ref 0");
    } else if (op >= Bconstant) {
      in.op = Bconstant;
      in.arg = op - Bconstant;
    } else {
      switch (op) {
        case Bconstant2: in.op = Bconstant; in.arg = fetch2(); break;
        case Bpushconditioncase: case Bpushcatch:
        case Bgoto: case Bgotoifnil: case Bgotoifnonnil: case Bgotoifnilelsepop: case Bgotoifnonnilelsepop:
          in.arg = fetch2();
          jump_insns.push_back(prog->insns.size());
          break;
        case BlistN: case BconcatN: case BinsertN: case Bstack_set: case BdiscardN: in.arg = fetch(); break;
        case Bstack_set2: in.op = Bstack_set; in.arg = fetch2(); break;
        case Bhost_true: if (!vm_host.truth) bad_bytecode("no host"); break;
        case Bhost_get: case Bhost_put: if (!vm_host.get || !vm_host.put) bad_bytecode("no host"); in.arg = fetch2(); break;
        case Bhost_op2: in.arg = fetch(); if (in.arg >= uint32_t(VmHost::NOp2) || !vm_host.op2[in.arg]) bad_bytecode("no host"); in.op = uint8_t(Jop2 + in.arg); break;
        case Bhost_op1: in.arg = fetch(); if (in.arg >= uint32_t(VmHost::NOp1) || !vm_host.op1[in.arg]) bad_bytecode("no host"); in.op = uint8_t(Jop1 + in.arg); break;
        case Bhost_op3: in.arg = fetch(); if (in.arg >= uint32_t(VmHost::NOp3) || !vm_host.op3[in.arg]) bad_bytecode("no host"); in.op = uint8_t(Jop3 + in.arg); break;
        default:
          if (prim_index_of_op[op] >= 0) {
            in.prim = uint16_t(prim_index_of_op[op]);
            in.nargs = uint8_t(kPrimOps[in.prim].nargs);
            in.op = Bprim;
          }
          break;
      }
    }
    prog->insns.push_back(in);
  }
  prog->byte_to_insn[n] = uint32_t(prog->insns.size());
  for (size_t i : jump_insns) {
    uint32_t target = prog->insns[i].arg;
    if (target > n || prog->byte_to_insn[target] == UINT32_MAX) bad_bytecode("bad jump target");
    prog->insns[i].arg = prog->byte_to_insn[target];
  }
  fuse(*prog);
  return prog;
}

// ------------------------------------------------------------ execution
struct BcHandler {
  bool is_catch;
  Value tag;            // catch tag, or list of conditions
  uint32_t target;      // insn index
  Value* sp;            // stack pointer to restore (before pushing the value)
  size_t spec, ghand;   // specpdl depth, global handler stack depth (before push)
  BtFrame* bt;
  int64_t depth;
  // The frame that pushed the handler (inline frames make this non-trivial).
  Code* code;
  Value* frame_top;
  size_t nframes;
  uint32_t barrier;     // c_barrier when it was pushed
};

// A bytecode->bytecode call that stays inside the interpreter loop.
struct InlineFrame {
  Code* code;           // caller
  uint32_t ret_pc;      // caller insn index to resume at
  Value* fnp;           // caller stack slot holding the callee (receives the result)
  Value* frame_top;     // caller's vm_sp
};

// The runs live now, innermost first. A jump over a run (runtime.hpp) skips
// its destructor: vm_release_runs gives the vectors' memory back first.
void* vm_run_top = nullptr;
struct VmState {
  Code* code;
  uint32_t pc;
  Value* sp;
  Value* frame_top;
  std::vector<InlineFrame> frames;
  std::vector<BcHandler> hs;
  JumpPoint* jp = nullptr;   // where a jump to one of `hs' lands: in NBytecode::run
  void* prev;
  VmState() : prev(vm_run_top) { vm_run_top = this; }
  ~VmState() { vm_run_top = prev; }
  VmState(const VmState&) = delete;
};
void vm_release_runs(void* mark) {
  while (vm_run_top && vm_run_top != mark) {
    VmState* s = static_cast<VmState*>(vm_run_top);
    vm_run_top = s->prev;
    std::vector<InlineFrame>().swap(s->frames);
    std::vector<BcHandler>().swap(s->hs);
  }
}

struct NBytecode : Node {
  Code* code;
  static Value run(Node* n, Frame* f);
};

// Pop inline frames above KEEP, restoring depth/backtrace (for unwinding
// out of the interpreter or into an outer handler).
static void unwind_inline(VmState& st, size_t keep) {
  while (st.frames.size() > keep) {
    st.frames.pop_back();
    --lisp_eval_depth;
    backtrace_pop();
  }
}

static void resume_at(VmState& st, size_t i, Value v) {
  GcRoot kv(v);
  // eval.c unwind_to_catch: unbind down to each handler in turn while it
  // is still on the handler list, so an unwind form that signals (or
  // throws) can be caught by the condition-case being resumed, or by an
  // inner one. A signal here propagates to NBytecode::run's retry loop.
  for (size_t j = st.hs.size(); j-- > i;) {
    if (handlers.size() > st.hs[j].ghand + 1) handlers.resize(st.hs[j].ghand + 1);
    unbind_to(st.hs[j].spec);
    if (j > i) st.hs.resize(j);
  }
  BcHandler h = st.hs[i];
  st.hs.resize(i);
  st.frames.resize(h.nframes);
  handlers.resize(h.ghand);
  bt_top = h.bt;
  lisp_eval_depth = h.depth;
  c_barrier = h.barrier;
  vm_sp = h.frame_top;
  st.code = h.code;
  st.frame_top = h.frame_top;
  st.sp = h.sp + 1;
  *st.sp = v;
  st.pc = h.target;
}

static void* dispatch[256];
static void* fused_dispatch[F_COUNT];
static Value vm_throw_subr = Qnil;   // `throw', for the VM's in-run catch path
#include "compiler/jit.inc"
static inline void* plain_label(const Insn& in) { return in.prim && in.op != Bprim ? fused_dispatch[in.prim] : dispatch[in.op]; }
static void link(BcProgram& P) {
  for (Insn& in : P.insns) in.label = plain_label(in);
  P.linked = true;
#if ELISPP_JIT
  // Where its loops come round, and where it starts if it starts with a long
  // plain stretch, the interpreter counts (op_warm): a function that gets
  // there often enough is compiled. (Counting costs a dispatch each time:
  // not at the start of every function.)
  if (jit::usable() && P.insns.size() >= size_t(jit::min_run)) {
    size_t run = 0;
    while (run < P.insns.size() && run < 12 && jit::Compiler::plain_op(P.insns[run].op) && !jit::Compiler::is_jump(P.insns[run].op)) ++run;
    if (run >= 12 || jit::hot <= 2) P.insns[0].label = jit::warm_label;
    for (size_t i = 0; i < P.insns.size(); ++i) {
      const Insn& in = P.insns[i];
      if (jit::Compiler::is_jump(in.op) && in.arg <= i) P.insns[in.arg].label = jit::warm_label;
    }
  }
#endif
}

// Back to the interpreter alone.
[[maybe_unused]] static void unjit(BcProgram& P) {
  for (size_t i = 0; i < P.native.size(); ++i) if (P.native[i]) P.insns[i].label = plain_label(P.insns[i]);
  P.native.clear();
}

static Value exec(VmState& st) {
  Code* code = st.code;
  const Insn* insns;
  const Value* K;
  auto load_code = [&](Code* c) {
    code = c;
    st.code = c;
    if (!c->bc->linked) [[unlikely]] link(*c->bc);
    insns = c->bc->insns.data();
    K = xvector(c->bc_consts)->items();
  };
  Value* sp = st.sp;
  Value* frame_top = st.frame_top;
  std::vector<BcHandler>& hs = st.hs;
  const Insn* ip;

#define TOP (*sp)
#define PUSH(v) (*++sp = (v))
#define POP (*sp--)
#ifdef ELISPP_OPSTAT   // which pairs of instructions follow each other most: what to fuse next
  static uint64_t opstat[256][256];
  static uint8_t opprev = 0;
  static struct OpstatDump { ~OpstatDump() {
    std::vector<std::pair<uint64_t, int>> all; uint64_t total = 0;
    for (int a = 0; a < 256; ++a) for (int b = 0; b < 256; ++b) if (opstat[a][b]) { all.push_back({opstat[a][b], a * 256 + b}); total += opstat[a][b]; }
    std::sort(all.rbegin(), all.rend());
    fprintf(stderr, "opstat: %llu dispatches\n", (unsigned long long)total);
    for (size_t i = 0; i < all.size() && i < 45; ++i) fprintf(stderr, "  %5.2f%%  %3d -> %3d\n", 100.0 * double(all[i].first) / double(total), all[i].second / 256, all[i].second % 256);
  } } opstat_dump;
#define OPCOUNT (++opstat[opprev][ip->op], opprev = ip->op)
#define NEXT { ++ip; OPCOUNT; goto* ip->label; }
#define DISPATCH { OPCOUNT; goto* ip->label; }
#else
#define NEXT goto*(++ip)->label
#define DISPATCH goto* ip->label
#endif

  static bool init = false;
  if (!init) [[unlikely]] {
    vm_throw_subr = xsymbol(Q<"throw">)->function;
#if ELISPP_JIT
    jit::entry_label = &&op_jit;
    jit::warm_label = &&op_warm;
#endif
    for (auto& d : dispatch) d = &&op_bad;
    dispatch[Bstack_ref] = &&op_stack_ref;
    dispatch[Bvarref] = &&op_varref;
    dispatch[Bvarset] = &&op_varset;
    dispatch[Bvarbind] = &&op_varbind;
    dispatch[Bcall] = &&op_call;
    dispatch[Bunbind] = &&op_unbind;
    dispatch[Bpophandler] = &&op_pophandler;
    dispatch[Bpushconditioncase] = &&op_pushcondcase;
    dispatch[Bpushcatch] = &&op_pushcatch;
    dispatch[Bnth] = &&op_nth;
    dispatch[Bsymbolp] = &&op_symbolp;
    dispatch[Bconsp] = &&op_consp;
    dispatch[Bstringp] = &&op_stringp;
    dispatch[Blistp] = &&op_listp;
    dispatch[Beq] = &&op_eq;
    dispatch[Bmemq] = &&op_memq;
    dispatch[Bnot] = &&op_not;
    dispatch[Bcar] = &&op_car;
    dispatch[Bcdr] = &&op_cdr;
    dispatch[Bcons] = &&op_cons;
    dispatch[Blist1] = &&op_list1;
    dispatch[Blist2] = &&op_list2;
    dispatch[Blist3] = &&op_list3;
    dispatch[Blist4] = &&op_list4;
    dispatch[Baref] = &&op_aref;
    dispatch[Baset] = &&op_aset;
    dispatch[Bsub1] = &&op_sub1;
    dispatch[Badd1] = &&op_add1;
    dispatch[Beqlsign] = &&op_eqlsign;
    dispatch[Bgtr] = &&op_gtr;
    dispatch[Blss] = &&op_lss;
    dispatch[Bleq] = &&op_leq;
    dispatch[Bgeq] = &&op_geq;
    dispatch[Bdiff] = &&op_diff;
    dispatch[Bplus] = &&op_plus;
    dispatch[Bmult] = &&op_mult;
    dispatch[Bnegate] = &&op_negate;
    dispatch[Bquo] = &&op_quo;
    dispatch[Brem] = &&op_rem;
    dispatch[Bprim] = &&op_prim;
    dispatch[Bsave_current_buffer] = &&op_save_current_buffer;
    dispatch[Bsave_current_buffer_OBSOLETE] = &&op_save_current_buffer;
    dispatch[Bconstant] = &&op_constant;
    dispatch[Bgoto] = &&op_goto;
    dispatch[Bgotoifnil] = &&op_gotoifnil;
    dispatch[Bgotoifnonnil] = &&op_gotoifnonnil;
    dispatch[Bgotoifnilelsepop] = &&op_gotoifnilelsepop;
    dispatch[Bgotoifnonnilelsepop] = &&op_gotoifnonnilelsepop;
    dispatch[Breturn] = &&op_return;
    dispatch[Bdiscard] = &&op_discard;
    dispatch[Bdup] = &&op_dup;
    dispatch[Bsave_excursion] = &&op_save_excursion;
    dispatch[Bsave_restriction] = &&op_save_restriction;
    dispatch[Bcatch_OBSOLETE] = &&op_catch_obsolete;
    dispatch[Bunwind_protect] = &&op_unwind_protect;
    dispatch[Bcondition_case_OBSOLETE] = &&op_condition_case_obsolete;
    dispatch[Bequal] = &&op_equal;
    dispatch[Bassq] = &&op_assq;
    dispatch[Bsetcar] = &&op_setcar;
    dispatch[Bsetcdr] = &&op_setcdr;
    dispatch[Bcar_safe] = &&op_car_safe;
    dispatch[Bcdr_safe] = &&op_cdr_safe;
    dispatch[Bnumberp] = &&op_numberp;
    dispatch[Bintegerp] = &&op_integerp;
    dispatch[BlistN] = &&op_listN;
    dispatch[BconcatN] = &&op_concatN;
    dispatch[BinsertN] = &&op_insertN;
    dispatch[Bstack_set] = &&op_stack_set;
    dispatch[BdiscardN] = &&op_discardN;
    dispatch[Bswitch] = &&op_switch;
    dispatch[Bhost_true] = &&op_host_true;
    dispatch[Bhost_get] = &&op_host_get;
    dispatch[Bhost_put] = &&op_host_put;
    for (int i = 0; i < VmHost::NOp2; ++i) dispatch[Jop2 + i] = &&op_host_op2;
    for (int i = 0; i < VmHost::NOp1; ++i) dispatch[Jop1 + i] = &&op_host_op1;
    for (int i = 0; i < VmHost::NOp3; ++i) dispatch[Jop3 + i] = &&op_host_op3;
    dispatch[Jop2 + VmHost::Add] = &&op_host_add;
    dispatch[Jop2 + VmHost::Sub] = &&op_host_sub;
    dispatch[Jop2 + VmHost::Mul] = &&op_host_mul;
    dispatch[Jop2 + VmHost::Lt] = &&op_host_lt;
    dispatch[Jop2 + VmHost::Gt] = &&op_host_gt;
    dispatch[Jop2 + VmHost::Le] = &&op_host_le;
    dispatch[Jop2 + VmHost::Ge] = &&op_host_ge;
    dispatch[Jop2 + VmHost::Same] = &&op_host_same;
    dispatch[Jop2 + VmHost::Equal] = &&op_host_equal;
    dispatch[Jop2 + VmHost::And] = &&op_host_and;
    dispatch[Jop2 + VmHost::Or] = &&op_host_or;
    dispatch[Jop2 + VmHost::Xor] = &&op_host_xor;
    dispatch[Jop2 + VmHost::GetEl] = &&op_host_get_el;
    dispatch[Jop1 + VmHost::Inc] = &&op_host_inc;
    dispatch[Jop1 + VmHost::Dec] = &&op_host_dec;
#define FUSED(name) fused_dispatch[F_##name] = &&f_##name
    FUSED(SS); FUSED(SC); FUSED(CS); FUSED(S_GIN); FUSED(S_GINN); FUSED(S_CAR); FUSED(S_CDR); FUSED(S_ADD1); FUSED(S_SUB1);
    FUSED(C_PLUS); FUSED(C_DIFF);
    FUSED(LSS_GIN); FUSED(LSS_GINN); FUSED(GTR_GIN); FUSED(GTR_GINN); FUSED(LEQ_GIN); FUSED(LEQ_GINN); FUSED(GEQ_GIN); FUSED(GEQ_GINN);
    FUSED(NUMEQ_GIN); FUSED(NUMEQ_GINN); FUSED(EQ_GIN); FUSED(EQ_GINN);
    FUSED(CONSP_GIN); FUSED(CONSP_GINN); FUSED(STRINGP_GIN); FUSED(STRINGP_GINN); FUSED(SYMBOLP_GIN); FUSED(SYMBOLP_GINN);
    FUSED(LISTP_GIN); FUSED(LISTP_GINN);
    FUSED(CC); FUSED(S_CALL); FUSED(C_CALL); FUSED(S_CARSAFE); FUSED(DUP_GIN); FUSED(DUP_GINN); FUSED(SET_GOTO); FUSED(DUP_SET); FUSED(DISCARD_C); FUSED(CAR_C); FUSED(C_EQ_GIN); FUSED(C_EQ_GINN); FUSED(S_CONSP_GIN); FUSED(S_CONSP_GINN);
    FUSED(S_GINEP); FUSED(S_GINNEP); FUSED(C_MULT); FUSED(S_ADD1_SET); FUSED(S_SUB1_SET); FUSED(S_CDR_SET); FUSED(SS_PLUS); FUSED(SS_DIFF); FUSED(SC_PLUS); FUSED(SC_DIFF); FUSED(SS_LSS_GIN); FUSED(SS_LSS_GINN); FUSED(SS_GTR_GIN); FUSED(SS_GTR_GINN); FUSED(SS_LEQ_GIN); FUSED(SS_LEQ_GINN); FUSED(SS_GEQ_GIN); FUSED(SS_GEQ_GINN); FUSED(SS_NUMEQ_GIN); FUSED(SS_NUMEQ_GINN); FUSED(SS_EQ_GIN); FUSED(SS_EQ_GINN); FUSED(SC_LSS_GIN); FUSED(SC_LSS_GINN); FUSED(SC_GTR_GIN); FUSED(SC_GTR_GINN); FUSED(SC_LEQ_GIN); FUSED(SC_LEQ_GINN); FUSED(SC_GEQ_GIN); FUSED(SC_GEQ_GINN); FUSED(SC_NUMEQ_GIN); FUSED(SC_NUMEQ_GINN); FUSED(SC_EQ_GIN); FUSED(SC_EQ_GINN);
#undef FUSED
    init = true;
  }
  load_code(code);
  ip = insns + st.pc;
  DISPATCH;

// ---- fused pairs (see Fused): the second instruction is ip[1]
#define NEXT2 goto*(ip += 2)->label
// the branch of ip[1], taken (its operand already off the stack)
#define TAKE_JUMP { const Insn* j = ip + 1; \
    if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } \
    ip = insns + j->arg; DISPATCH; }
f_SS: { Value v = sp[-int64_t(ip->arg)]; PUSH(v); Value w = sp[-int64_t(ip[1].arg)]; PUSH(w); NEXT2; }
f_SC: { Value v = sp[-int64_t(ip->arg)]; PUSH(v); PUSH(K[ip[1].arg]); NEXT2; }
f_CS: { PUSH(K[ip->arg]); Value w = sp[-int64_t(ip[1].arg)]; PUSH(w); NEXT2; }
f_S_GIN: { if (nilp(sp[-int64_t(ip->arg)])) TAKE_JUMP; NEXT2; }
f_S_GINN: { if (!nilp(sp[-int64_t(ip->arg)])) TAKE_JUMP; NEXT2; }
f_S_CAR: { Value v = sp[-int64_t(ip->arg)]; if (consp(v)) [[likely]] { PUSH(XCAR(v)); NEXT2; } goto op_stack_ref; }
f_S_CDR: { Value v = sp[-int64_t(ip->arg)]; if (consp(v)) [[likely]] { PUSH(XCDR(v)); NEXT2; } goto op_stack_ref; }
f_S_ADD1: {
  Value v = sp[-int64_t(ip->arg)];
  if (fixnump(v) && v.bits != make_fixnum(MOST_POSITIVE_FIXNUM).bits) [[likely]] { PUSH(Value{v.bits + 4}); NEXT2; }
  goto op_stack_ref;
}
f_S_SUB1: {
  Value v = sp[-int64_t(ip->arg)];
  if (fixnump(v) && v.bits != make_fixnum(MOST_NEGATIVE_FIXNUM).bits) [[likely]] { PUSH(Value{v.bits - 4}); NEXT2; }
  goto op_stack_ref;
}
f_C_PLUS: {
  Value b = K[ip->arg], a = TOP;
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_add_overflow(int64_t(a.bits), int64_t(b.bits), &r)) [[likely]] { TOP = Value{uint64_t(r)}; NEXT2; }
  goto op_constant;
}
f_C_DIFF: {
  Value b = K[ip->arg], a = TOP;
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_sub_overflow(int64_t(a.bits), int64_t(b.bits), &r)) [[likely]] { TOP = Value{uint64_t(r)}; NEXT2; }
  goto op_constant;
}
// a comparison of two small integers and the branch on it; anything else: the comparison as written
#define F_COMPARE(NAME, CMP, SLOW) \
  f_##NAME##_GIN: { Value b = sp[0], a = sp[-1]; \
    if (fixnump(a) && fixnump(b)) [[likely]] { sp -= 2; if (int64_t(a.bits) CMP int64_t(b.bits)) NEXT2; TAKE_JUMP; } \
    goto SLOW; } \
  f_##NAME##_GINN: { Value b = sp[0], a = sp[-1]; \
    if (fixnump(a) && fixnump(b)) [[likely]] { sp -= 2; if (int64_t(a.bits) CMP int64_t(b.bits)) TAKE_JUMP; NEXT2; } \
    goto SLOW; }
F_COMPARE(LSS, <, op_lss)
F_COMPARE(GTR, >, op_gtr)
F_COMPARE(LEQ, <=, op_leq)
F_COMPARE(GEQ, >=, op_geq)
F_COMPARE(NUMEQ, ==, op_eqlsign)
#undef F_COMPARE
f_EQ_GIN: {
  Value b = sp[0], a = sp[-1];
  if (a == b) { sp -= 2; NEXT2; }
  if (symbols_with_pos_enabled_flag) [[unlikely]] goto op_eq;
  sp -= 2;
  TAKE_JUMP;
}
f_EQ_GINN: {
  Value b = sp[0], a = sp[-1];
  if (a == b) { sp -= 2; TAKE_JUMP; }
  if (symbols_with_pos_enabled_flag) [[unlikely]] goto op_eq;
  sp -= 2;
  NEXT2;
}
#define F_PREDICATE(NAME, TEST) \
  f_##NAME##_GIN: { Value v = POP; if (TEST) NEXT2; TAKE_JUMP; } \
  f_##NAME##_GINN: { Value v = POP; if (TEST) TAKE_JUMP; NEXT2; }
F_PREDICATE(CONSP, consp(v))
F_PREDICATE(STRINGP, stringp(v))
F_PREDICATE(SYMBOLP, lisp_symbolp(v))
F_PREDICATE(LISTP, listp(v))
#undef F_PREDICATE
f_CC: { PUSH(K[ip->arg]); PUSH(K[ip[1].arg]); NEXT2; }
f_S_CALL: { Value v = sp[-int64_t(ip->arg)]; PUSH(v); ++ip; goto op_call; }
f_C_CALL: { PUSH(K[ip->arg]); ++ip; goto op_call; }
f_S_CARSAFE: { Value v = sp[-int64_t(ip->arg)]; PUSH(consp(v) ? XCAR(v) : Qnil); NEXT2; }
f_DUP_GIN: { if (nilp(TOP)) TAKE_JUMP; NEXT2; }
f_DUP_GINN: { if (!nilp(TOP)) TAKE_JUMP; NEXT2; }
f_DUP_SET: { sp[1 - int64_t(ip[1].arg)] = TOP; NEXT2; }
f_DISCARD_C: { TOP = K[ip[1].arg]; NEXT2; }
f_CAR_C: { Value v = TOP; if (consp(v)) [[likely]] { TOP = XCAR(v); PUSH(K[ip[1].arg]); NEXT2; } goto op_car; }
f_SET_GOTO: { Value* p = sp - int64_t(ip->arg); *p = POP; TAKE_JUMP; }
f_C_EQ_GIN: {
  Value a = TOP, b = K[ip->arg];
  if (!(a == b) && symbols_with_pos_enabled_flag) [[unlikely]] goto op_constant;
  --sp;
  if (a == b) goto*(ip += 3)->label;
  { const Insn* j = ip + 2; if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } ip = insns + j->arg; DISPATCH; }
}
f_C_EQ_GINN: {
  Value a = TOP, b = K[ip->arg];
  if (!(a == b) && symbols_with_pos_enabled_flag) [[unlikely]] goto op_constant;
  --sp;
  if (!(a == b)) goto*(ip += 3)->label;
  { const Insn* j = ip + 2; if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } ip = insns + j->arg; DISPATCH; }
}
f_S_CONSP_GIN: {
  if (consp(sp[-int64_t(ip->arg)])) goto*(ip += 3)->label;
  { const Insn* j = ip + 2; if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } ip = insns + j->arg; DISPATCH; }
}
f_S_CONSP_GINN: {
  if (!consp(sp[-int64_t(ip->arg)])) goto*(ip += 3)->label;
  { const Insn* j = ip + 2; if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } ip = insns + j->arg; DISPATCH; }
}
f_S_GINEP: { Value v = sp[-int64_t(ip->arg)]; if (nilp(v)) { PUSH(v); TAKE_JUMP; } NEXT2; }
f_S_GINNEP: { Value v = sp[-int64_t(ip->arg)]; if (!nilp(v)) { PUSH(v); TAKE_JUMP; } NEXT2; }
f_C_MULT: {
  Value b = K[ip->arg], a = TOP;
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_mul_overflow(xfixnum(a), xfixnum(b), &r) && fixnum_in_range(r)) [[likely]] { TOP = make_fixnum(r); NEXT2; }
  goto op_constant;
}
// three: the slot the third stores into is counted from the stack as it is after the first's push
#define NEXT3 goto*(ip += 3)->label
f_S_ADD1_SET: {
  Value v = sp[-int64_t(ip->arg)];
  if (fixnump(v) && v.bits != make_fixnum(MOST_POSITIVE_FIXNUM).bits) [[likely]] { sp[1 - int64_t(ip[2].arg)] = Value{v.bits + 4}; NEXT3; }
  goto op_stack_ref;
}
f_S_SUB1_SET: {
  Value v = sp[-int64_t(ip->arg)];
  if (fixnump(v) && v.bits != make_fixnum(MOST_NEGATIVE_FIXNUM).bits) [[likely]] { sp[1 - int64_t(ip[2].arg)] = Value{v.bits - 4}; NEXT3; }
  goto op_stack_ref;
}
f_S_CDR_SET: {
  Value v = sp[-int64_t(ip->arg)];
  if (consp(v)) [[likely]] { sp[1 - int64_t(ip[2].arg)] = XCDR(v); NEXT3; }
  goto op_stack_ref;
}
#define F_ARITH3(NAME, SECOND, OVERFLOW) \
  f_##NAME: { Value a = sp[-int64_t(ip->arg)], b = SECOND; int64_t r; \
    if (fixnump(a) && fixnump(b) && !OVERFLOW(int64_t(a.bits), int64_t(b.bits), &r)) [[likely]] { PUSH(Value{uint64_t(r)}); NEXT3; } \
    goto op_stack_ref; }
F_ARITH3(SS_PLUS, sp[1 - int64_t(ip[1].arg)], __builtin_add_overflow)
F_ARITH3(SS_DIFF, sp[1 - int64_t(ip[1].arg)], __builtin_sub_overflow)
F_ARITH3(SC_PLUS, K[ip[1].arg], __builtin_add_overflow)
F_ARITH3(SC_DIFF, K[ip[1].arg], __builtin_sub_overflow)
#undef F_ARITH3
#undef NEXT3
// four: two operands, a comparison and the branch on it, with nothing pushed at all
#define NEXT4 goto*(ip += 4)->label
#define TAKE_JUMP4 { const Insn* j = ip + 3; \
    if (insns + j->arg <= j && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] { ip = j; maybe_quit(); } \
    ip = insns + j->arg; DISPATCH; }
#define F_COMPARE4(NAME, SECOND, CMP) \
  f_##NAME##_GIN: { Value a = sp[-int64_t(ip->arg)], b = SECOND; \
    if (fixnump(a) && fixnump(b)) [[likely]] { if (int64_t(a.bits) CMP int64_t(b.bits)) NEXT4; TAKE_JUMP4; } \
    goto op_stack_ref; } \
  f_##NAME##_GINN: { Value a = sp[-int64_t(ip->arg)], b = SECOND; \
    if (fixnump(a) && fixnump(b)) [[likely]] { if (int64_t(a.bits) CMP int64_t(b.bits)) TAKE_JUMP4; NEXT4; } \
    goto op_stack_ref; }
#define F_EQ4(NAME, SECOND) \
  f_##NAME##_GIN: { Value a = sp[-int64_t(ip->arg)], b = SECOND; \
    if (a == b) NEXT4; if (symbols_with_pos_enabled_flag) [[unlikely]] goto op_stack_ref; TAKE_JUMP4; } \
  f_##NAME##_GINN: { Value a = sp[-int64_t(ip->arg)], b = SECOND; \
    if (a == b) TAKE_JUMP4; if (symbols_with_pos_enabled_flag) [[unlikely]] goto op_stack_ref; NEXT4; }
F_COMPARE4(SS_LSS, sp[1 - int64_t(ip[1].arg)], <)
F_COMPARE4(SS_GTR, sp[1 - int64_t(ip[1].arg)], >)
F_COMPARE4(SS_LEQ, sp[1 - int64_t(ip[1].arg)], <=)
F_COMPARE4(SS_GEQ, sp[1 - int64_t(ip[1].arg)], >=)
F_COMPARE4(SS_NUMEQ, sp[1 - int64_t(ip[1].arg)], ==)
F_EQ4(SS_EQ, sp[1 - int64_t(ip[1].arg)])
F_COMPARE4(SC_LSS, K[ip[1].arg], <)
F_COMPARE4(SC_GTR, K[ip[1].arg], >)
F_COMPARE4(SC_LEQ, K[ip[1].arg], <=)
F_COMPARE4(SC_GEQ, K[ip[1].arg], >=)
F_COMPARE4(SC_NUMEQ, K[ip[1].arg], ==)
F_EQ4(SC_EQ, K[ip[1].arg])
#undef F_COMPARE4
#undef F_EQ4
#undef TAKE_JUMP4
#undef NEXT4
#undef TAKE_JUMP
#undef NEXT2
op_stack_ref: { Value v = sp[-int64_t(ip->arg)]; PUSH(v); NEXT; }
op_varref: {
  Value sym = K[ip->arg];
  Symbol* s = xsymbol(sym);
  Value v = s->redirect == Redirect::Plain ? s->val : find_symbol_value(sym);
  if (v == Qunbound) [[unlikely]] xsignal1(Qvoid_variable, sym);
  PUSH(v);
  NEXT;
}
op_varset: {
  Value sym = K[ip->arg];
  Symbol* s = xsymbol(sym);
  Value v = POP;
  if (s->redirect == Redirect::Plain && s->trap == Trap::None) [[likely]] s->val = v;
  else set_internal(sym, v);
  NEXT;
}
op_varbind: { specbind(K[ip->arg], POP); NEXT; }
op_call: {
  if (quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();   // eval.c's QUIT at a call
  int64_t n = ip->arg;
  Value* fnp = sp - n;
  Value fn = *fnp;
  if (symbolp(fn) && !nilp(fn)) [[likely]] {
    Value def = xsymbol(fn)->function;
    if (closurep(def) || subrp(def)) fn = def;
  }
  // (throw TAG VALUE) to a catch of this run (cl-block / cl-return-from,
  // catch in a loop): jump there as eval.c's unwind_to_catch does, without
  // a C++ exception unwinding every frame (8 us each; flex completion threw
  // once per candidate). Only when this run's catcher is the innermost one
  // for TAG (handlers above it are this run's own, or none).
  if (n == 2 && fn == vm_throw_subr) [[unlikely]] {
    const Value tag = fnp[1];
    size_t g = handlers.size();
    while (g-- > 0 && !(handlers[g].kind == Handler::Catch && handlers[g].tag == tag)) {}
    size_t i = hs.size();
    while (i-- > 0 && !(hs[i].is_catch && hs[i].tag == tag)) {}
    if (g != size_t(-1) && i != size_t(-1) && hs[i].ghand == g) {
      st.sp = sp;
      st.frame_top = frame_top;
      st.pc = uint32_t(ip - insns);
      resume_at(st, i, fnp[2]);   // may signal from an unwind form: run()'s retry loop takes it
      load_code(st.code);
      sp = st.sp;
      frame_top = st.frame_top;
      ip = insns + st.pc;
      DISPATCH;
    }
  }
  Value r;
  if (subrp(fn)) {
    Subr* s = xsubr(fn);
    if (s->max_args == MANY || n == s->max_args) [[likely]] {
      if (n < s->min_args) xsignal2(Qwrong_number_of_arguments, fn, make_fixnum(n));
      vm_sp = fnp + 1 + n;
      {
        SubrFrame bt(fn, fnp + 1, n);
        c_barrier += s->barrier;
        r = s->fn(fnp + 1, n);
        c_barrier -= s->barrier;
      }
      vm_sp = frame_top;
    } else {
      r = call_subr(s, fnp + 1, n);
    }
  } else if (closurep(fn)) {
    Closure* c = xclosure(fn);
    if (!nilp(c->code)) [[likely]] {
      Code* cc = xcode(c->code);
      if (cc->bc && cc->simple && int64_t(cc->nreq) == n && c->ncaps() == 0) [[likely]] {
        // Inline frame: the callee's arguments are already its stack bottom.
        // Emacs's bytecode->bytecode path signals a plain `error' here.
        if (++lisp_eval_depth > max_lisp_eval_depth) [[unlikely]] {
          if (max_lisp_eval_depth < 100) max_lisp_eval_depth = 100;
          if (lisp_eval_depth > max_lisp_eval_depth) {
            --lisp_eval_depth;
            xsignal1(Qerror, make_string_auto("Lisp nesting exceeds ‘max-lisp-eval-depth’"));
          }
        }
        Value* fp = fnp + 1;
        if (fp + cc->nslots > vm_stack_end) [[unlikely]] vm_stack_overflow();
        backtrace_push(fn, fp, n);
        st.frames.push_back({code, uint32_t(ip - insns + 1), fnp, frame_top});
        frame_top = vm_sp = fp + cc->nslots;
        load_code(cc);
        sp = fp + n - 1;
        ip = insns;
        DISPATCH;
      }
    }
    vm_sp = fnp + 1 + n;   // the callee adopts its argument window
    if (!nilp(c->code) && xcode(c->code)->simple) [[likely]] {
      Code* cc = xcode(c->code);
      r = invoke_simple(cc, c->ncaps() ? c->caps() : cc->own_caps.data(), fnp + 1, n, fn);
    } else {
      r = call_closure(fn, fnp + 1, n, true);
    }
    vm_sp = frame_top;
  } else {
    vm_sp = fnp + 1 + n;
    r = funcall_raw(*fnp, fnp + 1, n);
    vm_sp = frame_top;
  }
  sp = fnp;
  *sp = r;
  NEXT;
}
op_unbind: { unbind_to(specpdl.size() - ip->arg); NEXT; }
op_pophandler: {
  handlers.resize(hs.back().ghand);
  hs.pop_back();
  NEXT;
}
op_pushcondcase:
op_pushcatch: {
  bool is_catch = ip->op == Bpushcatch;
  Value tag = POP;
  hs.push_back({is_catch, tag, ip->arg, sp, specpdl.size(), handlers.size(), bt_top, lisp_eval_depth, code,
                frame_top, st.frames.size(), c_barrier});
  handlers.push_back({is_catch ? Handler::Catch : Handler::CondCase, tag, Qnil, st.jp});
  NEXT;
}
op_nth: {
  Value l = POP;
  if (fixnump(TOP) && consp(l)) TOP = nth_value(TOP, l);
  else TOP = op_slow(Q<"nth">, sp, 2);
  NEXT;
}
op_symbolp: { TOP = boolv(lisp_symbolp(TOP)); NEXT; }
op_consp: { TOP = boolv(consp(TOP)); NEXT; }
op_stringp: { TOP = boolv(stringp(TOP)); NEXT; }
op_listp: { TOP = boolv(listp(TOP)); NEXT; }
op_eq: { Value b = POP; TOP = inl::eq(TOP, b); NEXT; }
op_memq: { Value l = POP; TOP = memq_value(TOP, l); NEXT; }
op_not: { TOP = boolv(nilp(TOP)); NEXT; }
op_car: { TOP = consp(TOP) ? XCAR(TOP) : nilp(TOP) ? Qnil : op_slow(Q<"car">, sp, 1); NEXT; }
op_cdr: { TOP = consp(TOP) ? XCDR(TOP) : nilp(TOP) ? Qnil : op_slow(Q<"cdr">, sp, 1); NEXT; }
op_cons: { Value d = POP; TOP = cons(TOP, d); NEXT; }
op_list1: { TOP = cons(TOP, Qnil); NEXT; }
op_list2: { Value b = POP; TOP = list2(TOP, b); NEXT; }
op_list3: { sp -= 2; TOP = list3(sp[0], sp[1], sp[2]); NEXT; }
op_list4: { sp -= 3; TOP = cons(sp[0], list3(sp[1], sp[2], sp[3])); NEXT; }
op_aref: {
  Value i = POP;
  if (vectorp(TOP) && fixnump(i) && xfixnum(i) >= 0 && uint64_t(xfixnum(i)) < xvector(TOP)->size) [[likely]]
    TOP = xvector(TOP)->items()[xfixnum(i)];
  else if (recordp(TOP) && fixnump(i) && xfixnum(i) >= 0 && uint64_t(xfixnum(i)) < xvector(TOP)->size)
    TOP = xvector(TOP)->items()[xfixnum(i)];
  else if (stringp(TOP) && fixnump(i) && xfixnum(i) >= 0 && xfixnum(i) < xstring(TOP)->size && !xstring(TOP)->multibyte())
    TOP = make_fixnum(xstring(TOP)->data[xfixnum(i)]);
  else
    TOP = op_slow(Q<"aref">, sp, 2);
  NEXT;
}
op_aset: {
  sp -= 2;
  if ((vectorp(sp[0]) || recordp(sp[0])) && fixnump(sp[1]) && xfixnum(sp[1]) >= 0 && uint64_t(xfixnum(sp[1])) < xvector(sp[0])->size)
      [[likely]]
    TOP = xvector(sp[0])->items()[xfixnum(sp[1])] = sp[2];
  else
    TOP = op_slow(Q<"aset">, sp, 3);
  NEXT;
}
op_sub1: { TOP = fast_sub1(check_number(TOP)); NEXT; }
op_add1: { TOP = fast_add1(check_number(TOP)); NEXT; }
op_eqlsign: { Value b = POP; TOP = boolv(fast_numeq(TOP, b)); NEXT; }
op_gtr: { Value b = POP; TOP = boolv(fast_gt(TOP, b)); NEXT; }
op_lss: { Value b = POP; TOP = boolv(fast_lt(TOP, b)); NEXT; }
op_leq: { Value b = POP; TOP = boolv(fast_le(TOP, b)); NEXT; }
op_geq: { Value b = POP; TOP = boolv(fast_ge(TOP, b)); NEXT; }
op_diff: { Value b = POP; TOP = fast_sub2(TOP, b); NEXT; }
op_plus: { Value b = POP; TOP = fast_add2(TOP, b); NEXT; }
op_mult: {
  Value b = POP, a = TOP;
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_mul_overflow(xfixnum(a), xfixnum(b), &r) && fixnum_in_range(r)) [[likely]]
    TOP = make_fixnum(r);
  else TOP = arith_mul2(a, b);
  NEXT;
}
op_negate: {
  Value a = TOP;
  TOP = fixnump(a) && a.bits != make_fixnum(MOST_NEGATIVE_FIXNUM).bits ? make_fixnum(-xfixnum(a)) : arith_neg(a);
  NEXT;
}
op_quo: {
  Value b = POP, a = TOP;
  if (fixnump(a) && fixnump(b) && xfixnum(b) != 0 && !(xfixnum(a) == MOST_NEGATIVE_FIXNUM && xfixnum(b) == -1)) [[likely]]
    TOP = make_fixnum(xfixnum(a) / xfixnum(b));
  else {
    Value args[2] = {a, b};
    TOP = funcall(Q<"/">, args, 2);
  }
  NEXT;
}
op_rem: {
  Value b = POP, a = TOP;
  if (fixnump(a) && fixnump(b) && xfixnum(b) != 0) [[likely]] TOP = make_fixnum(xfixnum(a) % xfixnum(b));
  else {
    Value args[2] = {a, b};
    TOP = funcall(Q<"%">, args, 2);
  }
  NEXT;
}
op_prim: {
  int64_t n = ip->nargs;
  Value* args = sp - n + 1;
  Subr* s = prim_subr[ip->prim];
  Value r = s ? call_subr(s, args, n) : funcall(intern(kPrimOps[ip->prim].name), args, n);
  sp = args;
  *sp = r;
  NEXT;
}
op_save_current_buffer: { record_unwind(SpecBinding::UnwindBuffer, save_state(2)); NEXT; }
op_save_excursion: { record_unwind(SpecBinding::UnwindExcursion, save_state(0)); NEXT; }
op_save_restriction: { record_unwind(SpecBinding::UnwindRestriction, save_state(1)); NEXT; }
op_unwind_protect: {
  Value h = POP;
  // Old bytecode passes a list of forms instead of a function.
  if (!nilp(funcall_lisp(Q<"functionp">, {h}))) record_unwind(SpecBinding::UnwindCall, h);
  else record_unwind(SpecBinding::UnwindCall, make_interpreted_closure(Qnil, h, Qnil, Qnil, Qnil));
  NEXT;
}
op_catch_obsolete: {
  Value body = POP;
  TOP = eval_form(list3(Q<"catch">, list2(Qquote, TOP), body), Qnil);
  NEXT;
}
op_condition_case_obsolete: {
  Value hs2 = POP, body = POP;
  TOP = eval_form(cons(Q<"condition-case">, cons(TOP, cons(body, hs2))), Qnil);
  NEXT;
}
op_constant: { PUSH(K[ip->arg]); NEXT; }
op_goto: {
  // (a loop comes back this way: where a C-g pressed while Lisp runs stops it)
  if (insns + ip->arg <= ip && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
  ip = insns + ip->arg;
  DISPATCH;
}
op_gotoifnil: {
  if (nilp(POP)) {
    if (insns + ip->arg <= ip && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    ip = insns + ip->arg;
    DISPATCH;
  }
  NEXT;
}
op_gotoifnonnil: {
  if (!nilp(POP)) {
    if (insns + ip->arg <= ip && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    ip = insns + ip->arg;
    DISPATCH;
  }
  NEXT;
}
op_gotoifnilelsepop: {
  if (nilp(TOP)) {
    if (insns + ip->arg <= ip && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    ip = insns + ip->arg;
    DISPATCH;
  }
  --sp;
  NEXT;
}
op_gotoifnonnilelsepop: {
  if (!nilp(TOP)) {
    if (insns + ip->arg <= ip && quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    ip = insns + ip->arg;
    DISPATCH;
  }
  --sp;
  NEXT;
}
op_return: {
  if (!st.frames.empty()) {
    Value r = TOP;
    InlineFrame fr = st.frames.back();
    st.frames.pop_back();
    --lisp_eval_depth;
    backtrace_pop();
    frame_top = vm_sp = fr.frame_top;
    load_code(fr.code);
    sp = fr.fnp;
    *sp = r;
    ip = insns + fr.ret_pc;
    DISPATCH;
  }
  st.sp = sp;
  return TOP;
}
op_discard: { --sp; NEXT; }
op_dup: { Value v = TOP; PUSH(v); NEXT; }
op_equal: { Value b = POP; TOP = boolv(TOP == b || equal(TOP, b)); NEXT; }
op_assq: { Value l = POP; TOP = assq_value(TOP, l); NEXT; }
op_setcar: { Value v = POP; TOP = consp(TOP) ? (xcons(TOP)->car = v) : op_slow(Q<"setcar">, sp, 2); NEXT; }
op_setcdr: { Value v = POP; TOP = consp(TOP) ? (xcons(TOP)->cdr = v) : op_slow(Q<"setcdr">, sp, 2); NEXT; }
op_car_safe: { TOP = consp(TOP) ? XCAR(TOP) : Qnil; NEXT; }
op_cdr_safe: { TOP = consp(TOP) ? XCDR(TOP) : Qnil; NEXT; }
op_numberp: { TOP = boolv(numberp(TOP)); NEXT; }
op_integerp: { TOP = boolv(integerp(TOP)); NEXT; }
op_listN: {
  int64_t n = ip->arg;
  Value* args = sp - n + 1;
  Value r = Qnil;
  for (int64_t i = n; i-- > 0;) r = cons(args[i], r);
  sp = args;
  *sp = r;
  NEXT;
}
op_concatN: {
  int64_t n = ip->arg;
  Value* args = sp - n + 1;
  Value r = call_subr(subr_concat, args, n);
  sp = args;
  *sp = r;
  NEXT;
}
op_insertN: {
  int64_t n = ip->arg;
  Value* args = sp - n + 1;
  Value r = call_subr(subr_insert, args, n);
  sp = args;
  *sp = r;
  NEXT;
}
op_stack_set: {
  Value* p = sp - int64_t(ip->arg);
  *p = POP;
  NEXT;
}
op_discardN: {
  uint32_t k = ip->arg;
  if (k & 0x80) {
    k &= 0x7F;
    sp[-int64_t(k)] = TOP;
  }
  sp -= k;
  NEXT;
}
op_switch: {
  Value table = POP;
  Value v = POP;
  Value target = funcall_lisp(Q<"gethash">, {v, table, Qunbound});
  if (fixnump(target)) {
    uint32_t t = uint32_t(xfixnum(target));
    const BcProgram& P = *code->bc;
    if (t >= P.byte_to_insn.size() || P.byte_to_insn[t] == UINT32_MAX) bad_bytecode("bad switch target");
    ip = insns + P.byte_to_insn[t];
    DISPATCH;
  }
  NEXT;
}
// The host's operations (compiler/vm_host.hpp): the plain cases here, its
// own function for the others. A host's function may run anything, and
// signal: like a primitive's, its frame is this one's.
#define HOST_SMALL(v) (fixnump(v) && uint64_t(xfixnum(v) + vm_host.whole) <= uint64_t(2 * vm_host.whole))
#define HOST_INT32(v) int64_t(int32_t(uint32_t(uint64_t(xfixnum(v)))))
op_host_true: {
  Value v = TOP;
  if (fixnump(v)) TOP = boolv(v.bits != 0);
  else if (symbolp(v)) TOP = boolv(!(nilp(v) || v == vm_host.no || v == vm_host.null));
  else if (veclikep(v)) TOP = Qt;
  else TOP = boolv(vm_host.truth(v));
  NEXT;
}
op_host_get: { TOP = vm_host.get(TOP, K[ip->arg]); NEXT; }
op_host_put: { Value v = POP; TOP = vm_host.put(TOP, K[ip->arg], v); NEXT; }
op_host_op2: { Value b = POP; TOP = vm_host.op2[ip->arg](TOP, b); NEXT; }
op_host_op1: { TOP = vm_host.op1[ip->arg](TOP); NEXT; }
op_host_op3: { sp -= 2; TOP = vm_host.op3[ip->arg](sp[0], sp[1], sp[2]); NEXT; }
op_host_get_el: { Value b = POP; TOP = vm_host.op2[VmHost::GetEl](TOP, b); NEXT; }
op_host_add: {
  Value b = POP, a = TOP;
  if (HOST_SMALL(a) && HOST_SMALL(b)) [[likely]] {
    int64_t r = xfixnum(a) + xfixnum(b);
    if (uint64_t(r + vm_host.whole) <= uint64_t(2 * vm_host.whole)) [[likely]] { TOP = make_fixnum(r); NEXT; }
  }
  TOP = vm_host.op2[VmHost::Add](a, b);
  NEXT;
}
op_host_sub: {
  Value b = POP, a = TOP;
  if (HOST_SMALL(a) && HOST_SMALL(b)) [[likely]] {
    int64_t r = xfixnum(a) - xfixnum(b);
    if (uint64_t(r + vm_host.whole) <= uint64_t(2 * vm_host.whole)) [[likely]] { TOP = make_fixnum(r); NEXT; }
  }
  TOP = vm_host.op2[VmHost::Sub](a, b);
  NEXT;
}
op_host_mul: {
  Value b = POP, a = TOP;
  int64_t r;
  // (nothing times less than nothing is the host's: its zero has a sign)
  if (HOST_SMALL(a) && HOST_SMALL(b) && !((xfixnum(a) == 0 && xfixnum(b) < 0) || (xfixnum(b) == 0 && xfixnum(a) < 0)) &&
      !__builtin_mul_overflow(xfixnum(a), xfixnum(b), &r) && uint64_t(r + vm_host.whole) <= uint64_t(2 * vm_host.whole)) [[likely]]
    TOP = make_fixnum(r);
  else TOP = vm_host.op2[VmHost::Mul](a, b);
  NEXT;
}
#define HOST_COMPARE(NAME, OP, WHICH)                                                   \
  NAME: {                                                                               \
    Value b = POP, a = TOP;                                                             \
    TOP = fixnump(a) && fixnump(b) ? boolv(xfixnum(a) OP xfixnum(b)) : vm_host.op2[WHICH](a, b); \
    NEXT;                                                                               \
  }
HOST_COMPARE(op_host_lt, <, VmHost::Lt)
HOST_COMPARE(op_host_gt, >, VmHost::Gt)
HOST_COMPARE(op_host_le, <=, VmHost::Le)
HOST_COMPARE(op_host_ge, >=, VmHost::Ge)
#undef HOST_COMPARE
#define HOST_BITS(NAME, OP, WHICH)                                                      \
  NAME: {                                                                               \
    Value b = POP, a = TOP;                                                             \
    TOP = fixnump(a) && fixnump(b) ? make_fixnum(HOST_INT32(a) OP HOST_INT32(b)) : vm_host.op2[WHICH](a, b); \
    NEXT;                                                                               \
  }
HOST_BITS(op_host_and, &, VmHost::And)
HOST_BITS(op_host_or, |, VmHost::Or)
HOST_BITS(op_host_xor, ^, VmHost::Xor)
#undef HOST_BITS
// (the same thing is the same, but a number that is none; two small integers or two things that are no text and no number are not)
op_host_same: {
  Value b = POP, a = TOP;
  if (a == b && !floatp(a)) TOP = Qt;
  else if ((fixnump(a) && fixnump(b)) || symbolp(a) || symbolp(b) || (veclikep(a) && veclikep(b))) TOP = Qnil;
  else TOP = vm_host.op2[VmHost::Same](a, b);
  NEXT;
}
op_host_equal: {
  Value b = POP, a = TOP;
  if (a == b && !floatp(a)) TOP = Qt;
  else if (fixnump(a) && fixnump(b)) TOP = Qnil;
  else TOP = vm_host.op2[VmHost::Equal](a, b);
  NEXT;
}
op_host_inc: {
  Value a = TOP;
  TOP = HOST_SMALL(a) && xfixnum(a) < vm_host.whole ? make_fixnum(xfixnum(a) + 1) : vm_host.op1[VmHost::Inc](a);
  NEXT;
}
op_host_dec: {
  Value a = TOP;
  TOP = HOST_SMALL(a) && xfixnum(a) > -vm_host.whole ? make_fixnum(xfixnum(a) - 1) : vm_host.op1[VmHost::Dec](a);
  NEXT;
}
#undef HOST_SMALL
#undef HOST_INT32
#if ELISPP_JIT
// Machine code from here on (jit.inc), until it meets what it leaves to this loop.
op_jit: {
  BcProgram& P = *code->bc;
  if (!symbols_with_pos_enabled_flag) [[likely]] {
    jit::Ret r = jit::enter(P.native[size_t(ip - insns)], sp, K);
    sp = r.sp;
    ip = insns + (r.pc & jit::PC);
    if (r.pc & (jit::QUIT | jit::GUARD | jit::THROWN)) [[unlikely]] {
      if (r.pc & jit::THROWN) std::rethrow_exception(std::exchange(jit::pending, nullptr));   // (a primitive's, from call_primitive)
      if (r.pc & jit::QUIT) maybe_quit();
      else if (++P.misses >= (P.jit_generic ? jit::MISSES : jit::REGEN)) {
        // (floats all along, say: once more with them in mind; then, if it still keeps leaving, the interpreter's)
        unjit(P);
        if (!P.jit_generic) {
          P.jit_generic = true;
          P.misses = 0;
          jit::compile(P, K);
        }
      }
    }
  }
  goto* plain_label(*ip);
}
op_warm: {
  BcProgram& P = *code->bc;
  if (++P.heat >= jit::hot) [[unlikely]] {
    for (Insn& in : P.insns) if (in.label == &&op_warm) in.label = plain_label(in);
    jit::compile(P, K);
    DISPATCH;
  }
  goto* plain_label(*ip);
}
#endif
op_bad:
  error("Invalid byte opcode: op=%d, ptr=%td", int(ip->op), ip - insns);

#undef TOP
#undef PUSH
#undef POP
#undef NEXT
#undef DISPATCH
}

Value NBytecode::run(Node* n_, Frame* f) {
  Code* code = static_cast<NBytecode*>(n_)->code;
  VmState st;
  st.code = code;
  st.pc = 0;
  // Lexical bytecode sees its arguments on the stack; dynamic bytecode's
  // arguments were specbound by invoke_code and the stack starts empty.
  st.sp = f->slots + code->nparams - 1;
  st.frame_top = vm_sp;
  JumpPoint jp;   // (after ST: the runs live when it is set include this one)
  st.jp = &jp;
  // Index of the handler in ST that catches the exception, or -1.
  auto find_throw = [&](LispThrow& t) {
    size_t i = st.hs.size();
    while (i-- > 0)
      if (st.hs[i].is_catch && st.hs[i].tag == t.tag) break;
    return i;
  };
  auto find_signal = [&](LispSignal& e) {
    Value conditions = get(e.sym, Qerror_conditions);
    size_t i = st.hs.size();
    while (i-- > 0)
      if (!st.hs[i].is_catch && st.hs[i].ghand == e.target && error_matches(conditions, st.hs[i].tag)) break;
    return i;
  };
  // A signal or throw that jumped to one of this run's handlers (runtime.hpp)
  // lands here, each time: JUMPED is what this setjmp said last.
  bool jumped = EL_SETJMP(jp) != 0;
  for (;;) {
    size_t i;
    Value v = Qnil;
    if (jumped) [[unlikely]] {
      jumped = false;
      i = st.hs.size();
      while (i-- > 0)
        if (st.hs[i].ghand == jump_target) break;
      if (i == size_t(-1)) [[unlikely]] {   // (cannot be: the handler jumped to is one this run pushed)
        fprintf(stderr, "elispp: a jump to a handler its run does not have\n");
        abort();
      }
      v = st.hs[i].is_catch ? jump_b : nilp(jump_obj) ? cons(jump_a, jump_b) : jump_obj;
      jump_a = jump_b = jump_obj = Qnil;
    } else {
      try {
        return exec(st);
      } catch (LispThrow& t) {
        if ((i = find_throw(t)) == size_t(-1)) { unwind_inline(st, 0); throw; }
        v = t.value;
      } catch (LispSignal& e) {
        if ((i = find_signal(e)) == size_t(-1)) { unwind_inline(st, 0); throw; }
        v = e.err();
      }
    }
    // Resume outside the catch clauses: unwind forms run by resume_at may
    // themselves signal or throw to a handler of this frame.
    for (;;) {
      GcRoot kv(v);
      try {
        resume_at(st, i, v);
        break;
      } catch (LispThrow& t) {
        if ((i = find_throw(t)) == size_t(-1)) { unwind_inline(st, 0); throw; }
        v = t.value;
      } catch (LispSignal& e) {
        if ((i = find_signal(e)) == size_t(-1)) { unwind_inline(st, 0); throw; }
        v = e.err();
      }
    }
  }
}

// ------------------------------------------------------------ closures
static void parse_dynamic_arglist(Code* code, Value arglist) {
  int state = 0;
  for (Value l = arglist; consp(l); l = XCDR(l)) {
    Value a = XCAR(l);
    if (a == Qand_optional) { if (state != 0) xsignal1(Qinvalid_function, arglist); state = 1; continue; }
    if (a == Qand_rest) { if (state == 2) xsignal1(Qinvalid_function, arglist); state = 2; continue; }
    if (state == 0) ++code->nreq;
    else if (state == 1) ++code->nopt;
    else {
      if (code->rest) xsignal1(Qinvalid_function, arglist);
      code->rest = true;
    }
    code->param_syms.push_back(a);
  }
  if (state == 2 && !code->rest) xsignal1(Qinvalid_function, arglist);
  code->nparams = int32_t(code->param_syms.size());
  code->param_mode.assign(size_t(code->nparams), PMode::Special);
}

static Code* new_bc_code(Value args, std::shared_ptr<BcProgram> prog, Value consts, int64_t depth) {
  Code* code = new Code;
  code->bc = std::move(prog);
  code->bc_consts = consts;
  if (fixnump(args)) {
    int64_t t = xfixnum(args);
    code->nreq = int32_t(t & 127);
    code->rest = (t & 128) != 0;
    code->nopt = int32_t(((t >> 8) & 127) - code->nreq);
    code->nparams = code->nreq + code->nopt + (code->rest ? 1 : 0);
    code->param_mode.assign(size_t(code->nparams), PMode::Raw);
    code->param_syms.assign(size_t(code->nparams), Qnil);
    code->lexical = true;
  } else {
    parse_dynamic_arglist(code, args);
    code->lexical = false;
  }
  code->nslots = int32_t(code->nparams + depth + 1);
  code->simple = code->lexical && !code->rest && code->nopt == 0;
  auto* node = new NBytecode;
  node->ev = NBytecode::run;
  node->code = code;
  code->owned_node.reset(node);
  code->body = node;
  return code;
}

Code* compile_bytecode(Value fn) {
  Closure* c = xclosure(fn);
  Value* s = c->slots();
  if (c->size < 4 || !stringp(s[CLOSURE_CODE]) || !vectorp(s[CLOSURE_CONSTANTS]) || !fixnump(s[CLOSURE_STACK_DEPTH]))
    xsignal1(Qinvalid_function, fn);
  Code* code = new_bc_code(s[CLOSURE_ARGLIST], decode(s[CLOSURE_CODE]), s[CLOSURE_CONSTANTS],
                           xfixnum(s[CLOSURE_STACK_DEPTH]));
  Value cv = make_native(PVec::Other, code);
  c->code = cv;
  return code;
}

// ------------------------------------------------------------ lazy docstrings
// .elc files store docstrings as (FILE . POSITION) references into the file.
Value get_doc_string(Value filepos);   // io/doc.cpp
Value read_lazy_docstring(Value file, int64_t pos) { return get_doc_string(cons(file, make_fixnum(pos))); }

EL_INIT_PRIO(init_bytecode, 950) {
  init_prim_table();
  DEFUN("byte-code", (Str code, Value consts, Int64 depth) -> Value {
    Value fn = make_closure(4, 0);
    Value* s = xclosure(fn)->slots();
    s[0] = make_fixnum(0);
    s[1] = code;
    s[2] = as<Vector>(consts);
    s[3] = depth;
    GcRoot keep(fn);
    return funcall(fn, nullptr, 0);
  });
  DEFUN("make-closure", (Value proto, Rest vals) -> Value {
    if (!closurep(proto) || !stringp(xclosure(proto)->slots()[CLOSURE_CODE]))
      wrong_type(Q<"byte-code-function-p">, proto);
    Closure* p = xclosure(proto);
    Value c = make_closure(int64_t(p->size), 0);
    GcRoot keep(c);
    Value* s = xclosure(c)->slots();
    for (uint64_t i = 0; i < p->size; ++i) s[i] = p->slots()[i];
    Value consts = s[CLOSURE_CONSTANTS];
    Vector* cv = xvector(consts);
    if (uint64_t(vals.n) > cv->size) error("Closure vars do not fit in constvec");
    Value nc = make_vector(int64_t(cv->size), Qnil);
    for (uint64_t i = 0; i < cv->size; ++i)
      xvector(nc)->items()[i] = int64_t(i) < vals.n ? vals[int64_t(i)] : cv->items()[i];
    s[CLOSURE_CONSTANTS] = nc;
    // Share the decoded program with the prototype: no re-decoding per closure.
    Code* pc = nilp(p->code) ? compile_bytecode(proto) : xcode(p->code);
    // (machine code made when fewer of its constants were a closure's own has those built in)
    if (uint64_t(vals.n) > pc->bc->nclosed) {
      pc->bc->nclosed = uint32_t(vals.n);
      unjit(*pc->bc);
    }
    Code* code = new_bc_code(s[CLOSURE_ARGLIST], pc->bc, nc, xfixnum(s[CLOSURE_STACK_DEPTH]));
    xclosure(c)->code = make_native(PVec::Other, code);
    return c;
  });
  // A and B, byte-code functions with as many slots, trade what they are and
  // stay the objects they were: what a function compiled on its first call
  // needs. One that is running may be traded; it goes on as it was, as long as
  // the caller keeps the other alive until it returns.
  DEFUN("internal-swap-closures", (Value a, Value b) -> Value {
    for (const Value v : {a, b})
      if (!closurep(v) || !stringp(xclosure(v)->slots()[CLOSURE_CODE])) wrong_type(Q<"byte-code-function-p">, v);
    Closure *p = xclosure(a), *q = xclosure(b);
    if (p->size != q->size || p->ncaps() != 0 || q->ncaps() != 0) error("Closures of different shapes");
    for (uint64_t i = 0; i < p->size; ++i) std::swap(p->slots()[i], q->slots()[i]);
    std::swap(p->code, q->code);
    return Qnil;
  });
  DEFUN("internal-get-closed-var", (Int64 n) -> Value { error("internal-get-closed-var called at runtime"); });
}

}  // namespace el
