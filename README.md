# codebase-memory-mcp (Windows, C/C++ first)

An MCP server that lets AI agents find classes, functions, fields and macros in very large code bases and follow the
call graph between them. The main target is Unreal Engine. Languages: C, C++, C#, Rust.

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
codebase-memory-mcp cli index_repository --repo-path K:/UE6_Git --name ue6 --mode full
codebase-memory-mcp cli search_graph --project ue6 --query TaskGraph
```

`full` is the only mode that also collects macros. To connect an agent, register the exe as a stdio MCP server without
arguments, for example `claude mcp add codebase-memory -- K:\path\to\codebase-memory-mcp.exe`.

| Tool | Purpose |
|---|---|
| `index_repository`, `index_status`, `check_index_coverage` | build the index, see its state and what was not parsed |
| `search_graph` | find symbols by name |
| `get_code_snippet`, `get_file_outline` | read a symbol, list the symbols of a file |
| `trace_path` | callers and callees of a function |
| `list_projects`, `delete_project` | manage the indexes |

Settings: [docs/CONFIGURATION.md](docs/CONFIGURATION.md). Excluding files: [docs/cbmignore.md](docs/cbmignore.md).

## License

MIT, see [LICENSE](LICENSE). Third-party code: [THIRD_PARTY.md](THIRD_PARTY.md).
