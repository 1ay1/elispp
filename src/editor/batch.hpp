// editor/batch.hpp — many changes of one buffer, written down and made as one.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "core/value.hpp"
#include "gc/heap.hpp"

namespace el {

struct BufferObj;
struct MarkerObj;
struct OverlayObj;

// The changes are given as they would be made one after another: each
// position is in the text as those before it left it. They must go one way
// through it, up or down (or stay where the last one was): `insert' and
// `erase' say no to one that doesn't, and it isn't taken.
class Changes {
 public:
  explicit Changes(BufferObj* b) : b_(b) {}

  bool insert(int64_t pos, Value string);     // with its properties
  bool erase(int64_t from, int64_t to);
  // [FROM, TO) of the text as it was before any of them, after all those already given;
  // of property KEPT what comes has what the first character of what goes had.
  void replace(int64_t from, int64_t to, std::u32string_view with, Value props_of, Value kept = Qnil);

  // What the last one brought has the properties PLIST.
  void wear(Value plist);

  // Where the changes so far leave marker M; 0: it is behind them, not looked up.
  [[nodiscard]] int64_t where(const MarkerObj* m) const;
  // M is to be at POS, in the last change.
  void pin(MarkerObj* m, int64_t pos);

  [[nodiscard]] size_t size() const { return all_.size(); }
  [[nodiscard]] int64_t grown() const { return grown_; }

  // Would undoing them lose an overlay that undoing each by itself keeps? (One that goes
  // when it is empty, in a stretch where things came and went by turns: all that came
  // is taken out of there at once, and it is empty then.)
  [[nodiscard]] bool loses() const;

  // All of them made, hooks run once around them; point goes to POINT (0: it
  // stays by the text it was at). False: nothing was, a hook changed the text.
  bool make(int64_t point);

 private:
  // [at, at + gone) of the text as it was becomes [from, to) of the pool.
  struct One {
    int64_t at, gone;
    size_t from, to, span, span_to;
    bool in = false, mixed = false;   // something was put in; and then more came or went
    [[nodiscard]] int64_t size() const { return int64_t(to - from); }
  };
  struct Span { size_t from, to; Value plist; };   // the properties of [from, to) of the pool
  // A marker, or an end of an overlay, where a change came to it: followed through
  // the rest of that one, OFF characters into what came. MOVES: what is put in at
  // it goes before it. (Those no change reaches just lie further along.)
  struct Pin {
    MarkerObj* marker; OverlayObj* overlay;
    bool end, moves;
    size_t change;
    int64_t was, off;
  };

  [[nodiscard]] static int64_t added(const One& c) { return c.size() - c.gone; }
  One& begin(int64_t at, int64_t gone);
  int64_t put(One& c, size_t at, Value s);
  Value held(Value plist);        // a copy of it, held
  void came(int64_t at, int64_t n);
  void went(int64_t from, int64_t to);
  void look();                                        // at the markers and overlays there are, once
  void reach(int64_t from, int64_t to, int64_t off);  // the last change has come to [FROM, TO] of the text as it was
  [[nodiscard]] bool last(const Pin& p) const { return p.change + 1 == all_.size(); }
  bool turn(bool down) {   // the second change says which way they go
    if (!turned_) turned_ = true, down_ = down;
    return down_ == down;
  }
  [[nodiscard]] int64_t now(int64_t p, bool moves) const;
  void record();
  void make_text();
  void make_props(int64_t old_size);
  void make_overlays();

  BufferObj* b_;
  std::vector<One> all_;          // in the order given; `make' puts them in the text's
  std::u32string pool_;           // what came, each change's in one piece, the last one's at the end
  std::vector<Span> spans_;       // likewise
  GcRoot held_{Qnil};             // their property lists, for the collector, which doesn't look in there
  std::vector<Pin> there_;        // the markers and overlay ends, by place
  std::vector<Pin> pins_;         // those a change has come to, by change
  bool looked_ = false;
  std::vector<int64_t> before_;   // how much longer the text is made by those before the Ith
  int64_t shift_ = 0;             // ... by those below the last one given, as it is given
  int64_t grown_ = 0;
  bool down_ = false, turned_ = false;
  // what putting things into the middle of one change has moved: a run that keeps
  // doing it is cut short, and the next begins where it ended
  int64_t work_ = 0;
  static constexpr int64_t most_work_ = 50'000'000;
};

}  // namespace el
