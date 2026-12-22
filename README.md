# codebase-memory-mcp (Windows, C/C++ first)

An MCP server that lets AI agents find classes, functions, fields and macros in very large code bases and follow the
call graph between them. The main target is Unreal Engine. Languages: C, C++, C#, Rust; names are found in C and C++.

An index is built in two stages. The names come first: an own scanner reads every C and C++ file once, Unreal Engine
takes seconds, and `find_symbol` answers from then on in about a millisecond. The call graph follows; it takes minutes.

A private fork of [DeusData/codebase-memory-mcp](https://github.com/DeusData/codebase-memory-mcp), cut down and reworked;
it is not kept in sync with the original. Windows only.

## Build

You need Visual Studio 2022 or newer with the components "Desktop development with C++" and "C++ Clang tools for
Windows". CMake and Ninja are the ones on `PATH` or those shipped with Visual Studio.

```bat
build.bat
```

The result is `build\release\codebase-memory-mcp.exe`, a single file without dependencies.

`build.bat test` builds and runs the tests; `build.bat test mcp watcher` runs only these suites, or single tests, with all
their output. `git` must be on `PATH`.

## Use

Index a project once, then ask:

```bat
codebase-memory-mcp cli index_repository --repo-path K:/UE6_Git --name ue6 --mode symbols
codebase-memory-mcp find_symbol TaskGr --project ue6
```

`find_symbol` takes any part of a name (`TaskGr`), an abbreviation (`gtwrld`), a scope (`UWorld::Tick`, `UWorld::` for
all members) or several words, and filters by `--kind`, `--path` and `--limit`.

| Option of `index_repository` | Meaning |
|---|---|
| `mode` | `symbols`: names only. `full` (default): names, then the graph with macros. `moderate`, `fast`: a graph of fewer files without macros. |
| `uproject` | Unreal Engine: the `.uproject` whose plugins are indexed. `auto` (default) takes the only game project in the tree, `none` indexes all plugins. |
| `third_party` | `used` (default): what the project uses; without a project everything. `all` or `none`. |

`uproject` and `third_party` are remembered per project and hold for both stages. Only changed files are scanned again.
A file that crashes or hangs one of the stages is left out and named in the answer.

`codebase-memory-mcp symbols <files or @list>` prints what the scanner finds in single files, as TSV, without an index.

To connect an agent, register the exe as a stdio MCP server without
arguments, for example `claude mcp add codebase-memory -- K:\path\to\codebase-memory-mcp.exe`.

| Tool | Purpose |
|---|---|
| `index_repository`, `index_status`, `check_index_coverage` | build the index, see its state and what was not parsed |
| `find_symbol` | find a symbol by a part of its name |
| `search_graph` | filter the graph: labels, degree, relations, regular expressions |
| `get_code_snippet`, `get_file_outline` | read a symbol, list the symbols of a file |
| `trace_path` | callers and callees of a function |
| `list_projects`, `delete_project` | manage the indexes |

Settings: [docs/CONFIGURATION.md](docs/CONFIGURATION.md). Excluding files: [docs/cbmignore.md](docs/cbmignore.md).

## License

MIT, see [LICENSE](LICENSE). Third-party code: [THIRD_PARTY.md](THIRD_PARTY.md).
