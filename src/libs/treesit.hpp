// libs/treesit.hpp — shared state of the treesit.c port (treesit.cpp,
// treesit_query.cpp) and the hooks buffer editing calls.
#pragma once
#include <cstdint>
#include "core/value.hpp"
#include "editor/buffer.hpp"
#include "libs/libobj.hpp"
#if ELISPP_HAVE_TREESIT
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <tree_sitter/api.h>
#endif

namespace el {

using TsLinecol = BufferObj::TsLinecol;

// Buffer edit hooks (insdel.c call sites of treesit_record_change). Each
// takes 1-based char positions; cheap no-ops for buffers without parsers.
// `pre' captures the start/old-end byte and linecol before the text
// changes; `post' records the change with the new end.
struct TsEdit {
  bool active = false;
  int64_t start_byte = 0, old_end_byte = 0;
  int64_t end_gen = -1;   // the text_gen the buffer's end byte was known at, when it was
  TsLinecol start_lc, old_end_lc;
};
TsEdit treesit_pre_change(BufferObj* b, int64_t start, int64_t old_end);
void treesit_post_change(BufferObj* b, const TsEdit& e, int64_t new_end);
// B was changed all over, and its parsers told of it as one change: they start from nothing.
void treesit_outworn(BufferObj* b);
// The text from position FROM on changed: the char<->byte and line anchors
// before it still hold, one after it starts over.
inline void treesit_text_changed(BufferObj* buf, int64_t from = 0) {
  BufferObj* b = buf->base ? buf->base : buf;
  const bool bytes = b->byte_cache_gen == b->text_gen && b->byte_cache_char <= from;
  const bool lines = b->line_cache_gen == b->text_gen && b->line_cache_pos <= from;
  ++b->text_gen;
  if (bytes) b->byte_cache_gen = b->text_gen;
  if (lines) b->line_cache_gen = b->text_gen;
}
// The line (from 1, of the whole buffer) POS is on: counted from the last
// place asked about, so asking at every key costs nothing in a big file.
int64_t buf_line_at(BufferObj* b, int64_t pos);

// Emacs-internal byte positions (1-based) of a buffer.
int64_t buf_charpos_to_bytepos(BufferObj* b, int64_t charpos);
int64_t buf_bytepos_to_charpos(BufferObj* b, int64_t bytepos);

// What tree-sitter hands over to be freed (treesit_pool.cpp: not malloc's).
void treesit_free(void* p);
// What is made next lies in memory of its own, not in the holes of what is
// there: for a copy of what is freed after.
void treesit_pool_apart();

#if ELISPP_HAVE_TREESIT
// A parse on a thread of its own, over a copy of the text (or the buffer's
// own, till that is edited: GapText::shared): Lisp goes on meanwhile, and what it edits is replayed on the tree when it is taken.
struct TsBackground {
  std::shared_ptr<const std::string> text;
  TSParser* parser = nullptr;
  TSTree* base = nullptr;   // the tree so far (a copy): only what changed is parsed
  TSTree* tree = nullptr;
  TSRange* changed = nullptr;   // what differs from `base'
  uint32_t n_changed = 0;
  int64_t depth = 0, width = 0;   // of a first tree: how deep, and the most children of one node
  std::vector<TSInputEdit> edits;
  bool had_base = false;        // it parsed what changed in a tree; else a text from nothing
  double ms = 0;                // how long the parse took
  std::atomic<bool> done{false}, cancel{false};
  std::thread thread;
  ~TsBackground() {
    cancel = true;
    if (thread.joinable()) thread.join();
    treesit_free(changed);
    if (base) ts_tree_delete(base);
    if (tree) ts_tree_delete(tree);
    if (parser) ts_parser_delete(parser);
  }
};
// What changed in a text since a copy of it was made, as one range:
// [beg, old_end) of the copy is [beg, new_end) now.
struct TsDirty {
  int64_t beg = 0, old_end = 0, new_end = 0;
  void add(int64_t s, int64_t oe, int64_t ne) {
    if (beg == old_end && beg == new_end) { beg = s; old_end = oe; new_end = ne; return; }
    if (oe > new_end) { old_end += oe - new_end; new_end = oe; }
    new_end += ne - oe;
    beg = std::min(beg, s);
  }
};
struct TsParserObj final : LibObj {
  Value language_symbol = Qnil, after_change_functions = Qnil, tag = Qnil, last_set_ranges = Qnil,
        embed_level = Qnil, buffer = Qnil;
  TSParser* parser = nullptr;
  TSTree* tree = nullptr;
  TSInput input{};
  bool need_reparse = true, deleted = false, need_to_gc_buffer = false, within_reparse = false;
  int64_t visible_beg = 1, visible_end = 1, timestamp = 0;
  TsLinecol visi_beg_linecol, visi_end_linecol;
  std::unique_ptr<TsBackground> background;
  std::shared_ptr<const std::string> copy;   // the text the last background parse read, `dirty' since
  int64_t copy_beg = 0;
  int64_t head = 0;   // `tree' is only of the text's first so many bytes, while all of it is parsed
  TsDirty dirty;
  // Changes made since `tree' was parsed. A tree changed in very many places is
  // no help to the next parse: over one of a file whose ten thousand lines were
  // turned round it took a minute, and 50 ms with none. Past the limit the
  // changes aren't told to the tree any more, and the parse starts from nothing.
  int64_t edits = 0;
  static constexpr int64_t kMaxEdits = 250;
  bool outworn() const { return edits > kMaxEdits; }
  int64_t depth = 0, width = 0;
  double last_ms = 0;           // how long its last parse took (a slow one is not waited for: treesit-defer-slow-parses)
  ~TsParserObj() override;
  std::string print_desc() const override;
  Value type_symbol() const override { return intern("treesit-parser"); }
  void trace(Tracer& t) override {
    for (Value v : {language_symbol, after_change_functions, tag, last_set_ranges, embed_level, buffer}) t.mark(v);
  }
};
struct TsNodeObj final : LibObj {
  Value parser = Qnil;
  TSNode node{};
  int64_t timestamp = 0;
  std::string print_desc() const override;
  Value type_symbol() const override { return intern("treesit-node"); }
  void trace(Tracer& t) override { t.mark(parser); }
};
std::pair<std::string, std::string> treesit_language_source(const TSLanguage* lang);   // the library LANG was loaded from, and its function there
// ts_query_new, or the same query from the ones made ahead (treesit_ahead.cpp).
TSQuery* treesit_query_new(const TSLanguage* lang, std::string_view source, uint32_t* off, TSQueryError* error);
struct TsQueryObj final : LibObj {
  Value language = Qnil, source = Qnil;
  TSQuery* query = nullptr;
  TSQueryCursor* cursor = nullptr;
  ~TsQueryObj() override {
    if (query) ts_query_delete(query);
    if (cursor) ts_query_cursor_delete(cursor);
  }
  std::string print_desc() const override { return "#<treesit-compiled-query>"; }
  Value type_symbol() const override { return intern("treesit-compiled-query"); }
  void trace(Tracer& t) override { t.mark(language); t.mark(source); }
};

inline TsParserObj* xts_parser(Value v) { return lib_cast<TsParserObj>(v); }
inline TsNodeObj* xts_node(Value v) { return lib_cast<TsNodeObj>(v); }
inline TsQueryObj* xts_query(Value v) { return lib_cast<TsQueryObj>(v); }

void treesit_initialize();
void treesit_check_parser(Value obj);
void treesit_check_node(Value obj);
TsParserObj* check_ts_parser(Value obj);
TsNodeObj* check_ts_node(Value obj);
Value make_treesit_node(Value parser, TSNode node);
Value treesit_ensure_parsed(Value parser);
int64_t treesit_check_position(Value obj, BufferObj* buf);
BufferObj* parser_buffer(TsParserObj* p);
bool treesit_node_uptodate_p(Value node);
bool treesit_node_buffer_live_p(Value node);
bool treesit_cursor_helper(TSTreeCursor* cursor, TSNode node, Value parser);
Value resolve_language_symbol(Value lang);
// treesit_load_language: nullptr with *SIG/*DATA set on failure.
const TSLanguage* treesit_load_language(Value lang, Value* sig, Value* data, const char** filename = nullptr);
constexpr int TREESIT_RECURSION_LIMIT = 1000;
#endif

}  // namespace el
