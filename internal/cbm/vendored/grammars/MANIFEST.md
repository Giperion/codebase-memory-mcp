# Vendored tree-sitter Grammar Manifest

Origin and version of the tree-sitter grammars in this directory and of the
runtime in `../ts_runtime`. When re-vendoring, update the pinned commit here.

## Grammars

Each directory holds the generated `parser.c`, the external `scanner.c` where the
grammar has one, the `tree_sitter/` headers and the upstream `LICENSE`. No local
source patches.

| grammar | ABI | version | upstream repo | pinned commit | licence |
|---|:---:|---|---|---|---|
| c | 15 | v0.24.1 | [tree-sitter/tree-sitter-c](https://github.com/tree-sitter/tree-sitter-c) | `ae19b676b13b` | MIT, (c) 2014 Max Brunsfeld |
| cpp | 15 | v0.23.4 | [tree-sitter/tree-sitter-cpp](https://github.com/tree-sitter/tree-sitter-cpp) | `8b5b49eb196b` | MIT, (c) 2014 Max Brunsfeld |
| c_sharp | 15 | v0.23.5 | [tree-sitter/tree-sitter-c-sharp](https://github.com/tree-sitter/tree-sitter-c-sharp) | `cac6d5fb595f5811a076336682d5d595ac1c9e85` | MIT, (c) 2014-2023 Max Brunsfeld, Damien Guard, Amaan Qureshi and contributors |
| rust | 15 | v0.24.1 | [tree-sitter/tree-sitter-rust](https://github.com/tree-sitter/tree-sitter-rust) | `77a3747266f4` | MIT, (c) 2017 Maxim Sokolov |

ABI and version are read from each `parser.c` (`LANGUAGE_VERSION`, `.metadata`).
The pins of `c`, `cpp` and `rust` match both nvim-treesitter and Helix; `c_sharp`
is the upstream release tag. The runtime accepts ABI 13 to 15: a grammar with a
newer ABI needs a runtime upgrade first.

## Runtime

`../ts_runtime`: [tree-sitter/tree-sitter](https://github.com/tree-sitter/tree-sitter)
v0.26.0, MIT, (c) 2018 Max Brunsfeld. The upstream commit was not recorded when it
was vendored.

Local patch, marked `CBM patch` in the source: `src/stack.c`,
`stack_node_add_link`, bounds the recursive ambiguity merge at
`CBM_TS_STACK_MERGE_MAX_DEPTH` (#913), or deeply nested ambiguous input overflows
the native stack during parsing. Re-apply it on a runtime upgrade.
