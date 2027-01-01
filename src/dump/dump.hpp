// dump/dump.hpp — the startup snapshot ("portable dump" of the post-loadup
// heap), see dump/pdump.cpp.
//
// Modules whose C++ state changes during loadup (charsets, coding systems,
// compositions ...) register a DumpModule: `save` writes its state with
// DumpOut (Values are encoded as object references and pull those objects
// into the snapshot), `restore` reads it back with DumpIn after every Lisp
// object exists. Modules restore in registration order.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include "core/value.hpp"

namespace el {

struct DumpOut {
  std::string buf;
  uint64_t (*encode)(void* ctx, Value v) = nullptr;   // set by the dumper
  void* ctx = nullptr;
  void u64(uint64_t x) {
    while (x >= 0x80) { buf.push_back(char(uint8_t(x) | 0x80)); x >>= 7; }
    buf.push_back(char(x));
  }
  void i64(int64_t x) { u64((uint64_t(x) << 1) ^ uint64_t(x >> 63)); }
  void u8(uint8_t x) { buf.push_back(char(x)); }
  void f64(double d) { uint64_t b; std::memcpy(&b, &d, 8); buf.append(reinterpret_cast<char*>(&b), 8); }
  void bytes(std::string_view s) { u64(s.size()); buf.append(s); }
  void val(Value v) { u64(encode(ctx, v)); }
};

struct DumpIn {
  const char* p = nullptr;
  const char* end = nullptr;
  Value (*decode)(void* ctx, uint64_t code) = nullptr;
  void* ctx = nullptr;
  bool bad = false;
  uint64_t u64() {
    uint64_t x = 0;
    for (int shift = 0; p < end && shift < 64; shift += 7) {
      uint8_t b = uint8_t(*p++);
      x |= uint64_t(b & 0x7F) << shift;
      if (!(b & 0x80)) return x;
    }
    bad = true;
    return 0;
  }
  int64_t i64() { uint64_t z = u64(); return int64_t(z >> 1) ^ -int64_t(z & 1); }
  uint8_t u8() { if (p >= end) { bad = true; return 0; } return uint8_t(*p++); }
  double f64() {
    double d = 0;
    if (end - p < 8) { bad = true; return 0; }
    std::memcpy(&d, p, 8);
    p += 8;
    return d;
  }
  std::string_view bytes() {
    uint64_t n = u64();
    if (uint64_t(end - p) < n) { bad = true; return {}; }
    std::string_view s(p, size_t(n));
    p += n;
    return s;
  }
  Value val() { return decode(ctx, u64()); }
};

struct DumpModule {
  const char* name;
  void (*save)(DumpOut&);
  void (*restore)(DumpIn&);
};
// Call from an EL_INIT; order of registration = restore order.
void register_dump_module(const DumpModule& m);

// Thrown (by any save hook) when the heap holds something the snapshot
// cannot represent: the caller just skips writing a snapshot.
struct DumpUnsupported {
  std::string what;
};

// ---------------------------------------------------------------- driver
// Called by Runtime::bootstrap. `pdump_note_preload' must run before any
// loadup work; `pdump_save' right after elispp-loadup.el. `pdump_restore'
// returns true when a valid snapshot replaced the whole loadup.
struct PdumpKey {
  std::string lisp_dir;
  std::vector<std::string> extra_load_path;
  std::string preload;   // Options::preload_key
};
void pdump_note_preload();
bool pdump_restore(const PdumpKey& key);
void pdump_save(const PdumpKey& key);
// Load bookkeeping (io/load.cpp): files read while the snapshot's state was
// being built, and environment variables Lisp consulted.
void pdump_note_file(const std::string& path);
void pdump_note_env(std::string_view name);

}  // namespace el
