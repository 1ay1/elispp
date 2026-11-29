// libs/sqlite.cpp — sqlite.c: sqlite-open, sqlite-execute, sqlite-select, ...
// Mirrors GNU Emacs's src/sqlite.c.  Without ELISPP_HAVE_SQLITE3 only
// sqlite-available-p / sqlitep are defined.
#include <cstdio>
#include <cstring>
#include <string>
#include "core/bignum.hpp"
#include "gc/heap.hpp"
#include "libs/libobj.hpp"
#include "prims/defun.hpp"
#if ELISPP_HAVE_SQLITE3
#include <strings.h>
#include <sqlite3.h>
#endif

namespace el {

namespace {

#if ELISPP_HAVE_SQLITE3
struct SqliteObj : LibObj {
  bool is_statement = false;
  bool eof = false;
  sqlite3* db = nullptr;
  sqlite3_stmt* stmt = nullptr;
  std::string name;
  ~SqliteObj() override {
    if (is_statement) { if (stmt) sqlite3_finalize(stmt); }
    else if (db) sqlite3_close(db);
  }
  std::string print_desc() const override {
    char buf[64];
    std::string s = "#<sqlite ";
    std::snprintf(buf, sizeof buf, "db=%p", (void*)db);
    s += buf;
    if (is_statement) { std::snprintf(buf, sizeof buf, " stmt=%p", (void*)stmt); s += buf; }
    s += " name=" + name + ">";
    return s;
  }
  Value type_symbol() const override { return Q<"sqlite">; }
};
#else
struct SqliteObj : LibObj {
  std::string print_desc() const override { return "#<sqlite>"; }
  Value type_symbol() const override { return Q<"sqlite">; }
};
#endif

#if ELISPP_HAVE_SQLITE3
[[noreturn]] void sqerr(const char* msg) { xsignal1(Q<"sqlite-error">, make_string_auto(msg)); }

std::string bytes_of(Value s) { return std::string(xstring(s)->sv()); }

// encode_string: multibyte → utf-8 bytes.
std::string encode_string(Value s) {
  if (!xstring(s)->multibyte()) return bytes_of(s);
  return bytes_of(funcall_lisp(Q<"encode-coding-string">, {s, Q<"utf-8">, Qt}));
}

Value decode_utf8(const char* p, int n) {
  // sqlite.c: code_convert_string_norecord (..., Qutf_8, false) — no NOCOPY,
  // so even ASCII text comes back multibyte.
  return funcall_lisp(Q<"decode-coding-string">,
                      {make_unibyte_string(std::string_view(p ? p : "", size_t(n))), Q<"utf-8">, Qnil});
}

SqliteObj* check_sqlite(Value db, bool is_statement) {
  SqliteObj* o = lib_cast<SqliteObj>(db);
  if (!o) wrong_type(Q<"sqlitep">, db);
  if (is_statement && !o->is_statement) sqerr("Invalid set object");
  else if (!is_statement && o->is_statement) sqerr("Invalid database object");
  if (!is_statement && !o->db) sqerr("Database closed");
  else if (is_statement && !o->db) sqerr("Statement closed");
  return o;
}

Value make_sqlite(bool is_statement, sqlite3* db, sqlite3_stmt* stmt, std::string name) {
  auto* p = new SqliteObj;
  p->is_statement = is_statement;
  p->db = db;
  p->stmt = stmt;
  p->name = std::move(name);
  return make_lib(p);
}


// Returns nullptr or an error message.
const char* bind_values(sqlite3* db, sqlite3_stmt* stmt, Value values, std::string& keep) {
  sqlite3_reset(stmt);
  std::vector<Value> vals;
  if (vectorp(values)) {
    auto* v = static_cast<Vector*>(xvec(values));
    for (uint64_t i = 0; i < v->size; i++) vals.push_back(v->items()[i]);
  } else
    for (Value l = values; consp(l); l = XCDR(l)) vals.push_back(XCAR(l));
  for (int i = 0; i < int(vals.size()); ++i) {
    int ret = SQLITE_MISMATCH;
    Value value = vals[i];
    if (stringp(value)) {
      String* s = xstring(value);
      if (s->nbytes() == 0) {
        ret = sqlite3_bind_text(stmt, i + 1, "", 0, SQLITE_TRANSIENT);
      } else {
        Value cs = funcall_lisp(Q<"get-text-property">, {make_fixnum(0), Q<"coding-system">, value});
        if (cs == Q<"binary">) {
          if (s->multibyte() && s->size_byte != s->size) sqerr("BLOB values must be unibyte");
          keep = bytes_of(value);
          ret = sqlite3_bind_blob(stmt, i + 1, keep.data(), int(keep.size()), SQLITE_TRANSIENT);
        } else {
          keep = nilp(cs) ? encode_string(value)
                          : bytes_of(funcall_lisp(Q<"encode-coding-string">, {value, cs, Qnil, Qnil}));
          ret = sqlite3_bind_text(stmt, i + 1, keep.data(), int(keep.size()), SQLITE_TRANSIENT);
        }
      }
    } else if (fixnump(value))
      ret = sqlite3_bind_int64(stmt, i + 1, xfixnum(value));
    else if (bignump(value)) {
      mpz_t z; mpz_init(z); integer_to_mpz(value, z);
      sqlite3_int64 n = mpz_fits_slong_p(z) ? mpz_get_si(z) : (mpz_sgn(z) < 0 ? INT64_MIN : INT64_MAX);
      mpz_clear(z);
      ret = sqlite3_bind_int64(stmt, i + 1, n);
    } else if (floatp(value))
      ret = sqlite3_bind_double(stmt, i + 1, xfloat(value));
    else if (nilp(value))
      ret = sqlite3_bind_null(stmt, i + 1);
    else if (value == Qt)
      ret = sqlite3_bind_int(stmt, i + 1, 1);
    else if (value == Q<"false">)
      ret = sqlite3_bind_int(stmt, i + 1, 0);
    else
      return "invalid argument";
    if (ret != SQLITE_OK) return sqlite3_errmsg(db);
  }
  return nullptr;
}

Value row_to_value(sqlite3_stmt* stmt) {
  int len = sqlite3_column_count(stmt);
  Value values = Qnil;
  for (int i = len - 1; i >= 0; i--) {
    Value v = Qnil;
    switch (sqlite3_column_type(stmt, i)) {
      case SQLITE_INTEGER: v = make_integer(sqlite3_column_int64(stmt, i)); break;
      case SQLITE_FLOAT: v = make_float(sqlite3_column_double(stmt, i)); break;
      case SQLITE_BLOB:
        v = make_unibyte_string(std::string_view((const char*)sqlite3_column_blob(stmt, i),
                                                 size_t(sqlite3_column_bytes(stmt, i))));
        break;
      case SQLITE_NULL: v = Qnil; break;
      case SQLITE_TEXT:
        v = decode_utf8((const char*)sqlite3_column_text(stmt, i), sqlite3_column_bytes(stmt, i));
        break;
    }
    values = cons(v, values);
  }
  return values;
}

Value prepare_errdata(int code, sqlite3* sdb) {
  const char* m = sqlite3_errmsg(sdb);
  Value lerr = m ? make_string_auto(m) : Qnil;
  return cons(make_string_auto(sqlite3_errstr(code)),
              list3(lerr, make_fixnum(code), make_fixnum(sqlite3_extended_errcode(sdb))));
}

Value column_names(sqlite3_stmt* stmt) {
  Value cols = Qnil;
  int n = sqlite3_column_count(stmt);
  for (int i = 0; i < n; ++i) cols = cons(make_string_auto(sqlite3_column_name(stmt, i)), cols);
  return nreverse_list(cols);
}

Value sqlite_exec(sqlite3* sdb, const char* q) {
  return sqlite3_exec(sdb, q, nullptr, nullptr, nullptr) == SQLITE_OK ? Qt : Qnil;
}

int db_count = 0;
#endif

}  // namespace

EL_INIT(init_sqlite) {
  {
    Value e = Q<"sqlite-error">;
    put(e, Qerror_conditions, list2(e, Qerror));
    put(e, Qerror_message, make_string_auto("Database error"));
    Value l = Q<"sqlite-locked-error">;
    put(l, Qerror_conditions, list3(l, e, Qerror));
    put(l, Qerror_message, make_string_auto("Database locked"));
  }
  DEFUN("sqlitep", (Value o) -> bool { return lib_cast<SqliteObj>(o) != nullptr; });
  DEFUN("sqlite-available-p", () -> bool { return ELISPP_HAVE_SQLITE3; });
#if ELISPP_HAVE_SQLITE3
  DEFUN("sqlite-open", (Opt<Value> file, Opt<Value> readonly, Opt<Value> disable_uri) -> Value {
    int flags = (readonly && !nilp(*readonly)) ? SQLITE_OPEN_READONLY
                                               : (SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE);
    flags |= SQLITE_OPEN_FULLMUTEX;
    if (!disable_uri || nilp(*disable_uri)) flags |= SQLITE_OPEN_URI;
    std::string name;
    if (file && !nilp(*file)) {
      Value f = funcall_lisp(Q<"expand-file-name">, {*file});
      name = bytes_of(funcall_lisp(Q<"encode-coding-string">, {f, Q<"utf-8">, Qt}));
    } else {
      name = ":memory:" + std::to_string(++db_count);
      flags |= SQLITE_OPEN_MEMORY;
    }
    sqlite3* sdb;
    if (sqlite3_open_v2(name.c_str(), &sdb, flags, nullptr) != SQLITE_OK) {
      sqlite3_close(sdb);
      return Qnil;
    }
    return make_sqlite(false, sdb, nullptr, name);
  });
  DEFUN("sqlite-close", (Value db) -> Value {
    if (auto* o = lib_cast<SqliteObj>(db); o && !o->db) return Qt;
    SqliteObj* o = check_sqlite(db, false);
    sqlite3_close(o->db);
    o->db = nullptr;
    return Qt;
  });
  DEFUN("sqlite-execute", (Value db, Value query, Opt<Value> vals) -> Value {
    SqliteObj* o = check_sqlite(db, false);
    check_string(query);
    Value values = vals ? *vals : Qnil;
    if (!(nilp(values) || consp(values) || vectorp(values))) sqerr("VALUES must be a list or a vector");
    sqlite3* sdb = o->db;
    std::string enc = encode_string(query), keep;
    sqlite3_stmt* stmt = nullptr;
    Value errmsg = Qnil;
    int ret = sqlite3_prepare_v2(sdb, enc.c_str(), -1, &stmt, nullptr);
    if (ret != SQLITE_OK) {
      errmsg = prepare_errdata(ret, sdb);
    } else {
      if (!nilp(values)) {
        if (const char* err = bind_values(sdb, stmt, values, keep)) {
          errmsg = make_string_auto(err);
          goto exit;
        }
      }
      ret = sqlite3_step(stmt);
      if (ret == SQLITE_ROW) {
        Value data = Qnil;
        do data = cons(row_to_value(stmt), data);
        while (sqlite3_step(stmt) == SQLITE_ROW);
        sqlite3_finalize(stmt);
        return nreverse_list(data);
      } else if (ret == SQLITE_OK || ret == SQLITE_DONE) {
        Value rows = make_fixnum(sqlite3_changes(sdb));
        sqlite3_finalize(stmt);
        return rows;
      }
      errmsg = make_string_auto(sqlite3_errmsg(sdb));
    }
  exit:
    sqlite3_finalize(stmt);
    xsignal1(ret == SQLITE_LOCKED || ret == SQLITE_BUSY ? Q<"sqlite-locked-error"> : Q<"sqlite-error">,
             errmsg);
  });
  DEFUN("sqlite-select", (Value db, Value query, Opt<Value> vals, Opt<Value> rtype) -> Value {
    SqliteObj* o = check_sqlite(db, false);
    check_string(query);
    Value values = vals ? *vals : Qnil;
    Value return_type = rtype ? *rtype : Qnil;
    if (!(nilp(values) || consp(values) || vectorp(values))) sqerr("VALUES must be a list or a vector");
    sqlite3* sdb = o->db;
    std::string enc = encode_string(query), keep;
    sqlite3_stmt* stmt = nullptr;
    int ret = sqlite3_prepare_v2(sdb, enc.data(), int(enc.size()), &stmt, nullptr);
    if (ret != SQLITE_OK) {
      if (stmt) sqlite3_finalize(stmt);
      xsignal1(Q<"sqlite-error">, prepare_errdata(ret, sdb));
    }
    if (!nilp(values)) {
      if (const char* err = bind_values(sdb, stmt, values, keep)) {
        Value m = make_string_auto(err);
        sqlite3_finalize(stmt);
        xsignal1(Q<"sqlite-error">, m);
      }
    }
    if (return_type == Q<"set">) return make_sqlite(true, sdb, stmt, o->name);
    Value data = Qnil;
    while (sqlite3_step(stmt) == SQLITE_ROW) data = cons(row_to_value(stmt), data);
    Value retval = return_type == Q<"full"> ? cons(column_names(stmt), nreverse_list(data))
                                            : nreverse_list(data);
    sqlite3_finalize(stmt);
    return retval;
  });
  DEFUN("sqlite-execute-batch", (Value db, Value statements) -> Value {
    SqliteObj* o = check_sqlite(db, false);
    check_string(statements);
    return sqlite_exec(o->db, encode_string(statements).c_str());
  });
  DEFUN("sqlite-transaction", (Value db) -> Value { return sqlite_exec(check_sqlite(db, false)->db, "begin"); });
  DEFUN("sqlite-commit", (Value db) -> Value { return sqlite_exec(check_sqlite(db, false)->db, "commit"); });
  DEFUN("sqlite-rollback", (Value db) -> Value { return sqlite_exec(check_sqlite(db, false)->db, "rollback"); });
  DEFUN("sqlite-pragma", (Value db, Value pragma) -> Value {
    SqliteObj* o = check_sqlite(db, false);
    check_string(pragma);
    return sqlite_exec(o->db, ("PRAGMA " + encode_string(pragma)).c_str());
  });
  DEFUN("sqlite-load-extension", (Value db, Value module) -> Value {
    SqliteObj* o = check_sqlite(db, false);
    check_string(module);
    static const char* allowlist[] = {"base64", "cksumvfs", "compress", "csv", "csvtable", "fts3", "icu",
                                      "pcre", "percentile", "regexp", "rot13", "rtree", "sha1", "uuid",
                                      "vec0", "vector0", "vfslog", "vss0", "zipfile", nullptr};
    std::string nm = bytes_of(funcall_lisp(Q<"file-name-nondirectory">, {module}));
    const char* name = nm.c_str();
    const char* prefix = "libsqlite3_mod_";
    if (!strncmp(name, prefix, strlen(prefix))) name += strlen(prefix);
    bool ok = false;
    for (const char** a = allowlist; *a; a++) {
      size_t al = strlen(*a);
      if (al < strlen(name) && !strncmp(*a, name, al) &&
          (!strcmp(name + al, ".so") || !strcmp(name + al, ".dylib") || !strcasecmp(name + al, ".dll"))) {
        ok = true;
        break;
      }
    }
    if (!ok) sqerr("Module name not on allowlist");
    std::string fn = bytes_of(funcall_lisp(Q<"encode-coding-string">,
                                           {funcall_lisp(Q<"expand-file-name">, {module}), Q<"utf-8">, Qt}));
    int r = sqlite3_db_config(o->db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, nullptr);
    if (r == SQLITE_OK) {
      r = sqlite3_load_extension(o->db, fn.c_str(), nullptr, nullptr);
      sqlite3_db_config(o->db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, nullptr);
      if (r == SQLITE_OK) return Qt;
    }
    return Qnil;
  });
  DEFUN("sqlite-next", (Value set) -> Value {
    SqliteObj* o = check_sqlite(set, true);
    if (o->eof) return Qnil;
    int ret = sqlite3_step(o->stmt);
    if (ret != SQLITE_ROW && ret != SQLITE_OK && ret != SQLITE_DONE) sqerr(sqlite3_errmsg(o->db));
    if (ret == SQLITE_DONE) { o->eof = true; return Qnil; }
    return row_to_value(o->stmt);
  });
  DEFUN("sqlite-columns", (Value set) -> Value { return column_names(check_sqlite(set, true)->stmt); });
  DEFUN("sqlite-more-p", (Value set) -> bool { return !check_sqlite(set, true)->eof; });
  DEFUN("sqlite-finalize", (Value set) -> Value {
    SqliteObj* o = check_sqlite(set, true);
    sqlite3_finalize(o->stmt);
    o->stmt = nullptr;
    o->db = nullptr;
    return Qt;
  });
  DEFUN("sqlite-version", () -> Value { return make_string_auto(sqlite3_libversion()); });
#endif
}

}  // namespace el
