// editor/insdel.hpp — the buffer modification protocol.
#pragma once
#include <string>
#include "core/value.hpp"

namespace el {

struct BufferObj;
struct MarkerObj;

// Call around every change to [start, end) (1-based; start == end for
// insertion). text_change=false for property-only changes.
void modify_begin(BufferObj* b, int64_t start, int64_t end, bool text_change = true, int64_t* preserve = nullptr);
void modify_end(BufferObj* b, int64_t start, int64_t end, int64_t oldlen, bool text_change = true);
void signal_after_change(BufferObj* b, int64_t start, int64_t end, int64_t oldlen);
// editfns.c in-place same-length substitution of the char at POS (the
// caller ran modify_begin and bumps modiff): undo via record_change when
// RECORD_UNDO, tree-sitter and embedder notification. No change hooks.
void buffer_set_char(BufferObj* b, int64_t pos, int64_t c, bool record_undo);

void record_insert(BufferObj* b, int64_t beg, int64_t len);
/// What the undo list gets before the first of many changes: where point was, and that the file was saved.
void record_many_begin(BufferObj* b, int64_t beg);
/// Whether the current buffer keeps an undo list (record_delete needs the deleted text only then).
bool undo_recording();
void record_delete(BufferObj* b, int64_t beg, Value text);
void record_property_change(BufferObj* b, int64_t beg, int64_t len, Value prop, Value oldval);

/// The text [FROM, TO) with its properties, as a string; the characters of a string, as B stores them.
Value buffer_text(const BufferObj* b, int64_t from, int64_t to);
std::u32string text_for_buffer(BufferObj* b, Value s);
/// The embedding editor is told: [START, OLD_END) became [START, NEW_END).
void notify_text_change(BufferObj* b, int64_t start, int64_t old_end, int64_t new_end);

Value buffer_value_of(BufferObj* b);
Value marker_value_of(MarkerObj* m);
void make_hook_buffer_local(Value sym);

// io/filelock.cpp
void lock_buffer_file_if_unmodified(BufferObj* b);
void unlock_buffer_file(BufferObj* b, Value bv);

}  // namespace el
