// editor/events.hpp — event types and modifier bits (keyboard.c helpers).
#pragma once
#include <string_view>
#include "core/types.hpp"

namespace el {

// Modifier bits, as in termhooks.h.
enum : int64_t {
  up_modifier = 1, down_modifier = 2, drag_modifier = 4, click_modifier = 8,
  double_modifier = 16, triple_modifier = 32,
  alt_modifier = 0x0400000, super_modifier = 0x0800000, hyper_modifier = 0x1000000,
  shift_modifier = 0x2000000, ctrl_modifier = 0x4000000, meta_modifier = 0x8000000,
  CHAR_MODIFIER_BITS = alt_modifier | super_modifier | hyper_modifier | shift_modifier | ctrl_modifier | meta_modifier,
};

// (UNMODIFIED MASK) for an event symbol (cached on its plist), or
// (CHAR MODIFIERS) for an integer event; nil for anything else.
Value parse_modifiers(Value symbol);
// The symbol for BASE with MODIFIERS applied (cached on BASE's plist).
Value apply_modifiers(int64_t modifiers, Value base);
// Put SYMBOL's modifier prefixes in canonical order: M-C-foo -> C-M-foo.
Value reorder_modifiers(Value symbol);
// Modifier bit for a lone modifier name (`control', `C', `meta', ...), else 0.
int64_t parse_solitary_modifier(Value symbol);
// True if OBJECT is a list like (control meta ?x) describing an event type.
bool lucid_event_type_list_p(Value object);
Value event_convert_list(Value event_desc);
int64_t make_ctrl_char(int64_t c);

}  // namespace el
