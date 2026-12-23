# codebase-memory-mcp (Windows, C/C++ first)

An MCP server that lets AI agents find classes, functions, fields and macros in very large code bases and ask who calls,
uses or overrides them. The main target is Unreal Engine. Languages: C, C++, C#, Rust.

C and C++ have an index of their own: a scanner reads every file once and stores symbols and tokens in one memory-mapped
file. What a name means is worked out from the declarations around it when somebody asks. Unreal Engine 6 takes 3 to 5
seconds, a search about a millisecond, "who calls this" mostly under 50. C# and Rust have a call graph in SQLite, which is
built in the background behind that (about 20 seconds for the 8,000 files in Unreal Engine).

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
codebase-memory-mcp cli index_repository --repo-path K:/UE6_Git --name ue6
codebase-memory-mcp find_symbol TaskGr --project ue6
codebase-memory-mcp cli find_references --project ue6 --name UWorld::GetTimerManager --relation callers
```

To connect an agent, register the exe as a stdio MCP server without
arguments, for example `claude mcp add codebase-memory -- K:\path\to\codebase-memory-mcp.exe`.

| Tool | C, C++ | C#, Rust | Purpose |
|---|---|---|---|
| `index_repository`, `index_status`, `check_index_coverage` | yes | yes | build the index, see its state and what was not read |
| `find_symbol` | yes | | find a symbol by a part of its name |
| `find_references` | yes | callers, callees | who calls, uses or overrides a symbol, what a function calls |
| `get_code_snippet`, `get_file_outline` | yes | yes | read a symbol, list the symbols of a file |
| `search_graph` | patterns, labels, files | also degree, relations, full text | lists of symbols |
| `trace_path` | answered by `find_references` | yes | callers, callees and data flow |
| `list_projects`, `delete_project` | yes | yes | manage the indexes |

### find_symbol

It takes any part of a name (`TaskGr`), an abbreviation (`gtwrld`), a scope (`UWorld::Tick`, `UWorld::` for all members) or
several words, and filters by `--kind`, `--path` and `--limit`. Case does not matter, for Cyrillic and Latin-1 letters
either. Of equal names the public one in a header comes first; private helpers, code for other platforms than Windows and
third-party code follow. The names also come from Objective-C (`.m`, `.mm`) and ISPC (`.ispc`, `.isph`) files.

### find_references

```
target: "UWorld::GetTimerManager method Engine/Source/Runtime/Engine/Private/World.cpp:8177 (2 declarations)"
relation: callers
total: 264
exact: 262
unresolved: 2
why_unresolved: "2: the class has no such member"
shown: "1-100 of 262"
next_offset: 100
[exact]
Engine/Plugins/AI/VersePerception/Source/VersePerception/Private/SightProxyRegistry.cpp
  224 USightProxyRegistry::Deinitialize
  339 USightProxyRegistry::EnsurePruneTimer
```

| Option | Meaning |
|---|---|
| `name` | `UWorld::Tick`, `Tick`, `::Tick` (only at file level) or `World.cpp:8177`: the symbol at this line, else the one around it. If several symbols have the name and nearly all places mean one of them, that one is answered and `same_name` names others; else they are listed with their number of places instead of an answer. An operator can be asked for with a type of its parameters: `FArchive::operator<<(FName)`. |
| `relation` | `uses` (default): all places. `writes`: only those that assign the field or variable. `callers`: only calls. `callees`: what a function calls. `overrides`: functions of derived classes that override it, that is, what may run behind a virtual call. `overridden`: those of base classes. |
| `depth` | 1 to 3 levels of `callers` or `callees`. |
| `kind`, `path` | only symbols of this kind; only places below this folder |
| `code` | adds the line of code |
| `unresolved` | lists the places whose meaning is not certain, with the reason. Otherwise they are only counted. |
| `limit`, `offset` | 100 places at a time |

`224,230(write),241x2`: the lines in one function; line 230 writes the value, line 241 has two places. Places are `exact` or `through a base class` (a virtual call that names the function of a base class and may arrive in the
one asked for). `~` in front of a line: there were several candidates and the nearest was taken. An answer always says how
many places there are, what was cut off and what it may lack (`incomplete`). Never visible: Blueprints and other assets,
calls by name through reflection, code that the build generates.

### Changed files

A question about C and C++ is answered for the files as they are at that moment; nobody has to call `index_repository`
again. The server lets Windows report changes below the root. If nothing relevant changed, that costs nothing; otherwise
the changed files are scanned first, about one second in a tree of the size of Unreal Engine. The first question after the start
of the server, and every call of the command line, lists the files once (0.5 seconds) because nobody knows what happened
before. If the index cannot be brought up to date, the answer says so (`outdated`) and since when.

- Every such update writes the whole index again, 1.1 GB for Unreal Engine. It happens only when somebody asks after a change,
  never on each save. `config set auto_update false` turns it off; then only `index_repository` updates.
- A file counts as changed if its size, time of writing or time of change is another (NTFS keeps the latter even if a program
  sets the time of writing back). One kind of change stays unseen: a file with several hard links that was written through
  another link, because the folder entry keeps the old values. `index_repository --rescan true` scans everything.
- The graph of C# and Rust is brought up to date in the background when a question needs it and files have changed. The answer
  still comes from the graph as it was and says so.

### index_repository

| Option | Meaning |
|---|---|
| `mode` | C and C++ are always indexed completely. `full` (default): also a graph of all C# and Rust files. `moderate`, `fast`: a graph without tests, samples, documentation and the like. `symbols`: no graph. |
| `uproject` | Unreal Engine: the `.uproject` whose plugins are indexed. `auto` (default) takes the only game project in the tree, `none` indexes all plugins. |
| `third_party` | `used` (default): what the project uses; without a project everything but ISPC kernels. `all` or `none`. |
| `rescan` | `true`: scan all C and C++ files again, see above. |
| `name` | Name of the project; by default it is made from the path. |

In a session it returns when C and C++ are ready; `index_status` tells when the graph is done. On the command line it waits
for both. `uproject` and `third_party` are remembered per project and hold for both. A file that crashes or hangs one of the
stages, or that is no text, is left out and named by `index_status`.

`codebase-memory-mcp symbols <files or @list>` prints what the scanner finds in single files, as TSV, without an index.

Settings: [docs/CONFIGURATION.md](docs/CONFIGURATION.md). Excluding files: [docs/cbmignore.md](docs/cbmignore.md).

## License

MIT, see [LICENSE](LICENSE). Third-party code: [THIRD_PARTY.md](THIRD_PARTY.md).
