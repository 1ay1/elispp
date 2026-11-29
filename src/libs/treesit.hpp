// libs/treesit.hpp — shared state of the treesit.c port (treesit.cpp,
// treesit_query.cpp) and the hooks buffer editing calls.
#pragma once
#include <cstdint>
#include "core/value.hpp"
#include "editor/buffer.hpp"
#include "libs/libobj.hpp"
#if ELISPP_HAVE_TREESIT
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
  TsLinecol start_lc, old_end_lc;
};
TsEdit treesit_pre_change(BufferObj* b, int64_t start, int64_t old_end);
void treesit_post_change(BufferObj* b, const TsEdit& e, int64_t new_end);
// Any text modification invalidates the char<->byte cache.
inline void treesit_text_changed(BufferObj* b) { ++(b->base ? b->base : b)->text_gen; }

// Emacs-internal byte positions (1-based) of a buffer.
int64_t buf_charpos_to_bytepos(BufferObj* b, int64_t charpos);
int64_t buf_bytepos_to_charpos(BufferObj* b, int64_t bytepos);

#if ELISPP_HAVE_TREESIT
struct TsParserObj final : LibObj {
  Value language_symbol = Qnil, after_change_functions = Qnil, tag = Qnil, last_set_ranges = Qnil,
        embed_level = Qnil, buffer = Qnil;
  TSParser* parser = nullptr;
  TSTree* tree = nullptr;
  TSInput input{};
  bool need_reparse = true, deleted = false, need_to_gc_buffer = false, within_reparse = false;
  int64_t visible_beg = 1, visible_end = 1, timestamp = 0;
  TsLinecol visi_beg_linecol, visi_end_linecol;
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
