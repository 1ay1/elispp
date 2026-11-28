// libs/xml.cpp — xml.c: libxml-parse-html-region, libxml-parse-xml-region.
#include <string>
#include "libs/libobj.hpp"
#include "prims/defun.hpp"
#if ELISPP_HAVE_LIBXML2
#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#endif

namespace el {

namespace {
#if ELISPP_HAVE_LIBXML2
Value intern_c(const xmlChar* s) { return funcall_lisp(Q<"intern">, {make_string_auto((const char*)s)}); }

Value make_dom(xmlNode* node) {
  if (node->type == XML_ELEMENT_NODE) {
    Value result = list1(intern_c(node->name));
    Value plist = Qnil;
    for (xmlAttr* p = node->properties; p; p = p->next) {
      const char* content = "";
      if (p->children && p->children->content) content = (const char*)p->children->content;
      plist = cons(cons(intern_c(p->name), make_string_auto(content)), plist);
    }
    result = cons(nreverse_list(plist), result);
    for (xmlNode* c = node->children; c; c = c->next) result = cons(make_dom(c), result);
    return nreverse_list(result);
  } else if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
    return node->content ? make_string_auto((const char*)node->content) : Qnil;
  } else if (node->type == XML_COMMENT_NODE) {
    return node->content ? list3(Q<"comment">, Qnil, make_string_auto((const char*)node->content)) : Qnil;
  }
  return Qnil;
}

Value parse_region(Opt<Value> s, Opt<Value> e, Opt<Value> base, Opt<Value> discard, bool htmlp) {
  Value start = s && !nilp(*s) ? *s : funcall_lisp(Q<"point-min">, {});
  Value end = e && !nilp(*e) ? *e : funcall_lisp(Q<"point-max">, {});
  Value text = funcall_lisp(Q<"buffer-substring-no-properties">, {start, end});
  std::string buf(xstring(text)->sv());
  if (xstring(text)->multibyte())
    buf = std::string(xstring(funcall_lisp(Q<"encode-coding-string">, {text, Q<"utf-8-emacs">, Qt}))->sv());
  std::string burl;
  if (base && !nilp(*base)) {
    check_string(*base);
    burl = std::string(xstring(*base)->sv());
  }
  xmlDoc* doc;
  if (htmlp)
    doc = htmlReadMemory(buf.data(), int(buf.size()), burl.c_str(), "utf-8",
                         HTML_PARSE_RECOVER | HTML_PARSE_NONET | HTML_PARSE_NOWARNING | HTML_PARSE_NOERROR |
                             HTML_PARSE_NOBLANKS);
  else
    doc = xmlReadMemory(buf.data(), int(buf.size()), burl.c_str(), "utf-8",
                        XML_PARSE_NONET | XML_PARSE_NOWARNING | XML_PARSE_NOBLANKS | XML_PARSE_NOERROR);
  Value result = Qnil;
  if (doc) {
    Value r = Qnil;
    if (!discard || nilp(*discard)) {
      for (xmlNode* n = doc->children; n; n = n->next) {
        if (!nilp(r)) result = cons(r, result);
        r = make_dom(n);
      }
    }
    if (nilp(result)) {
      if (xmlNode* node = xmlDocGetRootElement(doc)) result = make_dom(node);
    } else
      result = cons(Q<"top">, cons(Qnil, nreverse_list(cons(r, result))));
    xmlFreeDoc(doc);
  }
  return result;
}
#endif
}  // namespace

EL_INIT(init_xml) {
  DEFUN("libxml-available-p", () -> bool { return ELISPP_HAVE_LIBXML2; });
#if ELISPP_HAVE_LIBXML2
  DEFUN("libxml-parse-html-region", (Opt<Value> s, Opt<Value> e, Opt<Value> b, Opt<Value> d) -> Value {
    return parse_region(s, e, b, d, true);
  });
  DEFUN("libxml-parse-xml-region", (Opt<Value> s, Opt<Value> e, Opt<Value> b, Opt<Value> d) -> Value {
    return parse_region(s, e, b, d, false);
  });
#endif
}

}  // namespace el
