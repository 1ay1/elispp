// editor/insdel.hpp — the buffer modification protocol.
#pragma once
#include "core/value.hpp"

namespace el {

struct BufferObj;
struct MarkerObj;

// Call around every change to [start, end) (1-based; start == end for
// insertion). text_change=false for property-only changes.
void modify_begin(BufferObj* b, int64_t start, int64_t end, bool text_change = true, int64_t* preserve = nullptr);
void modify_end(BufferObj* b, int64_t start, int64_t end, int64_t oldlen, bool text_change = true);

void record_insert(BufferObj* b, int64_t beg, int64_t len);
void record_delete(BufferObj* b, int64_t beg, Value text);
void record_property_change(BufferObj* b, int64_t beg, int64_t len, Value prop, Value oldval);

Value buffer_value_of(BufferObj* b);
Value marker_value_of(MarkerObj* m);
void make_hook_buffer_local(Value sym);

// io/filelock.cpp
void lock_buffer_file_if_unmodified(BufferObj* b);
void unlock_buffer_file(BufferObj* b, Value bv);

}  // namespace el
