// libs/treesit_ahead.cpp — queries compiled before Lisp asks for them.
//
// A mode's first buffer compiles its highlighting queries, and a few more that
// only ask whether the grammar knows a word: most of what opening a file of
// code costs, and the same ones each time. What a start compiled is written
// down (treesit-note-queries); the next one that opens such a file compiles
// them on other cores while Lisp itself starts (elispp::prepare_queries).
//
// An entry is found by the grammar Lisp loaded and the query's whole text, so
// notes of another grammar, or of none, are of no use and do no harm.
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include "elispp/elispp.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"
#if ELISPP_HAVE_TREESIT
#include <dlfcn.h>
#include <unistd.h>
#endif

#if ELISPP_HAVE_TREESIT
namespace el {
namespace {

constexpr std::string_view HEAD = "elispp queries 1\n";
constexpr size_t MOST = 200;   // queries noted for one file

struct Query {
  const TSLanguage* lang = nullptr;
  std::string source;
  TSQuery* query = nullptr;
  uint32_t off = 0;
  TSQueryError error = TSQueryErrorNone;
  enum { Waiting, Busy, Ready, Gone } state = Waiting;
};

struct Ahead {
  std::mutex m;
  std::condition_variable cv;
  std::string file;                     // where the notes are
  std::vector<std::unique_ptr<Query>> queries;
  std::vector<std::pair<const TSLanguage*, std::string>> used;   // what Lisp asked for, in order
  bool noted = false;
  std::vector<std::thread> threads;

  ~Ahead() {
    { std::lock_guard lk(m); drop_rest(); }
    for (std::thread& t : threads) t.join();
    for (auto& q : queries) if (q->query) ts_query_delete(q->query);
  }
  void drop_rest() {
    for (auto& q : queries) {
      if (q->state == Query::Waiting) q->state = Query::Gone;
      if (q->state != Query::Ready) continue;
      if (q->query) ts_query_delete(q->query);
      q->query = nullptr, q->state = Query::Gone;
    }
  }
  static void compile(Query& q) { q.query = ts_query_new(q.lang, q.source.data(), uint32_t(q.source.size()), &q.off, &q.error); }
  void work() {
    std::unique_lock lk(m);
    for (size_t i = 0; i < queries.size(); ++i) {
      Query& q = *queries[i];
      if (q.state != Query::Waiting) continue;
      q.state = Query::Busy;
      lk.unlock();
      compile(q);
      lk.lock();
      q.state = Query::Ready;
      cv.notify_all();
    }
  }
};
Ahead& ahead() { static Ahead a; return a; }

const TSLanguage* grammar(const std::string& file, const std::string& name) {
  void* lib = dlopen(file.c_str(), RTLD_LAZY);
  auto* make = lib ? reinterpret_cast<const TSLanguage* (*)()>(dlsym(lib, name.c_str())) : nullptr;
  const TSLanguage* lang = make ? make() : nullptr;
  if (!lang) return nullptr;
  const uint32_t abi = ts_language_abi_version(lang);
  return abi >= TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION && abi <= TREE_SITTER_LANGUAGE_VERSION ? lang : nullptr;
}

std::string read_all(const std::string& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

void prepare(const std::string& file) {
  const std::string text = read_all(file);
  if (!text.starts_with(HEAD)) return;
  std::vector<std::unique_ptr<Query>> found;
  std::string of_file, of_name;
  const TSLanguage* lang = nullptr;
  for (size_t at = HEAD.size(); at < text.size() && found.size() < MOST;) {
    std::string part[3];   // the grammar's file, its function, the query
    for (std::string& p : part) {
      const size_t end = text.find('\0', at);
      if (end == std::string::npos) return;
      p = text.substr(at, end - at);
      at = end + 1;
    }
    if (part[0] != of_file || part[1] != of_name) lang = grammar(of_file = part[0], of_name = part[1]);
    if (!lang) continue;
    auto q = std::make_unique<Query>();
    q->lang = lang, q->source = std::move(part[2]);
    found.push_back(std::move(q));
  }
  Ahead& a = ahead();
  { std::lock_guard lk(a.m); if (!a.noted) a.queries = std::move(found); }
  std::vector<std::jthread> more;
  for (int i = 0; i < 3; ++i) more.emplace_back([&a] { a.work(); });
  a.work();
}

}  // namespace

TSQuery* treesit_query_new(const TSLanguage* lang, std::string_view source, uint32_t* off, TSQueryError* error) {
  Ahead& a = ahead();
  std::unique_lock lk(a.m);
  if (!a.file.empty() && !a.noted && a.used.size() < MOST) a.used.emplace_back(lang, source);
  for (auto& p : a.queries) {
    Query& q = *p;
    if (q.state == Query::Gone || q.lang != lang || q.source != source) continue;
    if (q.state == Query::Waiting) { q.state = Query::Gone; break; }   // (as soon done here)
    a.cv.wait(lk, [&] { return q.state != Query::Busy; });
    *off = q.off, *error = q.error;
    q.state = Query::Gone;
    return std::exchange(q.query, nullptr);
  }
  lk.unlock();
  return ts_query_new(lang, source.data(), uint32_t(source.size()), off, error);
}

EL_INIT_PRIO(init_treesit_ahead, 174) {
  // Not in GNU Emacs: write down the queries compiled so far, for the next
  // start that opens a file like this one's (nil where nobody asked for it:
  // elispp::prepare_queries). From here on none are.
  DEFUN("treesit-note-queries", () -> bool {
    Ahead& a = ahead();
    std::lock_guard lk(a.m);
    if (a.file.empty() || a.noted) return false;
    a.noted = true;
    a.drop_rest();
    std::string text(HEAD);
    for (auto& [lang, source] : a.used) {
      const auto [file, name] = treesit_language_source(lang);
      if (!file.starts_with('/') || source.find('\0') != std::string::npos) continue;
      text.append(file).append(1, '\0').append(name).append(1, '\0').append(source).append(1, '\0');
    }
    a.used = {};
    if (text.size() == HEAD.size() || text == read_all(a.file)) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(a.file).parent_path(), ec);
    const std::string next = a.file + "." + std::to_string(::getpid());
    { std::ofstream out(next, std::ios::binary); if (!out.write(text.data(), std::streamsize(text.size())).flush()) ec = std::make_error_code(std::errc::io_error); }
    if (!ec) std::filesystem::rename(next, a.file, ec);
    if (ec) std::remove(next.c_str());
    return !ec;
  });
}

}  // namespace el
#endif

namespace elispp {
void prepare_queries(std::string file) {
#if ELISPP_HAVE_TREESIT
  auto& a = el::ahead();
  std::lock_guard lk(a.m);
  if (!a.file.empty()) return;
  a.file = file;
  try { a.threads.emplace_back([file = std::move(file)] { el::prepare(file); }); } catch (const std::system_error&) {}
#else
  (void)file;
#endif
}
}  // namespace elispp
