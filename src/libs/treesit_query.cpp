// libs/treesit_query.cpp — treesit.c, part 2: query patterns and
// compilation, query-capture with #eq?/#match?/#pred? predicates, thing
// predicates (treesit-thing-settings), tree search and navigation
// (search-subtree/-forward, induce-sparse-tree, node-match-p, subtree-stat).
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "libs/treesit.hpp"
#include "prims/defun.hpp"

namespace el {

#if ELISPP_HAVE_TREESIT
namespace {

Value str(std::string_view s) { return make_string_auto(std::string(s)); }
Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }

// treesit_query_string_string: STR as a query string literal.
Value query_string_string(Value s) {
  std::string_view in = xstring(s)->sv();
  std::string out = "\"";
  for (char c : in) {
    switch (c) {
      case '\0': out += "\\0"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '"': case '\\': out.push_back('\\'); out.push_back(c); break;
      default: out.push_back(c);
    }
  }
  out.push_back('"');
  return make_string(out, xstring(s)->multibyte());
}

Value pattern_expand(Value pattern) {
  if (pattern == Q<":anchor">) return str(".");
  if (pattern == Q<":?">) return str("?");
  if (pattern == Q<":*">) return str("*");
  if (pattern == Q<":+">) return str("+");
  if (pattern == Q<":equal"> || pattern == Q<":eq?">) return str("#eq?");
  if (pattern == Q<":match"> || pattern == Q<":match?">) return str("#match?");
  if (pattern == Q<":pred"> || pattern == Q<":pred?">) return str("#pred?");
  if (vectorp(pattern) || consp(pattern)) {
    bool vec = vectorp(pattern);
    Value inner = call(Q<"mapconcat">, {Q<"treesit-pattern-expand">, pattern, str(" ")});
    return call(Q<"concat">, {str(vec ? "[" : "("), inner, str(vec ? "]" : ")")});
  }
  if (stringp(pattern)) return query_string_string(pattern);
  return call(Q<"prin1-to-string">, {pattern, Qnil, Qt});
}

Value query_expand(Value query) { return call(Q<"mapconcat">, {Q<"treesit-pattern-expand">, query, str(" ")}); }

const char* query_error_to_string(TSQueryError e) {
  switch (e) {
    case TSQueryErrorNone: return "None";
    case TSQueryErrorSyntax: return "Syntax error at";
    case TSQueryErrorNodeType: return "Node type error at";
    case TSQueryErrorField: return "Field error at";
    case TSQueryErrorCapture: return "Capture error at";
    case TSQueryErrorStructure: return "Structure error at";
    default: return "Unknown error";
  }
}
Value query_signal_data(uint32_t offset, TSQueryError e, Value source) {
  return list({str(query_error_to_string(e)), make_fixnum(int64_t(offset) + 1), source,
               str("Debug the query with `treesit-query-validate'")});
}

TSQuery* ensure_query_compiled(Value query, Value* sig, Value* data) {
  TsQueryObj* q = xts_query(query);
  if (q->query) return q->query;
  Value source = q->source, language = q->language;
  Value remapped = resolve_language_symbol(language);
  if (!symbolp(remapped)) {
    *sig = Q<"treesit-query-error">;
    *data = list2(str("Invalid language symbol"), remapped);
    return nullptr;
  }
  const TSLanguage* lang = treesit_load_language(remapped, sig, data);
  if (!lang) return nullptr;
  if (consp(source)) source = query_expand(source);
  GcRoot k(source);
  uint32_t off;
  TSQueryError et;
  std::string_view s = xstring(source)->sv();
  TSQuery* tq = ts_query_new(lang, s.data(), uint32_t(s.size()), &off, &et);
  if (!tq) {
    *sig = Q<"treesit-query-error">;
    *data = query_signal_data(off, et, source);
  }
  q->query = tq;
  return tq;
}

void ensure_query_compiled_signal(Value query) {
  Value sig = Qnil, data = Qnil;
  GcRoot k1(sig), k2(data);
  if (!ensure_query_compiled(query, &sig, &data)) xsignal(sig, data);
}

Value pred_with_guard(Value pred, Value node, Value parser) {
  int64_t pre = xts_parser(parser)->timestamp;
  Value res = call(pred, {node});
  if (xts_parser(parser)->timestamp != pre) xsignal(Q<"treesit-buffer-changed">, list1(pred));
  return res;
}

Value resolve_node(Value obj) {
  if (xts_node(obj)) {
    treesit_check_node(obj);
    return obj;
  }
  if (xts_parser(obj)) {
    treesit_check_parser(obj);
    return call(Q<"treesit-parser-root-node">, {obj});
  }
  if (symbolp(obj)) {
    Value parser = call(Q<"treesit-parser-create">, {obj, current_buffer_value(), Qnil, Qnil});
    return call(Q<"treesit-parser-root-node">, {parser});
  }
  wrong_type(list({Q<"or">, Q<"treesit-node-p">, Q<"treesit-parser-p">, Q<"symbolp">}), obj);
}

// ------------------------------------------------------------ predicates
Value predicates_for_pattern(TSQuery* query, uint32_t pattern_index) {
  uint32_t len;
  const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, pattern_index, &len);
  Value result = Qnil, predicate = Qnil;
  GcRoot k1(result), k2(predicate);
  for (uint32_t i = 0; i < len; ++i) {
    TSQueryPredicateStep step = steps[i];
    uint32_t n;
    switch (step.type) {
      case TSQueryPredicateStepTypeCapture: {
        const char* s = ts_query_capture_name_for_id(query, step.value_id, &n);
        predicate = cons(intern(std::string_view(s, n)), predicate);
        break;
      }
      case TSQueryPredicateStepTypeString: {
        const char* s = ts_query_string_value_for_id(query, step.value_id, &n);
        predicate = cons(make_string_auto(std::string(s, n)), predicate);
        break;
      }
      case TSQueryPredicateStepTypeDone:
        result = cons(call(Q<"nreverse">, {predicate}), result);
        predicate = Qnil;
        break;
    }
  }
  return call(Q<"nreverse">, {result});
}

struct CaptureRange { Value start, end; };

bool capture_name_to_node(Value name, CaptureRange caps, Value* node, Value* signal_data) {
  *node = Qnil;
  for (Value t = caps.start; t != caps.end && consp(t); t = XCDR(t))
    if (XCAR(XCAR(t)) == name) {
      *node = XCDR(XCAR(t));
      break;
    }
  if (nilp(*node)) {
    *signal_data = list({str("Cannot find captured node"), name,
                         str("A predicate can only refer to captured nodes in the same pattern")});
    return false;
  }
  return true;
}

bool capture_name_to_text(Value name, CaptureRange caps, Value* text, Value* signal_data) {
  Value node = Qnil;
  if (!capture_name_to_node(name, caps, &node, signal_data)) return false;
  GcRoot k(node);
  Value old = current_buffer_value();
  call(Q<"set-buffer">, {parser_buffer(xts_parser(xts_node(node)->parser))->self});
  *text = call(Q<"buffer-substring">, {call(Q<"treesit-node-start">, {node}), call(Q<"treesit-node-end">, {node})});
  call(Q<"set-buffer">, {old});
  return true;
}

int64_t list_len(Value l) { return xfixnum(call(Q<"length">, {l})); }

bool predicate_equal(Value args, CaptureRange caps, Value* signal_data) {
  if (list_len(args) != 2) {
    *signal_data = list2(str("Predicate `equal' requires two arguments but got"), call(Q<"length">, {args}));
    return false;
  }
  Value t1 = XCAR(args), t2 = XCAR(XCDR(args));
  GcRoot k1(t1), k2(t2);
  if (symbolp(t1) && !capture_name_to_text(XCAR(args), caps, &t1, signal_data)) return false;
  if (symbolp(XCAR(XCDR(args))) && !capture_name_to_text(XCAR(XCDR(args)), caps, &t2, signal_data)) return false;
  return !nilp(call(Q<"string-equal">, {t1, t2}));
}

bool predicate_match(Value args, CaptureRange caps, Value* signal_data) {
  if (list_len(args) != 2) {
    *signal_data = list2(str("Predicate `match?' requires two arguments but got"), call(Q<"length">, {args}));
    return false;
  }
  Value a1 = XCAR(args), a2 = XCAR(XCDR(args));
  Value regexp = symbolp(a2) ? a1 : a2, capture = symbolp(a2) ? a2 : a1;
  if (!stringp(regexp) || !symbolp(capture)) {
    *signal_data = list2(str("Predicate `match?' takes a regexp and a node capture (order doesn't matter), but got"),
                         call(Q<"length">, {args}));
    return false;
  }
  Value node = Qnil;
  if (!capture_name_to_node(capture, caps, &node, signal_data)) return false;
  GcRoot k(node);
  // search_buffer restricted to the node's text (the current buffer is the
  // parser's buffer here), case-sensitive, point unchanged.
  BufferObj* b = current_buffer();
  int64_t s = xfixnum(call(Q<"treesit-node-start">, {node})), e = xfixnum(call(Q<"treesit-node-end">, {node}));
  int64_t obegv = b->begv, ozv = b->zv, opt = b->pt;
  size_t depth = specpdl.size();
  specbind(Q<"case-fold-search">, Qnil);
  Value md = call(Q<"match-data">, {});
  GcRoot kmd(md);
  b->begv = s;
  b->zv = e;
  b->pt = s;
  Value val;
  try {
    val = call(Q<"re-search-forward">, {regexp, make_fixnum(e), Qt});
  } catch (...) {
    b->begv = obegv; b->zv = ozv; b->pt = opt;
    unbind_to(depth);
    throw;
  }
  b->begv = obegv;
  b->zv = ozv;
  b->pt = opt;
  // (its markers are let go here: left to the collector, a query over a hundred
  // thousand comments left two hundred thousand for every later change to move)
  call(Q<"set-match-data">, {md, Qt});
  unbind_to(depth);
  return !nilp(val);
}

bool predicate_pred(Value args, CaptureRange caps, Value* signal_data, Value parser) {
  if (list_len(args) < 2) {
    *signal_data = list2(str("Predicate `pred' requires at least two arguments, but only got"),
                         call(Q<"length">, {args}));
    return false;
  }
  Value fn = call(Q<"intern">, {XCAR(args), Qnil});
  Value nodes = Qnil;
  GcRoot k(nodes);
  for (Value t = XCDR(args); consp(t); t = XCDR(t)) {
    Value node = Qnil;
    if (!capture_name_to_node(XCAR(t), caps, &node, signal_data)) return false;
    nodes = cons(node, nodes);
  }
  nodes = call(Q<"nreverse">, {nodes});
  int64_t ts = xts_parser(parser)->timestamp;
  Value val = call(Q<"apply">, {fn, nodes});
  if (xts_parser(parser)->timestamp != ts) {
    *signal_data = list1(fn);
    return false;
  }
  return !nilp(val);
}

bool eval_predicates(CaptureRange caps, Value predicates, Value* signal_data, Value parser) {
  bool pass = true;
  for (Value t = predicates; pass && consp(t); t = XCDR(t)) {
    Value predicate = XCAR(t), fn = XCAR(predicate), args = XCDR(predicate);
    std::string_view f = xstring(fn)->sv();
    if (f == "eq?") pass &= predicate_equal(args, caps, signal_data);
    else if (f == "match?") pass &= predicate_match(args, caps, signal_data);
    else if (f == "pred?") pass &= predicate_pred(args, caps, signal_data, parser);
    else {
      *signal_data = list({str("Invalid predicate"), fn,
                           str("Currently Emacs only supports `equal', `match', and `pred' predicates")});
      pass = false;
    }
  }
  return pass;
}

void remove_capture_name(Value start, Value end) {
  for (Value t = start; consp(t); t = XCDR(t)) {
    Value cell = XCAR(t);
    if (!consp(cell)) wrong_type(Qconsp, cell);
    xcons(t)->car = XCDR(cell);
    if (XCDR(t) == end) return;
  }
}

Value query_capture(Value node, Value query, Value beg, Value end, Value node_only, Value grouped) {
  if (!(xts_query(query) || consp(query) || stringp(query))) wrong_type(Q<"treesit-query-p">, query);
  Value lisp_node = resolve_node(node);
  GcRoot kn(lisp_node);
  treesit_check_node(lisp_node);
  TSNode tnode = xts_node(lisp_node)->node;
  Value lisp_parser = xts_node(lisp_node)->parser;
  TsParserObj* p = xts_parser(lisp_parser);
  const TSLanguage* lang = ts_parser_language(p->parser);
  BufferObj* buf = parser_buffer(p);
  int64_t fb = 0, fe = 0;
  if (!nilp(beg)) fb = treesit_check_position(beg, buf);
  if (!nilp(end)) fe = treesit_check_position(end, buf);
  TSQuery* tq;
  TSQueryCursor* cursor;
  bool need_free = false;
  if (TsQueryObj* q = xts_query(query)) {
    Value sig = Qnil, data = Qnil;
    GcRoot k1(sig), k2(data);
    tq = ensure_query_compiled(query, &sig, &data);
    if (!tq) xsignal(sig, data);
    if (!q->cursor) q->cursor = ts_query_cursor_new();
    cursor = q->cursor;
  } else {
    Value src = consp(query) ? query_expand(query) : query;
    GcRoot k(src);
    uint32_t off;
    TSQueryError et;
    std::string_view s = xstring(src)->sv();
    tq = ts_query_new(lang, s.data(), uint32_t(s.size()), &off, &et);
    if (!tq) xsignal(Q<"treesit-query-error">, query_signal_data(off, et, src));
    cursor = ts_query_cursor_new();
    need_free = true;
  }
  struct Cleanup {
    TSQuery* q; TSQueryCursor* c; bool on;
    ~Cleanup() { if (on) { ts_query_delete(q); ts_query_cursor_delete(c); } }
  } cleanup{tq, cursor, need_free};
  if (!nilp(beg) && !nilp(end)) {
    int64_t bb = buf_charpos_to_bytepos(buf, fb), eb = buf_charpos_to_bytepos(buf, fe);
    if (bb == p->visible_beg && eb == p->visible_beg) return Qnil;
    ts_query_cursor_set_byte_range(cursor, uint32_t(bb - p->visible_beg), uint32_t(eb - p->visible_beg));
  } else {
    ts_query_cursor_set_byte_range(cursor, 0, UINT32_MAX);
  }
  ts_query_cursor_exec(cursor, tq, tnode);
  uint32_t patterns = ts_query_pattern_count(tq);
  Value result = Qnil, prev_result = Qnil;
  Value table = make_vector(patterns, Qt);
  Value psig = Qnil;
  GcRoot k1(result), k2(prev_result), k3(table), k4(psig);
  Value old_buf = current_buffer_value();
  GcRoot k5(old_buf);
  call(Q<"set-buffer">, {buf->self});
  struct Restore { Value b; ~Restore() { if (native_of<BufferObj>(b)->live) funcall_lisp(Q<"set-buffer">, {b}); } } restore{old_buf};
  TSQueryMatch match;
  while (ts_query_cursor_next_match(cursor, &match)) {
    prev_result = result;
    Value group = Qnil;
    GcRoot kg(group);
    for (uint16_t i = 0; i < match.capture_count; ++i) {
      TSQueryCapture capture = match.captures[i];
      Value cn = make_treesit_node(lisp_parser, capture.node);
      uint32_t n;
      const char* name = ts_query_capture_name_for_id(tq, capture.index, &n);
      Value cap = cons(intern(std::string_view(name, n)), cn);
      if (nilp(grouped)) result = cons(cap, result);
      else group = cons(cap, group);
    }
    Value predicates = xvector(table)->items()[match.pattern_index];
    if (predicates == Qt) {
      predicates = predicates_for_pattern(tq, match.pattern_index);
      xvector(table)->items()[match.pattern_index] = predicates;
    }
    CaptureRange range{result, prev_result};
    if (!nilp(grouped)) range = {group, Qnil};
    bool ok = eval_predicates(range, predicates, &psig, lisp_parser);
    if (!nilp(psig)) break;
    if (nilp(grouped)) {
      if (!ok) result = prev_result;
      else if (!nilp(node_only)) remove_capture_name(result, prev_result);
    }
    if (ok && !nilp(grouped)) {
      group = call(Q<"nreverse">, {group});
      if (!nilp(node_only)) remove_capture_name(group, Qnil);
      result = cons(group, result);
    }
  }
  if (!nilp(psig)) xsignal(Q<"treesit-query-error">, psig);
  return call(Q<"nreverse">, {result});
}

// ------------------------------------------------------------ traversal
bool traverse_sibling_helper(TSTreeCursor* cursor, bool forward, bool named) {
  if (forward) {
    if (!named) return ts_tree_cursor_goto_next_sibling(cursor);
    while (ts_tree_cursor_goto_next_sibling(cursor))
      if (ts_node_is_named(ts_tree_cursor_current_node(cursor))) return true;
    return false;
  }
  if (!named) return ts_tree_cursor_goto_previous_sibling(cursor);
  while (ts_tree_cursor_goto_previous_sibling(cursor))
    if (ts_node_is_named(ts_tree_cursor_current_node(cursor))) return true;
  return false;
}

bool traverse_child_helper(TSTreeCursor* cursor, bool forward, bool named) {
  if (forward) {
    if (!named) return ts_tree_cursor_goto_first_child(cursor);
    if (!ts_tree_cursor_goto_first_child(cursor)) return false;
    if (ts_node_is_named(ts_tree_cursor_current_node(cursor))) return true;
    if (traverse_sibling_helper(cursor, true, true)) return true;
    ts_tree_cursor_goto_parent(cursor);
    return false;
  }
  if (!ts_tree_cursor_goto_first_child(cursor)) return false;
  while (ts_tree_cursor_goto_next_sibling(cursor)) {}
  if (!named || ts_node_is_named(ts_tree_cursor_current_node(cursor))) return true;
  if (traverse_sibling_helper(cursor, false, true)) return true;
  ts_tree_cursor_goto_parent(cursor);
  return false;
}

Value assq_no_signal(Value key, Value alist) {
  for (; consp(alist); alist = XCDR(alist))
    if (consp(XCAR(alist)) && XCAR(XCAR(alist)) == key) return XCAR(alist);
  return Qnil;
}

Value get_thing_predicate(Value thing, Value language) {
  Value c = assq_no_signal(language, find_symbol_value(Q<"treesit-thing-settings">));
  if (nilp(c)) return Qnil;
  Value entry = assq_no_signal(thing, XCDR(c));
  if (nilp(entry)) return Qnil;
  Value cdr = XCDR(entry);
  return consp(cdr) ? XCAR(cdr) : Qnil;
}

bool functionp(Value v) { return !nilp(call(Q<"functionp">, {v})); }
bool thing_symbol_p(Value v) { return symbolp(v) && !nilp(call(Q<"get">, {v, Q<"treesit-thing-symbol">})); }

bool validate_predicate(Value pred, Value language, Value* signal_data, int64_t level) {
  if (level > 99) {
    *signal_data = list2(Q<"treesit-invalid-predicate">, str("Predicate recursion level exceeded: it must not exceed 100 levels"));
    return false;
  }
  if (stringp(pred)) return true;
  if (functionp(pred) && !thing_symbol_p(pred)) return true;
  if (symbolp(pred)) {
    if (pred == Q<"named"> || pred == Q<"anonymous">) return true;
    Value def = get_thing_predicate(pred, language);
    if (nilp(def)) {
      *signal_data = list({Q<"treesit-predicate-not-found">,
                           str("Cannot find the definition of the predicate in `treesit-thing-settings'"), pred});
      return false;
    }
    return validate_predicate(def, language, signal_data, level + 1);
  }
  if (consp(pred)) {
    Value car = XCAR(pred), cdr = XCDR(pred);
    if (car == Q<"not">) {
      if (!consp(cdr)) {
        *signal_data = list({Q<"treesit-invalid-predicate">, str("Invalid `not' predicate"), pred});
        return false;
      }
      if (list_len(cdr) != 1) {
        *signal_data = list({Q<"treesit-invalid-predicate">, str("`not' can only have one argument"), pred});
        return false;
      }
      return validate_predicate(XCAR(cdr), language, signal_data, level + 1);
    }
    if (car == Q<"or"> || car == Q<"and">) {
      if (!consp(cdr)) {
        *signal_data = list({Q<"treesit-invalid-predicate">, str("`or' or `and' must have a list of patterns as arguments "),
                             pred});
        return false;
      }
      for (; consp(cdr); cdr = XCDR(cdr))
        if (!validate_predicate(XCAR(cdr), language, signal_data, level + 1)) return false;
      return true;
    }
    if (stringp(car) && functionp(cdr)) return true;
  }
  *signal_data = list({Q<"treesit-invalid-predicate">,
                       str("Invalid predicate, see `treesit-thing-settings' for valid forms of predicate"), pred});
  return false;
}

// fast_c_string_match: REGEXP against the node type, case-sensitive.
bool type_matches(Value regexp, const char* type) {
  size_t depth = specpdl.size();
  specbind(Q<"case-fold-search">, Qnil);
  Value r = call(Q<"string-match-p">, {regexp, make_string_auto(type)});
  unbind_to(depth);
  return !nilp(r);
}

bool match_predicate(TSTreeCursor* cursor, Value pred, Value parser, bool named) {
  TSNode node = ts_tree_cursor_current_node(cursor);
  if (named && !ts_node_is_named(node)) return false;
  if (stringp(pred)) {
    const char* type = ts_node_type(node);
    return type && type_matches(pred, type);
  }
  if (functionp(pred) && !thing_symbol_p(pred)) {
    Value ln = make_treesit_node(parser, node);
    GcRoot k(ln);
    return !nilp(pred_with_guard(pred, ln, parser));
  }
  if (pred == Q<"named">) return ts_node_is_named(node);
  if (pred == Q<"anonymous">) return !ts_node_is_named(node);
  if (symbolp(pred))
    return match_predicate(cursor, get_thing_predicate(pred, xts_parser(parser)->language_symbol), parser, named);
  if (consp(pred)) {
    Value car = XCAR(pred), cdr = XCDR(pred);
    if (car == Q<"not">) return !match_predicate(cursor, XCAR(cdr), parser, named);
    if (car == Q<"or">) {
      for (; consp(cdr); cdr = XCDR(cdr))
        if (match_predicate(cursor, XCAR(cdr), parser, named)) return true;
      return false;
    }
    if (car == Q<"and">) {
      for (; consp(cdr); cdr = XCDR(cdr))
        if (!match_predicate(cursor, XCAR(cdr), parser, named)) return false;
      return true;
    }
    if (stringp(car) && functionp(cdr)) {
      const char* type = ts_node_type(node);
      if (!type || !type_matches(car, type)) return false;
      Value ln = make_treesit_node(parser, node);
      GcRoot k(ln);
      return !nilp(call(cdr, {ln}));
    }
  }
  return false;
}

bool search_dfs(TSTreeCursor* cursor, Value pred, Value parser, bool forward, bool named, int64_t limit, bool skip_root) {
  if (!skip_root && match_predicate(cursor, pred, parser, named)) return true;
  if (limit == 0) return false;
  if (!traverse_child_helper(cursor, forward, named)) return false;
  do {
    if (search_dfs(cursor, pred, parser, forward, named, limit - 1, false)) return true;
  } while (traverse_sibling_helper(cursor, forward, false));
  ts_tree_cursor_goto_parent(cursor);
  return false;
}

bool search_forward(TSTreeCursor* cursor, Value pred, Value parser, bool forward, bool named) {
  bool initial = true;
  for (;;) {
    if (!initial && match_predicate(cursor, pred, parser, named)) return true;
    initial = false;
    while (!traverse_sibling_helper(cursor, forward, named)) {
      if (!ts_tree_cursor_goto_parent(cursor)) return false;
      if (match_predicate(cursor, pred, parser, named)) return true;
    }
    while (traverse_child_helper(cursor, forward, false)) {}
  }
}

struct CursorGuard {
  TSTreeCursor* c;
  ~CursorGuard() { ts_tree_cursor_delete(c); }
};

// Validate PREDICATE; returns false (caller returns nil) for a missing
// thing definition when MISSING_OK, signals otherwise.
bool validate_or_signal(Value predicate, Value language, bool missing_ok) {
  Value sd = Qnil;
  GcRoot k(sd);
  if (validate_predicate(predicate, language, &sd, 0)) return true;
  Value sym = XCAR(sd), data = XCDR(sd);
  if (missing_ok && sym == Q<"treesit-predicate-not-found">) return false;
  xsignal1(sym, data);
}

void build_sparse_tree(TSTreeCursor* cursor, Value parent, Value pred, Value process_fn, int64_t limit, Value parser) {
  bool match = match_predicate(cursor, pred, parser, false);
  GcRoot k(parent);
  if (match) {
    Value ln = make_treesit_node(parser, ts_tree_cursor_current_node(cursor));
    GcRoot kl(ln);
    if (!nilp(process_fn)) ln = pred_with_guard(process_fn, ln, parser);
    Value self = cons(ln, Qnil);
    call(Q<"setcdr">, {parent, cons(self, XCDR(parent))});
    parent = self;
  }
  if (limit > 0 && ts_tree_cursor_goto_first_child(cursor)) {
    do build_sparse_tree(cursor, parent, pred, process_fn, limit - 1, parser);
    while (ts_tree_cursor_goto_next_sibling(cursor));
    ts_tree_cursor_goto_parent(cursor);
  }
  if (match) call(Q<"setcdr">, {parent, call(Q<"nreverse">, {XCDR(parent)})});
}

}  // namespace

EL_INIT_PRIO(init_treesit_query, 173) {
  DEFUN("treesit-pattern-expand", (Value pattern) -> Value { return pattern_expand(pattern); });
  DEFUN("treesit-query-expand", (Value query) -> Value { return query_expand(query); });
  DEFUN("treesit-query-compile", (Value language, Value query, Opt<Value> eager) -> Value {
    if (!(xts_query(query) || consp(query) || stringp(query))) wrong_type(Q<"treesit-query-p">, query);
    if (!symbolp(language)) wrong_type(Qsymbolp, language);
    if (xts_query(query)) {
      if (!nilp(eager.value_or(Qnil))) ensure_query_compiled_signal(query);
      return query;
    }
    auto* q = new TsQueryObj;
    q->language = language;
    q->source = query;
    Value lq = make_lib(q);
    GcRoot k(lq);
    if (!nilp(eager.value_or(Qnil))) ensure_query_compiled_signal(lq);
    return lq;
  });
  // Not in GNU Emacs: compile QUERIES (strings or sexps) for LANGUAGE at once,
  // each on a core of its own. A mode's font-lock rules are a couple of dozen
  // queries of 5 ms each: one after another that is the pause before a
  // language's first file shows. Returns the compiled queries in order; one
  // that is invalid comes back uncompiled, and signals when it is used.
  DEFUN("treesit-query-compile-many", (Value language, Value queries) -> Value {
    if (!symbolp(language)) wrong_type(Qsymbolp, language);
    Value sig = Qnil, data = Qnil, out = Qnil;
    GcRoot k1(sig), k2(data), k3(out);
    Value remapped = resolve_language_symbol(language);
    const TSLanguage* lang = symbolp(remapped) ? treesit_load_language(remapped, &sig, &data) : nullptr;
    if (!lang) xsignal(Q<"treesit-query-error">, list2(str("Language unavailable"), language));
    std::vector<TsQueryObj*> objs;
    std::vector<std::string> sources;
    for (Value l = queries; consp(l); l = XCDR(l)) {
      Value q = XCAR(l);
      if (!(consp(q) || stringp(q))) wrong_type(Q<"treesit-query-p">, q);
      Value src = consp(q) ? query_expand(q) : q;
      GcRoot ks(src);
      auto* o = new TsQueryObj;
      o->language = language;
      o->source = q;
      out = cons(make_lib(o), out);
      objs.push_back(o);
      sources.emplace_back(xstring(src)->sv());
    }
    std::atomic<size_t> next{0};
    const auto work = [&] {
      for (size_t i; (i = next.fetch_add(1)) < objs.size();) {
        uint32_t off;
        TSQueryError et;
        objs[i]->query = ts_query_new(lang, sources[i].data(), uint32_t(sources[i].size()), &off, &et);
      }
    };
    {
      std::vector<std::jthread> pool;
      const size_t threads = std::min<size_t>({objs.size(), std::max(1u, std::thread::hardware_concurrency()), 8});
      for (size_t t = 1; t < threads; ++t) pool.emplace_back(work);
      work();
    }
    return funcall_lisp(Q<"nreverse">, {out});
  });
  DEFUN("treesit-query-eagerly-compiled-p", (Value query) -> bool {
    TsQueryObj* q = xts_query(query);
    if (!q) wrong_type(Q<"treesit-compiled-query-p">, query);
    return q->query != nullptr;
  });
  DEFUN("treesit-query-language", (Value query) -> Value {
    TsQueryObj* q = xts_query(query);
    if (!q) wrong_type(Q<"treesit-compiled-query-p">, query);
    return q->language;
  });
  DEFUN("treesit-query-source", (Value query) -> Value {
    TsQueryObj* q = xts_query(query);
    if (!q) wrong_type(Q<"treesit-compiled-query-p">, query);
    return q->source;
  });
  DEFUN("treesit-node-parser", (Value node) -> Value { return check_ts_node(node)->parser; });
  DEFUN("treesit-query-capture",
        (Value node, Value query, Opt<Value> beg, Opt<Value> end, Opt<Value> node_only, Opt<Value> grouped) -> Value {
    return query_capture(node, query, beg.value_or(Qnil), end.value_or(Qnil), node_only.value_or(Qnil),
                         grouped.value_or(Qnil));
  });

  DEFUN("treesit-search-subtree",
        (Value node, Value predicate, Opt<Value> backward, Opt<Value> all, Opt<Value> depth) -> Value {
    check_ts_node(node);
    Value bk = backward.value_or(Qnil), al = all.value_or(Qnil), dp = depth.value_or(Qnil);
    if (!symbolp(al)) wrong_type(Qsymbolp, al);
    if (!symbolp(bk)) wrong_type(Qsymbolp, bk);
    int64_t limit = TREESIT_RECURSION_LIMIT;
    if (!nilp(dp)) {
      if (!fixnump(dp)) wrong_type(Qfixnump, dp);
      limit = xfixnum(dp);
    }
    Value parser = xts_node(node)->parser;
    if (!validate_or_signal(predicate, xts_parser(parser)->language_symbol, true)) return Qnil;
    TSTreeCursor cursor;
    if (!treesit_cursor_helper(&cursor, xts_node(node)->node, parser)) return Qnil;
    CursorGuard g{&cursor};
    if (search_dfs(&cursor, predicate, parser, nilp(bk), nilp(al), limit, false))
      return make_treesit_node(parser, ts_tree_cursor_current_node(&cursor));
    return Qnil;
  });
  DEFUN("treesit-search-forward", (Value start, Value predicate, Opt<Value> backward, Opt<Value> all) -> Value {
    check_ts_node(start);
    Value bk = backward.value_or(Qnil), al = all.value_or(Qnil);
    if (!symbolp(al)) wrong_type(Qsymbolp, al);
    if (!symbolp(bk)) wrong_type(Qsymbolp, bk);
    Value parser = xts_node(start)->parser;
    if (!validate_or_signal(predicate, xts_parser(parser)->language_symbol, true)) return Qnil;
    TSTreeCursor cursor;
    if (!treesit_cursor_helper(&cursor, xts_node(start)->node, parser)) return Qnil;
    CursorGuard g{&cursor};
    if (search_forward(&cursor, predicate, parser, nilp(bk), nilp(al)))
      return make_treesit_node(parser, ts_tree_cursor_current_node(&cursor));
    return Qnil;
  });
  DEFUN("treesit-induce-sparse-tree", (Value root, Value predicate, Opt<Value> process_fn, Opt<Value> depth) -> Value {
    check_ts_node(root);
    Value pf = process_fn.value_or(Qnil), dp = depth.value_or(Qnil);
    if (!nilp(pf) && !functionp(pf)) wrong_type(Q<"functionp">, pf);
    int64_t limit = TREESIT_RECURSION_LIMIT;
    if (!nilp(dp)) {
      if (!fixnump(dp)) wrong_type(Qfixnump, dp);
      limit = xfixnum(dp);
    }
    Value parser = xts_node(root)->parser;
    if (!validate_or_signal(predicate, xts_parser(parser)->language_symbol, true)) return Qnil;
    Value parent = cons(Qnil, Qnil);
    GcRoot k(parent);
    TSTreeCursor cursor = ts_tree_cursor_new(xts_node(root)->node);
    {
      CursorGuard g{&cursor};
      build_sparse_tree(&cursor, parent, predicate, pf, limit, parser);
    }
    call(Q<"setcdr">, {parent, call(Q<"nreverse">, {XCDR(parent)})});
    return nilp(XCDR(parent)) ? Qnil : parent;
  });
  DEFUN("treesit-node-match-p", (Value node, Value predicate, Opt<Value> ignore_missing) -> Value {
    if (nilp(node)) return Qnil;
    check_ts_node(node);
    Value parser = xts_node(node)->parser;
    if (!validate_or_signal(predicate, xts_parser(parser)->language_symbol, !nilp(ignore_missing.value_or(Qnil))))
      return Qnil;
    TSTreeCursor cursor = ts_tree_cursor_new(xts_node(node)->node);
    CursorGuard g{&cursor};
    return match_predicate(&cursor, predicate, parser, false) ? Qt : Qnil;
  });
  DEFUN("treesit-subtree-stat", (Value node) -> Value {
    check_ts_node(node);
    TSTreeCursor cursor = ts_tree_cursor_new(xts_node(node)->node);
    int64_t max_depth = 1, max_width = 0, count = 0, depth = 0;
    for (;;) {
      count++;
      while (ts_tree_cursor_goto_first_child(&cursor)) {
        depth++;
        count++;
        int64_t width = 1;
        while (ts_tree_cursor_goto_next_sibling(&cursor)) width++;
        max_width = std::max(max_width, width);
        ts_tree_cursor_goto_parent(&cursor);
        ts_tree_cursor_goto_first_child(&cursor);
      }
      max_depth = std::max(max_depth, depth);
      while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
        if (ts_tree_cursor_goto_parent(&cursor)) {
          depth--;
        } else {
          ts_tree_cursor_delete(&cursor);
          return list({make_fixnum(max_depth), make_fixnum(max_width), make_fixnum(count)});
        }
      }
    }
  });
}
#endif

}  // namespace el
