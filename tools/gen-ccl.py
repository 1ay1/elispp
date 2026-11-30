#!/usr/bin/env python3
# Generate the verbatim-driver section of src/libs/ccl.cpp from upstream ccl.c.
import re, sys

src = open(sys.argv[1] if len(sys.argv) > 1 else '/tmp/ccl.c').read().split('\n')
body = src[50:1874]          # lines 51..1874 (1-based): header layout, opcodes .. end of ccl_driver

out, skip, depth = [], [], 0
for line in body:
    s = line.strip()
    # Drop CCL_DEBUG-only code, keep the non-debug branches.
    if s.startswith('#ifdef CCL_DEBUG'):
        skip.append(True); continue
    if s.startswith('#ifndef CCL_DEBUG'):
        skip.append(False); continue
    if skip and s.startswith('#else'):
        skip[-1] = not skip[-1]; continue
    if skip and s.startswith('#endif'):
        skip.pop(); continue
    if skip and skip[-1]:
        continue
    # GCC analyzer pragma block (#if / pragma / #endif).
    if s.startswith('#if 13 <= __GNUC__'):
        skip.append(False); continue
    if s.startswith('# pragma GCC diagnostic'):
        continue
    out.append(line)

text = '\n'.join(out)
# The `#if 0 ... #else ... #endif' in the error handler: keep the #else branch.
text = re.sub(r'#if 0 /\* If the remaining bytes.*?#else\n(.*?)#endif\n', r'\1', text, flags=re.S)

# Hash table access (struct Lisp_Hash_Table is private to prims/hash.cpp).
text = text.replace('struct Lisp_Hash_Table *h;', 'Lisp_Object h;')
text = text.replace('XVECTOR (AREF (slot, 1))->contents', 'xvector (AREF (slot, 1))->items ()')
text = text.replace('XVECTOR (AREF (slot, 1))->contents', 'xvector (AREF (slot, 1))->items ()')
text = text.replace('make_int (', 'make_integer (')
text = re.sub(r'\bregister (?=int|Lisp_Object)', '', text)
text = text.replace('struct charset *charset;', 'Charset *charset;')
text = text.replace('FALLTHROUGH;', '[[fallthrough]];')

hdr = ('// libs/ccl_driver.inc -- GENERATED from GNU Emacs src/ccl.c (CCL opcodes,\n'
       '// macros and ccl_driver, verbatim minus CCL_DEBUG) by tools/gen-ccl.py;\n'
       '// included by libs/ccl.cpp, which supplies the Emacs API shim.\n\n')
sys.stdout.write(hdr + text + '\n')
