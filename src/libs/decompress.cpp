// libs/decompress.cpp — decompress.c: zlib-decompress-region.
// (zlib-available-p lives in prims/fns_extra.cpp; zlib is always linked.)
#include <climits>
#include <string>
#include <zlib.h>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"

namespace el {

EL_INIT(init_decompress) {
  DEFUN("zlib-decompress-region", (Value start, Value end, Opt<Value> allow_partial) -> Value {
    if (!nilp(funcall_lisp(Q<"symbol-value">, {Q<"enable-multibyte-characters">})))
      error("This function can be called only in unibyte buffers");
    Value s = funcall_lisp(Q<"min">, {start, end}), e = funcall_lisp(Q<"max">, {start, end});
    Value text = funcall_lisp(Q<"buffer-substring-no-properties">, {s, e});  // validates region
    std::string in(xstring(text)->sv()), out;
    z_stream stream{};
    if (inflateInit2(&stream, MAX_WBITS + 32) != Z_OK) return Qnil;
    size_t pos = 0;
    int status;
    char buf[16 * 1024];
    do {
      size_t avail_in = std::min<size_t>(in.size() - pos, UINT_MAX);
      stream.next_in = reinterpret_cast<Bytef*>(in.data() + pos);
      stream.avail_in = unsigned(avail_in);
      stream.next_out = reinterpret_cast<Bytef*>(buf);
      stream.avail_out = sizeof buf;
      status = inflate(&stream, Z_NO_FLUSH);
      pos += avail_in - stream.avail_in;
      out.append(buf, sizeof buf - stream.avail_out);
    } while (status == Z_OK);
    inflateEnd(&stream);
    Value ret = Qt;
    if (status != Z_STREAM_END) {
      if (allow_partial && !nilp(*allow_partial)) ret = make_integer(int64_t(in.size() - pos));
      else return Qnil;
    }
    Value old_pt = funcall_lisp(Q<"point">, {});
    funcall_lisp(Q<"delete-region">, {s, e});
    funcall_lisp(Q<"goto-char">, {s});
    funcall_lisp(Q<"insert">, {make_unibyte_string(out)});
    funcall_lisp(Q<"goto-char">, {funcall_lisp(Q<"min">, {old_pt, funcall_lisp(Q<"point-max">, {})})});
    return ret;
  });
}

}  // namespace el
