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
codebase-memory-mcp cli index_repository --repo-path D:/UnrealEngine --name ue
codebase-memory-mcp find_symbol TaskGr --project ue
codebase-memory-mcp cli find_references --project ue --name UWorld::GetTimerManager --relation callers
```

To connect an agent, register the exe as a stdio MCP server without
arguments, for example `claude mcp add codebase-memory -- C:\path\to\codebase-memory-mcp.exe`.

| Tool | C, C++ | C#, Rust | Purpose |
|---|---|---|---|
| `index_repository`, `index_status`, `check_index_coverage` | yes | yes | build the index, see its state and what was not read |
| `find_symbol` | yes | | find a symbol by a part of its name |
| `find_references` | yes | callers, callees | who calls, uses or overrides a symbol, what a function calls |
| `get_code_snippet`, `get_file_outline` | yes | yes | read a symbol, list the symbols of a file |
| `search_graph` | patterns, labels, files | also degree, relations, full text | lists of symbols |
| `trace_path` | answered by `find_references` | yes | callers, callees and data flow |
| `list_projects`, `delete_project` | yes | yes | manage the indexes |

`project` can be left out in `find_symbol`, `find_references`, `get_code_snippet`, `get_file_outline`, `search_graph` and
`trace_path` when the server runs in the folder of the project or there is only one.

For C# and Rust `trace_path` names under `callers_uncertain` and `callees_uncertain` what was only guessed by its name, and
says under `callers_incomplete` and `callees_incomplete` that calls exist whose target could not be found out.

### find_symbol

It takes any part of a name (`TaskGr`), an abbreviation (`gtwrld`), a scope (`UWorld::Tick`, `UWorld::` for all members) or
several words, and filters by `--kind`, `--path` and `--limit`. Case does not matter, for Cyrillic and Latin-1 letters
either. Of equal names the public one in a header comes first; private helpers, code for other platforms than Windows and
third-party code follow. The names also come from Objective-C (`.m`, `.mm`) and ISPC (`.ispc`, `.isph`) files.

### find_references

```
target: "UWorld::GetTimerManager method Engine/Source/Runtime/Engine/Private/World.cpp:8177"
relation: callers
total: 359
exact: 359
unresolved: 0
declarations: 2
not_it: "276 places: other symbols"
shown: "1-100 of 359"
next_offset: 100
[exact]
Engine/Plugins/AI/VersePerception/Source/VersePerception/Private/SightProxyRegistry.cpp
  224 USightProxyRegistry::Deinitialize
  339 USightProxyRegistry::EnsurePruneTimer
```

| Option | Meaning |
|---|---|
| `name` | `UWorld::Tick`, `Tick`, `::Tick` (only at file level) or `World.cpp:8177`: the symbol at this line, else the one around it; of several on the line the one that has the others in it, a namespace only if it is alone there (`same_line` names them). If several symbols have the name, see below. An operator is asked for with its class, `FGuid::operator==`, or with a type of its parameters: `FArchive::operator<<(FName)`. |
| `relation` | `uses` (default): all places. `writes`: only those that assign the field or variable, see below. `callers`: only calls. `callees`: what a function calls. `overrides`: functions of derived classes that override it, that is, what may run behind a virtual call. `overridden`: those of base classes. |
| `depth` | 1 to 3 levels of `callers` or `callees`. |
| `kind`, `path` | only symbols of this kind; only places below this folder or in this file |
| `code` | adds the line of code |
| `unresolved` | lists the places whose meaning is not known, with the reason; also those of a name that nothing declares. Otherwise they are only counted. |
| `limit`, `offset` | 100 places at a time |

**What the numbers mean.** `total` is the sum of four, which are also the sections of the list:

- `exact`: the place means this symbol.
- `through_base`: a virtual call that names the function of a base class and may arrive in the one asked for.
- `likely`: there were several candidates and the best was taken, or the header is not seen from there. In the lists of
  `callees` and of chains such a line starts with `~`. Of a class that a file only declares (`class AActor;`) and that is
  defined several times in the tree, the definition counts that all files with this header see through their `#include`,
  or half of them if the others see none. If that does not decide it, the place is `likely`: the definition that more of
  these files see, then the nearest one in the folders, unless eight times as many files see another one.
- `unresolved`: it may mean the symbol or not; `why_unresolved` says why that is not known.

**What a file sees.** Its own `#include` lines, and in Unreal Engine the headers that the build puts in front of every C++
source of a module without one: `PrivatePCHHeaderFile` and `ForceIncludeFiles` in its `*.Build.cs`, also without a
`.uproject`. They count for the headers of the module, too, because those are only compiled behind them, but not for other
modules that include such a header, and not for `.c` files. If the `*.Build.cs` sets them under a condition, what they
declare is `likely`. Of a shared precompiled header of the engine nothing is known. A name that is written with its scope
(`MyGame::Instance`) and that exactly one file of the index declares, is `likely` that one, even if no `#include` leads
there; not in third-party code.

What is not in `total`: `declarations` of the symbol itself, `only_as_text` (a macro only makes a string of the name), and
`not_it`: places that mean other symbols of the name, words in `UPROPERTY(...)` and other annotations, local names
(variables, parameters), or members that a macro or the header tool makes and the index has no symbol for, each with its
number.

A macro can make several names of one: `SLATE_ATTRIBUTE(FText, Text)` declares `_Text` and `Text_Lambda`, too. The places of
all of them are places of `Text`; if one of the others was asked for, `asked_for` says so.

**Who writes a value.** `writes` lists `x = 1`, `x += 1`, `x >>= 1`, `++x`, `x[0] = 1`, `{.x = 1}`, the member in front of a
constructor's body (`: Count(Count)`, also behind `SLATE_BEGIN_ARGS(...)`), and `MACRO(x)` if the text of the macro
assigns to this argument, as `COMPARE_ASSIGN_AND_MARK_PROPERTY_DIRTY` does; `SAssignNew(x, SType)` counts, too. `*x = 1`
changes something else. Not in the list, but counted under `incomplete`: places that hand the value to a reference, a
pointer or a function that may change it (`&x`, `T &r = x`, `Fill(x)`, `Ar << x`), and those that change a member of it or
call a function of it that is not `const` (`x.y = 1`, `x.Add(1)`). Nothing names the value when the whole object is copied,
loaded or replicated. Unresolved places are only listed if they could write the value; `not_counted` has the number of
the others.

A list gives the fields of a class their values by position, without a name: `T{a, b}`, `Add({a, b})`, `return {a, b}`,
`const T Table[] = {{a, b}}`, `T Name(a, b)`. `writes` finds these places, too, for a class without a constructor, private
fields and virtual functions: base classes first, then the fields in their order, also if inner braces are left out. The
line is that of the value. Lists in containers count, also nested ones and those behind an alias, `Insert({a, b}, i)` and
`push_back({a, b})`. Where a condition of the preprocessor that nobody knows, or a value of unknown type, stands in front
of the field, or the file does not see the header (`.inl`, `.c` files that another file includes), the place is `likely`;
how many lists have a type that could not be worked out stands under `incomplete`. A class in a switched-off `#if` gets
its fields from the same branch. Values that a template hands on (`Emplace(a, b)`) are not found. `uses` does not have
these places, because it lists names, and says so.

**Who creates an object.** `callers` of a class lists the places that create one: `T Name(1)`, `T{1}`, `new T`,
`T Name = {1}`, `MakeShared<T, ESPMode::ThreadSafe>()`, `MakeRefCount<T>()`, `Variant.Emplace<T>()`, `TInPlaceType<T>()`, `NewObject<T>()`,
`CreateDefaultSubobject<T>()`, `SpawnActor<T>()`. A function template of the project counts, too, as `likely`, if its text
has `new T` or one of those with its own argument, itself or through others of its file (`Scheduler.AddTask<T>()`). If it is
not known which function is called, `incomplete` has the number of such places. `callers` of the constructor has the same places;
those where the class is known but not which of its constructors runs are counted under `incomplete`. For `NewObject<T>()`
and the like the one with an `FObjectInitializer`, or without parameters, is `likely`. An object made from
`T::StaticClass()` in a template is not found.

**Widgets.** `SNew(SType)`, `SAssignNew(Field, SType)` and `SArgumentNew(Args, SType)` are calls of `SType::Construct`, also
for a class that inherits it, and chains go through them in both directions.

**Virtual functions.** A call through a derived class counts for the override there. So `uses` and `callers` say how many
`overrides` there are: who changes the signature has to ask for them, too. If a class has a function that would fit, but
one of its base classes is not in the index, `overrides` counts it under `incomplete`: that happens when the plugin with the
base class is not indexed.

**Several symbols with one name.** The places of all of them are counted, but only those that are certain decide: a place
that is `likely` has no vote. If 90 % of them mean one symbol, or half of them the one at file level, and the others have
not more likely places than that one has certain ones, it is answered, and `same_name` names the largest others with their
numbers. Else nothing is answered: `ambiguous`, `places`, `likely` and `unresolved` give the totals, `not_counted` the
places that belong to no symbol (local names, members that macros make), `candidates` the largest symbols, at most ten,
each with its `places` and those that are only `likely`, and `others` the rest as a sum. `unresolved=true` then adds the
unresolved places (`unresolved_places` in JSON). Several can even have the same full name: `file:line` tells them apart, or
`path=<folder>`, with which only places in this folder count. The clock plays no part in the choice, and the following
pages (`offset`) keep to the symbol of the first one. If C# or Rust has the name, too, `csharp_rust` says where;
`trace_path` and `get_code_snippet` do the same the other way round.

A name that every file defines for itself (`LOCTEXT_NAMESPACE`, 12,744 times) has no answer for all of them: the answer
says so, and `path=<file>` asks for the one of a file.

**Names without a declaration.** `ENGINE_API` is declared nowhere: the build defines it. Other names a macro puts together
from pieces. Then `undeclared` says how often and in how many files the name is written, and `unresolved=true` lists the
places. Only a name that is written nowhere "is not in the index". If the name is declared, but in another scope or as
something else, the answer names these declarations.

Classes inside of a function are in the index, with their members, as `Function::FLocal`; enumerations, aliases and
classes without a name in there are not. A pure word of the language (`nullptr`, `bool`) that some library defines as a
macro is only found as that macro.

**Time.** One call takes a minute at most, all its parts and an update of the index before it included (only an update that
takes longer is not cut off); what is missing then is said under `incomplete`, and if nothing was found by then, that is an
error and not "none". The same holds for memory: a question stops when it has taken 2 GB. A cancelled call ends at once and
gets no answer, also one that still waits for its turn. When the client closes the input, answers that are not ready
within a second are dropped, and the server ends within a few seconds. Questions about operators are the slow ones,
1 to 7 seconds in the whole engine, because the sign has to be looked at in every file.

`224,230(write),241x2`: the lines in one function; line 230 writes the value, line 241 has two places. An answer always
says how many places there are, what was cut off and what it may lack (`incomplete`). Never visible: Blueprints and other
assets, calls by name through reflection, code that the build generates.

### Changed files

A question about C and C++ is answered for the files as they are at that moment; nobody has to call `index_repository`
again. The server lets Windows report changes below the root. If nothing relevant changed, that costs nothing; otherwise
the changed files are scanned first, about one second in a tree of the size of Unreal Engine. The first question after the start
of the server, and every call of the command line, lists the files once (0.5 seconds) because nobody knows what happened
before. If the index cannot be brought up to date, the answer says so (`outdated`) and since when.

- After a few changes the new version of the index stays in the memory of the server and nothing is written, because the
  whole file would have to be: 1.1 to 1.4 GB for Unreal Engine. It is written when more than 1/64 of the sources (in bytes,
  an edited file counts every time) has changed since, and by `index_repository`. Until then every server and every call of
  the command line scans the files that differ again, which takes a few hundredths of a second, and puts the index
  together, about half a second. Only what changes with an edit is kept in memory, 0.8 GB for the whole engine; tokens and lines of
  unchanged files are read from the file. A server without changes takes 1 to 1.5 GB, with changes 1.8 to 2.6 GB, and
  2.8 GB for a moment. `config set auto_update false` turns updates off; then only `index_repository` updates.
- A file or folder that cannot be read, for example because another program keeps it for itself, stays in the index as it
  was. Every answer names it under `outdated`, and every question tries again.
- Several servers can work on one project, each with its own version in memory. If one of them, or `index_repository` with
  other options, writes the index, the others compare it with the files before their next answer.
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
stages, or that is no text, is left out and named by `index_status`. Symbolic links and junctions are not followed: what is
only reachable through one is not indexed, and `warnings` counts them.

`codebase-memory-mcp symbols <files or @list>` prints what the scanner finds in single files, as TSV, without an index.

Settings: [docs/CONFIGURATION.md](docs/CONFIGURATION.md). Excluding files: [docs/cbmignore.md](docs/cbmignore.md).

### Visual Studio

`build.bat vsix` makes `build\vs\CodeBase.vsix`, an extension for Visual Studio 2022 and 2026 with the server inside: find a
symbol or a file while typing, methods of the file, header and source, references, go to definition, with the keys of
Visual Assist. If that is enabled the extension stays away. Keys, windows and tests: [vs/README.md](vs/README.md). What it asks the
server, for other editors, too: [docs/EDITOR.md](docs/EDITOR.md).

## License

MIT, see [LICENSE](LICENSE). Third-party code: [THIRD_PARTY.md](THIRD_PARTY.md).
