# Protocol for editors

What the Visual Studio extension (`vs/`) asks the server. The same process, the same stdio connection as for agents, but
methods of their own: `tools/list` does not show them, and their answers are plain JSON objects without the `content`
wrapper of the tools. C and C++ only; `editor/files` also knows other files of the project.

## Connection

- Start `codebase-memory-mcp.exe` without arguments. The folder of the index is `CBM_CACHE_DIR` in its environment, else
  `%USERPROFILE%\.cache\codebase-memory-mcp`. It logs to stderr: read that, or the pipe fills up and the server stops.
- One message per line, UTF-8 without a byte order mark, JSON-RPC 2.0. `Content-Length` framing works, too; an answer comes
  in the framing of its request.
- First `initialize` with `{"protocolVersion":"2024-11-05","capabilities":{}}`, then `editor/open`.
- Requests are answered one after the other. To cancel one, whether it runs or waits, send the notification
  `notifications/cancelled` with `{"requestId": <id>}`: **a cancelled request gets no answer**, so the client has to finish
  it by itself. An answer that was on its way already may still come; drop answers with unknown ids.
- `ping` is answered at once, also while a long question runs.
- Close stdin to end the server. It ends within a few seconds.
- The first server of another build of the program scans all files once more (UE: 3 to 5 seconds): it may see more in
  them. So do not let two builds take turns on one index.

Errors are JSON-RPC errors `{"code", "message"}`; the message is English.

| Code | Meaning |
|---|---|
| -32602 | a parameter is missing or wrong |
| -32001 | no project was found, or it has no index yet: `editor/index` builds it |
| -32002 | no answer: out of time (a minute), out of memory, a file that cannot be read |

## What all methods share

**Paths** in answers are relative to `root`, with `/`. In questions they may be absolute, with any slashes and case. A file
outside of `root` is given back as it came.

**Positions.** `line` counts from 1. `column` counts from 1 in UTF-16 units, so it is the position in the line of a
Visual Studio buffer plus 1 (a tab is one). `length` is in UTF-16 units as well. `column` 0 means that it is not known,
because the file cannot be read or has changed since.

**`project`**: the name of the project. Not needed after `editor/open`: then the one found there is meant.

**`wait`**: `true` (default) brings the index up to date before the question is answered. Without changes that costs nothing,
after a saved file about a second in Unreal Engine, and about half a second at the first question. `false` never waits: the
answer comes from the version that is there, the update runs in the background, and as long as it is not finished answers
have `"stale": true`. Use `false` for lists that follow the typing, and ask again when `editor/state` says `ready`.
`editor/outline` reads the file itself and never waits.

**`outdated`** (text): the index could not be brought up to date, and why. Rare: show it.

**`text`**: the whole text of the file in the editor, if it is not saved. See "Files that are not saved".

A **symbol** is an object:

```json
{"name":"Tick","scope":"AActor","kind":"method","path":"Engine/Source/Runtime/Engine/Private/Actor.cpp","line":1467,
 "end_line":1544,"flags":["definition","virtual"]}
```

`kind`: `namespace`, `class`, `struct`, `union`, `interface`, `enum`, `enum_member`, `function`, `method`, `field`,
`property`, `variable`, `alias`, `delegate`, `macro`, `test`. `flags`, any of: `definition`, `forward` (`class AActor;`),
`macro` (its name comes from a macro call), `reflected` (`UCLASS`, `UPROPERTY` ...), `deprecated`, `static`, `virtual`,
`template`, `non-public`. Some answers add `column`, `length`, `params` (`"(float DeltaSeconds)"`, blanks made one) and
`code` (the line of the source without the blanks around it, at most 400 bytes; it starts at `code_column`).

## editor/open

`{"path": "D:/UnrealEngine/UE6.sln"}`: a file or folder, usually that of the solution. Takes the project whose root contains it,
the innermost one if there are several, and keeps it for later requests. `{"project": "ue"}` takes one by name. Also starts
the check for changes in the background. The answer is that of `editor/state`; if no index contains the path:

```json
{"state":"missing","projects":[{"name":"ue","root":"D:/UnrealEngine"}]}
```

## editor/state

Without parameters. Cheap; ask once a second while something is going on.

```json
{"project":"ue","root":"D:/UnrealEngine","state":"ready","files":126867,"symbols":5073213,
 "uproject":"D:/UnrealEngine/MyGame/MyGame.uproject","indexed_at":"2026-12-24T03:59:01Z"}
```

| `state` | |
|---|---|
| `missing` | no index, and none is being built |
| `indexing` | `editor/index` runs, since `elapsed_ms`. If there was an index, questions are answered from it |
| `updating` | an update in the background runs, since `elapsed_ms` |
| `ready` | |

`problem` (text): what the last indexing or update failed with. `root`, `files` and so on are missing without an index.

## editor/index

`{"root": "D:/UnrealEngine", "uproject": "D:/UnrealEngine/MyGame/MyGame.uproject", "third_party": "used", "rescan": false}`. All but
`root` may be missing; without `root` the open project is indexed again. `uproject` and `third_party` are those of
`index_repository` in the README and are remembered. Builds the index of C and C++ in the background (UE: 5 to 10 seconds)
and returns the state at once. The project becomes the open one. The graph of C# and Rust that agents may have built is not
touched.

## editor/files

`{"query": "world cpp", "origins": "project,engine", "open": ["D:/UnrealEngine/.../World.h"], "limit": 100, "wait": false}` finds
files by fragments. All words of the query have to fit, in any order. A word fits the file name as `find_symbol` fits a
symbol: a part of it (`actor.h`) or an abbreviation (`tskgr` finds `TaskGraph.cpp`), and else a part of the path. A word
with `/` or `\` is looked for in the path only: `engine/private`. Also:

| Word | |
|---|---|
| `-test` | leaves out the files whose name has `test`; with `/` those whose path has it: `-tests/` |
| `.world` | the name starts with `world`, or has `.world` in it |
| `a b, c` | `a` and `b`, or `c` |

`origins`: only files of these origins, see below; without a `.uproject`, `project` is the same as `engine`. `"abbreviations": false`: only names and paths that have the words letter
by letter. `open`: files that are open in the editor, at most 500, the last used one first. They come before others that fit
as well, and are also found if the project does not have them. `limit` is at most 1000. An empty query lists the open files
and then those of the game project, C and C++ first; without a `.uproject`, all but third-party code.

```json
{"total":812,"files":[{"path":"Engine/Source/Runtime/Engine/Private/World.cpp","origin":"engine"}]}
```

Best first: how well it fits, then the game project, the engine, plugins, third-party code, and short names before long
ones. `origin`: `project`, `engine`, `plugin`, `third_party`. Without a `.uproject` everything that is not third-party code
is `engine`. Besides C and C++ the list has `.cs`, `.ini`, `.usf`, `.ush`, `.uproject`, `.uplugin`, `.natvis`, `.rc`, `.json`,
`.xml`, `.md`, `.txt` and the like; these come a second or so after `editor/open`, until then `"partial": true` is in the
answer. Files that are generated (`Intermediate`, `*.generated.h`) are in no list.

## editor/symbols

`{"query": "TaskGr", "kinds": "function,class", "path": "Engine/Source", "limit": 100, "code": true, "wait": false}`: the
search of `find_symbol`, see the README. All but `query` may be missing. `path` is the start of a path, or a file.
`limit` is at most 1000. `origins` and `abbreviations` are those of `editor/files`. In addition to `find_symbol`:

| Word | |
|---|---|
| `-slate` | leaves out what has `slate` in its name or in the name of a scope around it |
| `.tick`, `tick.` | the name starts, ends with `tick`; also behind `-` |

```json
{"total":849,"symbols":[{"name":"FTaskGraphInterface","scope":"","kind":"class","path":"...","line":158,"end_line":348,
 "flags":["definition"],"column":7,"length":19,"code":"class FTaskGraphInterface"}]}
```

`code: true` reads the files of the list and adds `column`, `length`, `params` and `code`. That costs a few milliseconds
for a hundred symbols, more when the files are not in the cache of Windows.

## editor/outline

`{"path": "...", "text": "..."}`: the symbols of one file in their order, forward declarations included. Reads the file, or
takes `text`; the file need not be in the index.

```json
{"path":"Engine/.../Actor.h","symbols":[{"name":"AActor","scope":"","kind":"class","line":285,"end_line":4800,"column":7,
 "length":6,"flags":["definition","reflected"],"parent":-1}]}
```

`parent`: index in this list of the symbol around it, or -1. `scope` also has what is written at a definition: `AActor` for
`void AActor::Tick()`. Functions and macros with parameters have `params`. No `path` in the symbols.

## editor/counterpart

`{"path": ".../World.h"}` → `{"files": [{"path": ".../World.cpp"}, {"path": ".../World.inl"}]}`. Files with the same name in
the same module: for a header sources first, for a source headers first, the nearest folder first. Other modules only count if this one has none. Empty if there are none.

## editor/goto

What does the name at a place mean, and where is it declared and defined?
`{"path": "...", "line": 42, "column": 17, "text": "..."}`. The column is that of any character of the name, or the one
behind it. Instead of `column` a `name` can be given: then the first place on the line where it stands, one where it is
declared before others. So `path`, `line` and `name` of any symbol in any answer are a question, too.

```json
{"word":"Tick","line":42,"column":15,"length":4,"means":"symbol","certainty":"exact",
 "symbol":{"name":"Tick","scope":"AActor","kind":"method","...":""},
 "definitions":[{"...":""}],"declarations":[{"...":""}],
 "go":{"path":"...","line":1467,"column":14}}
```

| `means` | |
|---|---|
| `symbol` | `symbol` is what is meant; `definitions` and `declarations` are its places, the best first, with `column`, `params` and `code`. Of overloads only the one that is meant, if that can be told. The place that was asked for has `"here": true` in there. |
| `local` | a parameter or a local variable. `go` is where it is declared. |
| `file` | the line is an `#include`: `file` is the path, `go` its first line. Without `file` it is not in the index |
| `unknown` | `why` says why. `candidates`: symbols of this name anywhere, the best first, at most 50; perhaps none |
| `nothing` | no name stands there: a keyword, a number, an operator, an empty place |

`certainty` of a symbol: `exact`, or `likely` if there were several and the best was taken; then `candidates` has all symbols
of this name, as for `unknown`.
`go`: where a jump should lead: to the definition, from the definition to the declaration, for `unknown` to the only
candidate. Missing if there is no other place, or if there are several to choose from.
In a comment or string the word is looked for by its name alone (`unknown` with candidates).
On the name of a class where an object is made (`new T(1)`) the class is meant; `constructor` has the constructor, if the
class declares one.

With `"types": true` in the question the answer may also have, each as a list of symbols: `types`, the class or enumeration
that the value has (also of a local variable, and with `auto`) or that the function returns, then those of its template
arguments: `TArray` and `AActor` for `TArray<AActor*>`; and `bases`, the direct base classes of a class.

## editor/references

The same place as for `editor/goto`, and:

| Parameter | |
|---|---|
| `relation` | `uses` (default), `writes`, `callers`, `callees`, `overrides`, `overridden`: see `find_references` in the README |
| `below` | only places in files whose path starts like this |
| `limit`, `offset` | the page; `limit` is 1000 by default and at most 10000 |
| `code` | `false`: without `column`, `length`, `code` and `code_column`; saves reading the files |

```json
{"symbol":{"...":""},"relation":"uses","total":359,"exact":350,"through_base":0,"likely":9,"unresolved":12,
 "declarations":2,"overrides":31,"next_offset":100,"version":"1b2f",
 "places":[{"path":"...","line":224,"column":21,"length":15,"in":"USightProxyRegistry::Deinitialize","use":"call",
  "certainty":"exact","code":"if (FTimerManager* M = World->GetTimerManager())","code_column":9}]}
```

- `total` is the number of all `places` on all pages: `exact`, `through_base` and `likely` ones, in this order, each sorted by
  path and line; and behind them the `unresolved` ones, with `reason`. The numbers are complete on every page.
- `use`: `call`, `construct`, `named` (`&A::f`), `value`, `type`, `namespace`, `macro`, `unknown`, `override`.
  `"write": true` if the place changes the value.
- `in`: the function, class or variable around the place; missing at file level.
- `code_column`: the column where `code` starts, so the name stands at `column - code_column` in `code`.
- `declarations`: how many places declare the symbol. They are not in `places`; `editor/goto` has them.
- `overrides`: of a virtual function, how many functions override it. Calls through a derived class count for those.
- `callees`: a place is a call in the body, and `to` is the symbol that it calls. `overrides`, `overridden`: a place is the
  declaration of the other function, and `to` is this function. `overrides` of a class or struct: the classes directly
  below it; the place, `in` and `to` are those of the class.
- `incomplete` (text): what the list may lack.
- For `uses`, `writes` and `callers`, if they are not 0, what is not in `total`: `not_it`, an object with the numbers of places
  that have the name and mean something else, `symbols` (other symbols), `annotations` (words in `UPROPERTY()`), `locals`
  and `made` (members that macros make); `only_as_text` (a macro makes a string of it); `not_counted` (unresolved places that
  cannot mean it); `other_uses` (uses that `writes` or `callers` did not ask for). `reasons`, a list of `reason` and
  `places`: why places are `unresolved`.
- `next_offset` is missing on the last page. Each page is a new question, so for a long list take large pages; if `version`
  is another one than on the first page, files have changed in between: start again.
- For a local name the places are those in its function, with `"means": "local"`; only `relation` `uses`, with `write`. If the question
  was asked with `text`, their lines are those of `text`.
- If the name is unknown, the answer is that of `editor/goto` and has no `places`.

## Files that are not saved

The index knows files as they are on the disk. `text` makes a difference for the file it belongs to:

- `editor/outline` shows `text`.
- `editor/goto` and `editor/references` find out what the name means *there*: `line` and `column` are those of `text`. Where
  the function around it is as it was saved, the answer is as exact as for a saved file. In an edited or new function it is
  worked out from the text of the function, new local variables included. Not known are new members, functions and types
  before they are saved; if `text` itself declares the name, `go` leads there with `certainty` `likely`.
- In the answer of `editor/goto` the places in this file have the lines of `text`. The `places` of `editor/references` always
  are those on the disk, also for other files that are open and not saved: the client has to move them along with its edits.

Send `text` only if the buffer differs from the file: it saves the transfer, and the answer is the same.
