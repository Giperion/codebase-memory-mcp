# Configuration

| Purpose | Path | Notes |
|---|---|---|
| Global file extension mapping | `%APPDATA%\codebase-memory-mcp\config.json` | JSON, see below. |
| Per-project file extension mapping | `<repo>\.codebase-memory.json` | Wins over the global file. |
| Settings of the `config` command | `<cache>\_config.db` | Written by `codebase-memory-mcp config set/reset`. |
| Index of C and C++ | `<cache>\<project>.names` | Symbols and tokens; one memory-mapped file per project, 1.1 GB for Unreal Engine. |
| Description of it | `<cache>\<project>.names.json` | Remembered options, counts, files that broke a stage. |
| Graph of C# and Rust | `<cache>\<project>.db` | One SQLite database per project, 0.5 GB for Unreal Engine; missing after `mode=symbols`. |
| Index logs | `<cache>\logs\` | Coverage reports, and the worker log of a failed or profiled index. |

`<cache>` is `CBM_CACHE_DIR`, by default `%USERPROFILE%\.cache\codebase-memory-mcp`.
What the indexer skips is controlled by [`.cbmignore`](cbmignore.md).

## File extension mapping

```json
{ "extra_extensions": { ".usf": "c++", ".cin.h": "c++" } }
```

Keys include the leading dot. Languages are `c`, `c++`, `c#` and `rust`, in any
case; an unknown language is skipped with a warning. Files mapped to `c` or `c++`
go into the index of C and C++, for example the shaders of Unreal Engine with
`".usf": "c++", ".ush": "c++"`.

## Settings

```bat
codebase-memory-mcp config list
codebase-memory-mcp config set auto_index true
codebase-memory-mcp config reset auto_index
```

| Key | Default | Meaning |
|---|---|---|
| `auto_update` | `true` | Bring the index of C and C++ up to date before a question is answered. |
| `auto_index` | `false` | Index the session project when an MCP session starts. |
| `auto_index_limit` | `50000` | Largest number of files `auto_index` accepts for a new project. |
| `auto_watch` | `false` | Watch session projects in a background thread and index again when git reports changes. C and C++ do not need it; the graph of C# and Rust is then new even before somebody asks. |
| `watch_non_git` | `false` | With `auto_watch`, also poll roots that are not git repositories (a scan of the whole file tree). |
| `ignore_worktrees` | `false` | Do not index linked git worktrees; an explicit `index_repository` then needs `index_worktree=true`. |

`auto_update`, `auto_watch` and `watch_non_git` are read when the server starts.

## Environment variables

| Variable | Default | Meaning |
|---|---|---|
| `CBM_CACHE_DIR` | see above | Cache directory. |
| `CBM_ALLOWED_ROOT` | unset | Only index paths inside this directory. |
| `CBM_OLD_C_GRAPH` | unset | `1`: C and C++ go into the graph as before and the tools read them from there. Only to compare with the old resolver and for its tests: slow, large and less exact. |
| `CBM_WORKERS` | number of logical cores | Indexing threads; `1` indexes sequentially. Files are read for names by 16 at most unless this is set: more wait for each other in Windows. |
| `CBM_MAX_FILE_BYTES` | 512 MiB | Larger source files are reported as skipped. |
| `CBM_MEM_BUDGET_MB` | 25% to 50% of the RAM | Memory budget of one process. |
| `CBM_INDEX_WORKER_TIMEOUT_S` | 900 | Stop an index worker that logs no progress for this long; it starts again without the file it was busy with. |
| `CBM_LOG_LEVEL` | `warn`, index worker `info` | `debug`, `info`, `warn`, `error` or `none`. |
| `CBM_PROFILE` | `0` | `1` logs phase timings and keeps the worker log. |
