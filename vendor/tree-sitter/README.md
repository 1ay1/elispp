tree-sitter 0.26.9 (`lib/` of https://github.com/tree-sitter/tree-sitter, MIT), with these changes:

- `src/share.c`, `ts_tree_shared_copy` in `include/tree_sitter/api.h`: a tree with each
  distinct subtree in it once (SQLite's 9 MB of C: 142 MB of nodes, 55 MB so).
- `src/node.c`, `src/query.c`: a node is the same as another if it is at the same place too,
  for its address may be that of its double.
- `src/subtree.h`, `src/subtree.c`: a parent node is without the 8 bytes only a leaf uses.
- Left out: the WebAssembly headers, and everything beside the library.

To update: copy `lib/src` and `lib/include` over these, and make the changes again (each is marked `elispp`).
