# `.cbmignore` — Excluding Files from Indexing

`.cbmignore` is a project-specific ignore file that controls which files the
indexer sees. It uses gitignore-style syntax and is read from the **root of
the indexed directory** (`<repo>/.cbmignore`). Nested `.cbmignore` files in
subdirectories are not read.

It applies at **file discovery time** — the directory walk that selects files
for parsing. Every indexing path uses the same discovery: the initial
`index_repository`, manual re-indexing, and background auto-sync. A path
matched by `.cbmignore` never enters an index. For C and C++ a change of
`.cbmignore` takes effect with the next question, for C# and Rust with the next
update of their graph.

Unlike `.gitignore`, it has no effect on git itself — it only shapes what the
indexer sees. Commit it to share indexing excludes with your team, or list it
in `.gitignore` to keep personal excludes untracked.

The index of C and C++ and the graph of C# and Rust follow the same rules.

To verify it works: directory subtrees skipped during discovery are reported
by `index_status` with `diagnostics=summary` under `not_indexed`, and on the command
line in the `index_repository` response under `excluded`
(`{"dirs": [up to 25 paths], "count": <total>, "truncated": <bool>}`).

## Syntax

One pattern per line. Blank lines are ignored, lines starting with `#` are
comments, and trailing whitespace is trimmed.

| Feature | Meaning |
|---|---|
| `*` | matches any run of characters, except `/` |
| `?` | matches exactly one character, except `/` |
| `**` | matches across directory boundaries (`**/name`, `dir/**`, `a/**/b`) when it is a whole path component; elsewhere (`src/**.c`) it acts like `*` |
| `[abc]`, `[a-z]` | character classes; `[!a-z]` / `[^a-z]` negate the class |
| trailing `/` | pattern matches **directories only** |
| `/` anywhere else | anchors the pattern to the repo root |
| no `/` in pattern | matches the file/directory name at **any depth** |
| `\` | takes the next character literally (`\#notes`, `\[draft\]`); `\ ` keeps a trailing space |
| leading `!` | negation — re-includes a previously matched path; the **last matching pattern wins** |

Examples:

```gitignore
# Generated protobuf output, anywhere in the tree
*.pb.cc

# A specific top-level directory (leading / anchors to the repo root)
/third_party/

# Any directory named "snapshots", at any depth (trailing / = directories only)
snapshots/

# Everything under any fixtures directory
**/fixtures/**

# Anchored glob: generated clients for any single-character API version
/api/v?/generated/

# Character class: yearly log folders 2020-2029
/logs/202[0-9]/

# Ignore all C sources, but keep one (negation — last match wins)
*.c
!main.c
```

## Order of the rules

For a folder, the first rule that applies decides:

1. `.git` is never read.
2. `.cbmignore`: a match leaves the folder out, a negated match (`!Saved/`) brings it back, whatever
   the rules below say.
3. Folders of tools: names that start with a dot, `node_modules`, `__pycache__`, `CMakeFiles` ...
4. Output of a build: `Intermediate`, `Binaries`, `Saved` and `DerivedDataCache` (below a folder
   `Source` or `src` only beside a `.uproject` or `.uplugin`), `obj` and `bin` beside a `.csproj`,
   `target` beside a `Cargo.toml`.
5. `.gitignore`, outside Unreal Engine trees only: that of the engine hides game projects and
   downloaded sources. The answer of `index_repository` names what it left out under `warnings`.

Plugins and third-party code that the chosen Unreal project does not use are left out afterwards,
see `uproject` and `third_party` in the [README](../README.md); a folder brought back by rule 2 stays.

A file is left out when `.cbmignore` matches it or when its name says that it is generated
(`*.generated.h`, `*.gen.cpp`, `*.g.cs` ...). A `.gitignore` rule for single files has no effect. The modes
`moderate` and `fast` leave more files out of the graph (`docs`, `examples`, `testdata` ...), not out
of the index of C and C++. Links are not followed.

Within `.cbmignore` the last matching pattern wins, so `!pattern` brings back something an earlier
line excluded. A file whose folder is left out cannot be brought back; negate the folder.
