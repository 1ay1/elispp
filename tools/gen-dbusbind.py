#!/usr/bin/env python3
# Generate src/libs/dbusbind_driver.inc from GNU Emacs src/dbusbind.c:
# everything from the bus/fd registries through xd_read_queued_messages,
# verbatim except for CCL-style mechanical C++ fixes, plus Qfoo macros
# derived from syms_of_dbusbind's DEFSYMs. libs/dbusbind.cpp supplies the
# Emacs-API shim, the Lisp registrations and syms_of_dbusbind.
import re, sys

src = open(sys.argv[1] if len(sys.argv) > 1 else '/tmp/dbusbind.c').read()
lines = src.split('\n')
start = next(i for i, l in enumerate(lines) if l.startswith('static Lisp_Object xd_registered_buses'))
start = next(i for i in range(start, -1, -1) if lines[i].startswith('/* Alist of D-Bus buses'))
end = next(i for i, l in enumerate(lines) if l.startswith('init_dbusbind (void)'))
end -= 1  # the `void' line
body = lines[start:end]

# Keep the !DBUS_DEBUG branch of the debug macros.
out, skip = [], []
for l in body:
    s = l.strip()
    if s.startswith('#ifdef DBUS_DEBUG'):
        skip.append(True); continue
    if skip and (s.startswith('#else')):
        skip[-1] = not skip[-1]; continue
    if skip and s.startswith('#endif'):
        skip.pop(); continue
    if skip and skip[-1]:
        continue
    out.append(l)
text = '\n'.join(out)

# C++: `private' is a keyword; void* needs explicit casts.
text = re.sub(r'\bprivate\b', 'private_', text)
text = text.replace('refcount = (void *) &connection;', 'refcount = (ptrdiff_t *) (void *) &connection;')
text = text.replace('refcount =  (void *) *refcount;', 'refcount = (ptrdiff_t *) *(void **) refcount;')

# String literal concatenation with macros needs spaces in C++.
text = re.sub(r'"(PRIdMAX|PRIuMAX|pD)"', r'" \1 "', text)
text = re.sub(r'"(PRIdMAX|PRIuMAX)\b', r'" \1', text)
text = text.replace('return xmint_pointer (bus);', 'return (DBusConnection *) xmint_pointer (bus);')
text = text.replace('timeout = min (XFIXNAT (args[count+1]), INT_MAX);', 'timeout = min (XFIXNAT (args[count+1]), (EMACS_INT) INT_MAX);')

syms = re.findall(r'DEFSYM \((Q\w+), "([^"]+)"\)', src)
hdr = ['// libs/dbusbind_driver.inc -- GENERATED from GNU Emacs src/dbusbind.c by',
       '// tools/gen-dbusbind.py; included by libs/dbusbind.cpp (the API shim).', '']
for name, lisp in syms:
    hdr.append(f'#define {name} Q<"{lisp}">')
sys.stdout.write('\n'.join(hdr) + '\n\n' + text + '\n')
