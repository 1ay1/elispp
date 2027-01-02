// Not in upstream tree-sitter: a tree whose equal parts are one.
//
// A subtree says how long it is and how far from what comes before it, not
// where it is, and is counted: one that occurs twice can be stored once, and an
// edit copies what it changes of a shared one already (ts_subtree_make_mut).
// In the C of SQLite three nodes in five are another's double.
//
// What tells a node from its double is then its place as well as its address:
// see the comparisons of `id' in node.c and query.c. One of no length could be
// twice at one place, and stays its own.
#include "./subtree.h"
#include "./tree.h"

typedef struct {
  uint64_t hash;
  const SubtreeHeapData *ptr;
} SharedEntry;

typedef struct {
  SharedEntry *entries;
  size_t size, capacity;   // (a power of two)
} SharedTable;

typedef struct {
  Subtree tree;
  uint32_t next;           // the child to do next
} SharedFrame;

static inline uint64_t ts_shared__mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0x9fb21c651e98df25ull;
  return h ^ (h >> 32);
}

static inline uint64_t ts_shared__bits(const SubtreeHeapData *d) {
  return (uint64_t)d->symbol | (uint64_t)d->parse_state << 16 | (uint64_t)d->visible << 32 |
    (uint64_t)d->named << 33 | (uint64_t)d->extra << 34 | (uint64_t)d->fragile_left << 35 |
    (uint64_t)d->fragile_right << 36 | (uint64_t)d->has_changes << 37 | (uint64_t)d->has_external_tokens << 38 |
    (uint64_t)d->has_external_scanner_state_change << 39 | (uint64_t)d->depends_on_column << 40 |
    (uint64_t)d->is_missing << 41 | (uint64_t)d->is_keyword << 42;
}

static uint64_t ts_shared__hash(const SubtreeHeapData *d, const Subtree *children) {
  uint64_t h = ts_shared__mix(ts_shared__bits(d), d->child_count);
  h = ts_shared__mix(h, (uint64_t)d->padding.bytes << 32 | d->size.bytes);
  h = ts_shared__mix(h, (uint64_t)d->padding.extent.row << 32 | d->padding.extent.column);
  h = ts_shared__mix(h, (uint64_t)d->size.extent.row << 32 | d->size.extent.column);
  for (uint32_t i = 0; i < d->child_count; i++) h = ts_shared__mix(h, (uint64_t)(uintptr_t)children[i].ptr);
  if (d->child_count == 0 && d->has_external_tokens) {
    const char *state = ts_external_scanner_state_data(&d->external_scanner_state);
    for (uint32_t i = 0; i < d->external_scanner_state.length; i++) h = ts_shared__mix(h, (uint8_t)state[i]);
  }
  return h;
}

static inline bool ts_shared__length_eq(Length a, Length b) {
  return a.bytes == b.bytes && a.extent.row == b.extent.row && a.extent.column == b.extent.column;
}

static bool ts_shared__eq(const SubtreeHeapData *a, const Subtree *a_children, const SubtreeHeapData *b) {
  if (ts_shared__bits(a) != ts_shared__bits(b) || a->child_count != b->child_count ||
      !ts_shared__length_eq(a->padding, b->padding) || !ts_shared__length_eq(a->size, b->size) ||
      a->lookahead_bytes != b->lookahead_bytes || a->error_cost != b->error_cost) return false;
  if (a->child_count > 0) {
    return a->visible_child_count == b->visible_child_count && a->named_child_count == b->named_child_count &&
      a->visible_descendant_count == b->visible_descendant_count && a->dynamic_precedence == b->dynamic_precedence &&
      a->repeat_depth == b->repeat_depth && a->production_id == b->production_id &&
      a->first_leaf.symbol == b->first_leaf.symbol && a->first_leaf.parse_state == b->first_leaf.parse_state &&
      memcmp(a_children, (const Subtree *)b - b->child_count, a->child_count * sizeof(Subtree)) == 0;
  }
  if (a->has_external_tokens) {
    return ts_external_scanner_state_eq(
      &a->external_scanner_state,
      ts_external_scanner_state_data(&b->external_scanner_state), b->external_scanner_state.length
    );
  }
  return a->symbol != ts_builtin_sym_error || a->lookahead_char == b->lookahead_char;
}

static void ts_shared__grow(SharedTable *self) {
  size_t capacity = self->capacity ? self->capacity * 2 : 4096;
  SharedEntry *entries = ts_calloc(capacity, sizeof(SharedEntry));
  for (size_t i = 0; i < self->capacity; i++) {
    if (!self->entries[i].ptr) continue;
    size_t at = self->entries[i].hash & (capacity - 1);
    while (entries[at].ptr) at = (at + 1) & (capacity - 1);
    entries[at] = self->entries[i];
  }
  ts_free(self->entries);
  self->entries = entries;
  self->capacity = capacity;
}

// The one node that is as `tree' with these children, which are given up to it.
static Subtree ts_shared__one(SharedTable *table, Subtree tree, const Subtree *children) {
  const SubtreeHeapData *d = tree.ptr;
  const uint32_t n = d->child_count;
  const bool shareable = d->padding.bytes + d->size.bytes > 0;
  SharedEntry *entry = NULL;
  uint64_t hash = 0;
  if (shareable) {
    if (table->size * 2 >= table->capacity) ts_shared__grow(table);
    hash = ts_shared__hash(d, children);
    for (size_t at = hash & (table->capacity - 1);; at = (at + 1) & (table->capacity - 1)) {
      entry = &table->entries[at];
      if (!entry->ptr) break;
      if (entry->hash == hash && ts_shared__eq(d, children, entry->ptr)) {
        // (nobody else has this tree yet: counted without the lock)
        for (uint32_t i = 0; i < n; i++) {
          if (!children[i].data.is_inline) ((SubtreeHeapData *)children[i].ptr)->ref_count--;
        }
        ((SubtreeHeapData *)entry->ptr)->ref_count++;
        return (Subtree) {.ptr = entry->ptr};
      }
    }
  }
  Subtree *contents = ts_malloc(ts_subtree_alloc_size(n));
  if (n > 0) memcpy(contents, children, n * sizeof(Subtree));
  SubtreeHeapData *made = (SubtreeHeapData *)&contents[n];
  memcpy(made, d, ts_subtree_alloc_size(0) - (n > 0 ? SUBTREE_LEAF_ONLY : 0));
  if (n == 0 && d->has_external_tokens) {
    made->external_scanner_state = ts_external_scanner_state_copy(&d->external_scanner_state);
  }
  made->ref_count = 1;
  if (shareable) {
    *entry = (SharedEntry) {hash, made};
    table->size++;
  }
  return (Subtree) {.ptr = made};
}

TSTree *ts_tree_shared_copy(const TSTree *self) {
  SharedTable table = {NULL, 0, 0};
  Array(SharedFrame) stack = array_new();
  SubtreeArray done = array_new();   // children made, of every node being done
  Subtree result = self->root;
  if (!result.data.is_inline) {
    array_push(&stack, ((SharedFrame) {self->root, 0}));
    while (stack.size > 0) {
      SharedFrame *frame = array_back(&stack);
      const uint32_t n = frame->tree.ptr->child_count;
      const Subtree *children = ts_subtree_children(frame->tree);
      while (frame->next < n && children[frame->next].data.is_inline) {
        array_push(&done, children[frame->next]);
        frame->next++;
      }
      if (frame->next < n) {
        const Subtree child = children[frame->next++];
        array_push(&stack, ((SharedFrame) {child, 0}));
        continue;
      }
      result = ts_shared__one(&table, frame->tree, done.contents + (done.size - n));
      done.size -= n;
      stack.size--;
      if (stack.size > 0) array_push(&done, result);
    }
  }
  array_delete(&stack);
  array_delete(&done);
  ts_free(table.entries);
  return ts_tree_new(result, self->language, self->included_ranges, self->included_range_count);
}
