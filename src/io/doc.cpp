// io/doc.cpp — doc.c: documentation strings stored outside the heap.
//
// A doc reference is either an integer (byte offset in etc/DOC, used for C
// primitives and preloaded variables) or (FILE . OFFSET) pointing into a
// byte-compiled file, where the string sits after a `#@NNN ' marker and
// ends at ^_ with ^A-quoting (^A^A = ^A, ^A0 = NUL, ^A_ = ^_).
// Snarf-documentation reads etc/DOC and attaches the offsets, exactly as
// GNU Emacs does at startup.
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include "prims/defun.hpp"
#include "dump/dump.hpp"
#include "prims/strings.hpp"

namespace el {

// Read the doc string at POSITION of PATH (ending at ^_), unquoting ^A.
static bool read_doc_at(const std::string& path, int64_t position, std::string* out) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  if (lseek(fd, off_t(position), SEEK_SET) < 0) { close(fd); return false; }
  std::string raw;
  char buf[8192];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof buf);
    if (n <= 0) break;
    const char* end = static_cast<const char*>(memchr(buf, '\037', size_t(n)));
    if (end) { raw.append(buf, size_t(end - buf)); break; }
    raw.append(buf, size_t(n));
  }
  close(fd);
  out->clear();
  out->reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    if (c == 1 && i + 1 < raw.size()) {
      char q = raw[++i];
      out->push_back(q == 1 ? '\1' : q == '0' ? '\0' : q == '_' ? '\037' : q);
    } else out->push_back(c);
  }
  return true;
}

static std::string sval(Value sym) {
  Value v = find_symbol_value(sym);
  return stringp(v) ? std::string(xstring(v)->sv()) : std::string();
}

// doc.c get_doc_string.
Value get_doc_string(Value filepos) {
  std::string file, dir;
  int64_t pos;
  if (fixnump(filepos)) {
    file = sval(Q<"internal-doc-file-name">);
    dir = sval(Q<"doc-directory">);
    pos = xfixnum(filepos);
  } else if (consp(filepos) && fixnump(XCDR(filepos)) && stringp(XCAR(filepos))) {
    file = std::string(xstring(XCAR(filepos))->sv());
    dir = sval(Q<"lisp-directory">);
    pos = xfixnum(XCDR(filepos));
  } else {
    return Qnil;
  }
  if (pos < 0) pos = -pos;
  if (file.empty()) return Qnil;
  std::string path = file.starts_with("/") ? file : dir + file;
  std::string text;
  if (!read_doc_at(path, pos, &text))
    return make_string_auto("Cannot open doc string file \"" + file + "\"\n");
  // Doc strings in .elc files are UTF-8 (emacs-internal) text.
  return make_string_auto(text);
}


// DOC offsets of C primitives, keyed by subr object (Snarf-documentation).
static std::unordered_map<const Subr*, int64_t> subr_docs;

static Value function_documentation_of(Value fun) {
  return funcall_lisp(Q<"function-documentation">, {fun});
}

EL_INIT(init_doc) {
  // Snapshot: Snarf-documentation's offsets for primitives (keyed by the
  // primitive's symbol; subrs themselves are static).
  register_dump_module({"subr-docs",
    [](DumpOut& o) {
      o.u64(subr_docs.size());
      for (auto& [s, pos] : subr_docs) { o.val(s->sym); o.i64(pos); }
    },
    [](DumpIn& in) {
      extern Value primitive_function(std::string_view name);
      subr_docs.clear();
      uint64_t n = in.u64();
      for (uint64_t i = 0; i < n && !in.bad; ++i) {
        Value sym = in.val();
        int64_t pos = in.i64();
        Value f = primitive_function(symbol_name(sym));
        if (subrp(f)) subr_docs[xsubr(f)] = pos;
      }
    }});
  defvar_lisp("internal-doc-file-name", Qnil);
  defvar_lisp("build-files", Qnil);
  defvar_lisp("text-quoting-style", Qnil);
  defvar_lisp("documentation-dynamic-reload", Qnil);

  DEFUN("documentation", (Value function, Opt<Value> raw) -> Value {
    if (symbolp(function)) {
      Value tem = get(function, Qfunction_documentation);
      if (!nilp(tem)) return funcall_lisp(Q<"documentation-property">, {function, Qfunction_documentation, raw.value_or(Qnil)});
    }
    Value fun = indirect_function(function);
    if (nilp(fun)) xsignal1(Qvoid_function, function);
    if (consp(fun) && XCAR(fun) == Qmacro) fun = XCDR(fun);
    Value doc = function_documentation_of(fun);
    if (doc == make_fixnum(0)) doc = Qnil;
    if (fixnump(doc) || (consp(doc) && fixnump(XCDR(doc)))) doc = get_doc_string(doc);
    if (!raw || nilp(*raw)) doc = funcall_lisp(Q<"substitute-command-keys">, {doc});
    return doc;
  });
  DEFUN("internal-subr-documentation", (Value function) -> Value {
    if (!subrp(function)) return Qt;
    auto it = subr_docs.find(xsubr(function));
    return it == subr_docs.end() ? Qnil : make_fixnum(it->second);
  });
  DEFUN("documentation-property", (Value symbol, Value prop, Opt<Value> raw) -> Value {
    Value tem = get(symbol, prop);
    if (prop == Q<"variable-documentation"> && nilp(tem)) {
      Value ind = indirect_variable(symbol);
      if (!nilp(ind)) tem = get(ind, prop);
    }
    if (tem == make_fixnum(0)) tem = Qnil;
    if (fixnump(tem) || (consp(tem) && fixnump(XCDR(tem)))) tem = get_doc_string(tem);
    else if (!stringp(tem)) tem = eval_form(tem, Qnil);
    if ((!raw || nilp(*raw)) && stringp(tem)) tem = funcall_lisp(Q<"substitute-command-keys">, {tem});
    return tem;
  });
  // doc.c Fsnarf_documentation: scan etc/DOC, attach offsets to subrs
  // (internal-subr-documentation) and bound variables (variable-documentation).
  DEFUN("Snarf-documentation", (Str filename) -> Value {
    std::string dir = sval(Q<"doc-directory">);
    std::string path = dir + std::string(filename->sv());
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) xsignal3(Qfile_missing, make_string_auto("Opening doc string file"),
                         make_string_auto(strerror(errno)), make_string_auto(path));
    std::string all;
    char buf[65536];
    for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) all.append(buf, size_t(n));
    close(fd);
    pdump_note_file(path);
    // Vbuild_files: the object files of this build (buildobj.h), used by
    // help-C-file-name to pick a primitive's source file. This is GNU
    // Emacs's list for an X/GTK build, whose etc/DOC we read.
    if (nilp(find_symbol_value(Q<"build-files">))) {
      static const char* const buildobj[] = {
          "dispnew.o", "frame.o", "scroll.o", "xdisp.o", "menu.o", "xmenu.o", "window.o", "charset.o",
          "coding.o", "category.o", "ccl.o", "character.o", "chartab.o", "bidi.o", "cm.o", "term.o",
          "terminal.o", "xfaces.o", "xterm.o", "xfns.o", "xselect.o", "xrdb.o", "xsmfns.o", "xsettings.o",
          "gtkutil.o", "emacsgtkfixed.o", "dbusbind.o", "emacs.o", "keyboard.o", "macros.o", "keymap.o",
          "sysdep.o", "bignum.o", "buffer.o", "filelock.o", "insdel.o", "marker.o", "minibuf.o", "fileio.o",
          "dired.o", "cmds.o", "casetab.o", "casefiddle.o", "indent.o", "search.o", "regex-emacs.o",
          "undo.o", "alloc.o", "pdumper.o", "data.o", "doc.o", "editfns.o", "callint.o", "eval.o",
          "floatfns.o", "fns.o", "sort.o", "font.o", "print.o", "lread.o", "emacs-module.o", "syntax.o",
          "bytecode.o", "comp.o", "dynlib.o", "process.o", "gnutls.o", "callproc.o", "region-cache.o",
          "sound.o", "timefns.o", "atimer.o", "doprnt.o", "intervals.o", "textprop.o", "composite.o",
          "xml.o", "lcms.o", "inotify.o", "profiler.o", "decompress.o", "thread.o", "systhread.o",
          "sqlite.o", "treesit.o", "itree.o", "json.o", "xfont.o", "ftfont.o", "ftcrfont.o", "hbfont.o",
          "fontset.o", "fringe.o", "image.o", "textconv.o", "xgselect.o", "terminfo.o"};
      Value files = Qnil;
      for (int i = int(std::size(buildobj)); --i >= 0;) files = cons(make_string_auto(buildobj[i]), files);
      set_internal(Q<"build-files">, files);
    }
    set_internal(Q<"internal-doc-file-name">, filename.value());
    Value delayed = find_symbol_value(Q<"custom-delayed-init-variables">);
    if (!consp(delayed)) delayed = Qnil;
    for (size_t p = all.find('\037'); p != std::string::npos; p = all.find('\037', p + 1)) {
      size_t nl = all.find('\n', p);
      if (nl == std::string::npos) break;
      if (p + 2 > nl) continue;
      char kind = all[p + 1];
      std::string name = all.substr(p + 2, nl - p - 2);
      bool skip = all.compare(nl, 5, "\nSKIP") == 0;
      int64_t pos = int64_t(nl + 1);
      Value sym = funcall_lisp(Q<"intern-soft">, {make_string_auto(name)});
      if (!symbolp(sym) || nilp(sym) || skip) continue;
      if (kind == 'V') {
        bool bound = !(find_symbol_value(sym) == Qunbound) || !nilp(memq_value(sym, delayed));
        if (bound) put(sym, Q<"variable-documentation">, make_fixnum(pos));
      } else if (kind == 'F') {
        Value fun = xsymbol(sym)->function;
        if (subrp(fun)) subr_docs[xsubr(fun)] = pos;
        else if (!nilp(fun) && nilp(get(sym, Qfunction_documentation))) {
          // Preloaded Lisp functions keep their own (FILE . POS) docs.
        }
      }
    }
    return Qnil;
  });
}

}  // namespace el
