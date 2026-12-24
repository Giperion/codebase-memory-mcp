#include "discover/file_list.h"

#include "discover/discover.h"
#include "discover/ue_project.h"
#include "foundation/arena.h"
#include "foundation/platform.h"
#include "foundation/win_utf8.h"
#include "names/pool.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* gitignore.c, not in its header: 1 ignored, -1 brought back by a "!" rule, 0 no rule applies. */
int cbm_gitignore_match_result(const cbm_gitignore_t *gi, const char *rel_path, bool is_dir);

/* More threads only queue up in the file system: measured on 45 000 folders. */
enum { MAX_WALKERS = 16, READ_BUFFER = 64 * 1024, MAX_EXTENSIONS = 256 };

typedef enum {
    DIR_THIRD_PARTY = 1 << 0,
    DIR_PLUGIN = 1 << 1,
    DIR_PROJECT = 1 << 2,
    DIR_IN_SOURCE = 1 << 3, /* below a folder named Source or src */
    DIR_UNREAL = 1 << 4,    /* below an engine or project root */
    DIR_KEPT = 1 << 5,      /* brought back by .cbmignore */
    DIR_INHERITED = (1 << 6) - 1,
    DIR_UNUSED_PLUGIN = 1 << 6,
    DIR_UNUSED_THIRD_PARTY = 1 << 7
} dir_flag_t;

typedef struct ignore {
    cbm_gitignore_t *rules;
    size_t base_len; /* of the path of the folder with the .gitignore */
    const struct ignore *outer;
    struct ignore *next_owned;
} ignore_t;

typedef struct dir dir_t;

typedef struct {
    const char *path; /* relative to the root of the tree */
    const char *name; /* the end of `path` */
    uint64_t size, mtime, changed;
    uint64_t id; /* of the file system; 0 = unknown */
    dir_t *dir;  /* NULL for a file */
    bool wanted;
    bool early;
    bool descriptor;
} entry_t;

struct dir {
    const char *path;
    size_t path_len;
    uint64_t id;
    entry_t *entries; /* sorted so that a walk in this order is sorted by path */
    size_t count;
    const ignore_t *ignore;
    uint32_t flags;
};

typedef struct {
    const char **items;
    size_t count, cap;
} strings_t;

typedef struct {
    CBMArena arena;
    SRWLOCK lock;
    dir_t **stack;
    size_t stack_count, stack_cap;
    entry_t *found;
    size_t found_count, found_cap;
    cbm_listed_file_t *early;
    size_t early_cap;
    char *buffer;
    wchar_t *wide_path;
    ignore_t *ignores;
    strings_t skipped_dirs;
    strings_t left_out; /* path and reason in turn */
    strings_t links, unreadable;
    char *problems;
    size_t problem_count, git_ignored_count;
    char *git_ignored;
    bool failed;
} walker_t;

typedef struct {
    const char *root; /* absolute, forward slashes, no slash at the end */
    wchar_t *wide_root;
    HANDLE volume;        /* the open root folder: tells OpenFileById() which volume is meant */
    volatile LONG no_ids; /* the file system does not know ids, or cannot open by id */
    const char *const *extensions, *const *own_code;
    size_t extension_lens[MAX_EXTENSIONS];
    size_t extension_count;
    const char *keep; /* folder of the chosen project, relative: neither it nor its parents are left out */
    const cbm_gitignore_t *cbmignore;
    walker_t *walkers;
    int walker_count;
    void (*on_files)(void *context, const cbm_listed_file_t *files, size_t count);
    void *on_files_context;
    uint32_t uncertain; /* files in folders with these flags may be left out later */
    dir_t *top;
    volatile LONG64 pending; /* folders waiting or being read */
} tree_t;

typedef struct {
    tree_t *trees;
    size_t tree_count;
    CBMArena arena;
} memory_t;

/* ---- text ---- */

static bool ends_with(const char *text, size_t len, const char *tail, size_t tail_len) {
    return len >= tail_len && _strnicmp(text + len - tail_len, tail, tail_len) == 0;
}

static bool in_list(const char *text, const char *const *list) {
    for (size_t i = 0; list[i]; i++) {
        if (_stricmp(text, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_below(const char *path, const char *dir) {
    size_t len = strlen(dir);
    return len == 0 || (_strnicmp(path, dir, len) == 0 && (path[len] == '/' || path[len] == '\0'));
}

/* Appends a line to a growing text. */
static void add_line(char **text, const char *format, ...) {
    va_list args, copy;
    va_start(args, format);
    va_copy(copy, args);
    size_t used = *text ? strlen(*text) : 0;
    int need = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    char *grown = need >= 0 ? realloc(*text, used + (size_t)need + 2) : NULL;
    if (grown) {
        vsnprintf(grown + used, (size_t)need + 1, format, args);
        memcpy(grown + used + need, "\n", 2);
        *text = grown;
    }
    va_end(args);
}

static bool add_string(strings_t *list, const char *text) {
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 1024;
        const char **grown = realloc(list->items, cap * sizeof(*grown));
        if (!grown) {
            return false;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->count++] = text;
    return text != NULL;
}

/* ---- what is left out ---- */

/* Folders of tools; nobody keeps sources of his own there. */
static bool is_tool_dir(const char *name) {
    static const char *const names[] = {"node_modules",
                                        "__pycache__",
                                        "CMakeFiles",
                                        "uatobj",
                                        "uatbin",
                                        "enc_temp_folder",
                                        "__ExternalActors__",
                                        "$RECYCLE.BIN",
                                        "System Volume Information",
                                        "__ExternalObjects__",
                                        NULL};
    return name[0] == '.' || in_list(name, names);
}

typedef struct {
    bool unreal_descriptor; /* .uproject or .uplugin */
    bool csproj;
    bool cargo;
    bool git;
    bool unreal_root;
    bool plugins;
    bool gitignore;
} siblings_t;

/* Output of a build, told by what lies beside it. "DerivedDataCache" is also a module of the engine and "Binaries" a
 * folder of some third-party sources, so below Source the project file must be beside them. */
static bool is_build_output(const char *name, const siblings_t *beside, uint32_t parent_flags) {
    static const char *const unreal[] = {"Intermediate", "Binaries", "Saved", "DerivedDataCache", NULL};
    if (in_list(name, unreal)) {
        return !(parent_flags & DIR_IN_SOURCE) || beside->unreal_descriptor;
    }
    return (beside->csproj && (_stricmp(name, "obj") == 0 || _stricmp(name, "bin") == 0)) ||
           (beside->cargo && _stricmp(name, "target") == 0);
}

static bool is_generated_file(const char *name, size_t len) {
    static const char *const tails[] = {".generated.h", ".generated.cpp", ".generated.inl",         ".gen.cpp",
                                        ".g.cs",        ".g.i.cs",        ".assemblyattributes.cs", NULL};
    for (size_t i = 0; tails[i]; i++) {
        if (ends_with(name, len, tails[i], strlen(tails[i]))) {
            return true;
        }
    }
    return false;
}

static bool is_descriptor(const char *name, size_t len) {
    static const char *const tails[] = {".uplugin", ".uproject", ".Build.cs", ".Target.cs", NULL};
    for (size_t i = 0; tails[i]; i++) {
        if (ends_with(name, len, tails[i], strlen(tails[i]))) {
            return true;
        }
    }
    return false;
}

static void note_sibling(siblings_t *beside, const char *name, size_t len) {
    beside->unreal_descriptor |= ends_with(name, len, ".uproject", 9) || ends_with(name, len, ".uplugin", 8);
    beside->unreal_root |= ends_with(name, len, ".uproject", 9) || ends_with(name, len, ".uprojectdirs", 13);
    beside->plugins |= _stricmp(name, "Plugins") == 0;
    beside->csproj |= ends_with(name, len, ".csproj", 7);
    beside->cargo |= _stricmp(name, "Cargo.toml") == 0;
    beside->git |= strcmp(name, ".git") == 0;
    beside->gitignore |= strcmp(name, ".gitignore") == 0;
}

static bool git_ignores(const ignore_t *ignore, const char *path) {
    for (; ignore; ignore = ignore->outer) {
        const char *rest = path + ignore->base_len + (ignore->base_len > 0);
        int verdict = cbm_gitignore_match_result(ignore->rules, rest, true);
        if (verdict) {
            return verdict > 0;
        }
    }
    return false;
}

static void note_git_ignored(walker_t *w, const char *path) {
    enum { SHOWN = 20 };
    if (w->git_ignored_count++ < SHOWN) {
        add_line(&w->git_ignored, "Left out because of .gitignore: %s", path);
    }
}

/* Decides about a folder and completes its flags. */
static bool is_skipped_dir(const tree_t *tree, walker_t *w, dir_t *dir, const char *name, const siblings_t *beside) {
    if (_stricmp(name, ".git") == 0) {
        return true;
    }
    int verdict = cbm_gitignore_match_result(tree->cbmignore, dir->path, true);
    if (verdict) {
        dir->flags |= verdict < 0 ? DIR_KEPT : 0;
        return verdict > 0;
    }
    if ((dir->flags & DIR_KEPT) || (tree->keep && is_below(tree->keep, dir->path))) {
        return false;
    }
    if (is_tool_dir(name) || is_build_output(name, beside, dir->flags)) {
        return true;
    }
    if (git_ignores(dir->ignore, dir->path)) {
        note_git_ignored(w, dir->path);
        return true;
    }
    return false;
}

/* ---- reading one folder ---- */

static entry_t *add_entry(walker_t *w) {
    if (w->found_count == w->found_cap) {
        size_t cap = w->found_cap ? w->found_cap * 2 : 1024;
        entry_t *grown = realloc(w->found, cap * sizeof(*grown));
        if (!grown) {
            w->failed = true;
            return NULL;
        }
        w->found = grown;
        w->found_cap = cap;
    }
    entry_t *entry = &w->found[w->found_count++];
    memset(entry, 0, sizeof(*entry));
    return entry;
}

static size_t to_utf8(const wchar_t *wide, size_t len, char *out, size_t cap) {
    size_t i = 0;
    while (i < len && i < cap - 1 && wide[i] < 0x80) {
        out[i] = (char)wide[i];
        i++;
    }
    if (i < len) {
        i = (size_t)WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, (int)len, out, (int)cap - 1, NULL, NULL);
    }
    out[i] = '\0';
    return i;
}

static const char *join(CBMArena *arena, const dir_t *dir, const char *name, size_t len) {
    size_t prefix = dir->path_len ? dir->path_len + 1 : 0;
    char *path = cbm_arena_alloc(arena, prefix + len + 1);
    if (path) {
        memcpy(path, dir->path, dir->path_len);
        path[dir->path_len] = '/';
        memcpy(path + prefix, name, len + 1);
    }
    return path;
}

static bool is_wanted(const tree_t *tree, const char *name, size_t len) {
    for (size_t i = 0; i < tree->extension_count; i++) {
        if (ends_with(name, len, tree->extensions[i], tree->extension_lens[i])) {
            return true;
        }
    }
    return false;
}

/* An extension that only counts in the own code? */
static bool is_foreign(const tree_t *tree, const dir_t *dir, const char *name) {
    const char *dot =
        tree->own_code && (dir->flags & (DIR_THIRD_PARTY | DIR_KEPT)) == DIR_THIRD_PARTY ? strrchr(name, '.') : NULL;
    return dot && in_list(dot, tree->own_code);
}

static void leave_out(walker_t *w, const char *path, const char *reason) {
    w->failed |= !add_string(&w->left_out, path) || !add_string(&w->left_out, reason);
}

/* What is behind a link is not in the list: worth a word, unless nobody would look for sources there. */
static void note_link(const tree_t *tree, walker_t *w, const dir_t *dir, const char *name, size_t len, bool is_dir) {
    static const siblings_t none = {0};
    if (is_dir ? is_tool_dir(name) || is_build_output(name, &none, dir->flags) : !is_wanted(tree, name, len)) {
        return;
    }
    const char *path = join(&w->arena, dir, name, len);
    if (!path) {
        w->failed = true;
    } else if (cbm_gitignore_match_result(tree->cbmignore, path, is_dir) <= 0) {
        w->failed |= !add_string(&w->links, path);
    }
}

static void take_item(const tree_t *tree, walker_t *w, const dir_t *dir, const FILE_FULL_DIR_INFO *item,
                      const wchar_t *wide_name, uint64_t id, siblings_t *beside) {
    enum { MAX_NAME_BYTES = 1024 }; /* 255 characters of up to 3 bytes */
    char name[MAX_NAME_BYTES];
    size_t len = to_utf8(wide_name, item->FileNameLength / sizeof(wchar_t), name, sizeof(name));
    bool link = (item->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(item->EaSize);
    if (!len || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return;
    }
    note_sibling(beside, name, len);
    bool is_dir = (item->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    bool descriptor = !is_dir && is_descriptor(name, len);
    bool wanted = !is_dir && is_wanted(tree, name, len);
    if (!is_dir && !wanted && !descriptor) {
        return;
    }
    if (link) {
        note_link(tree, w, dir, name, len, is_dir);
        return;
    }
    const char *path = join(&w->arena, dir, name, len);
    if (path && wanted && is_generated_file(name, len)) {
        leave_out(w, path, "generated");
        return;
    }
    if (path && wanted && is_foreign(tree, dir, name)) {
        leave_out(w, path, "third_party");
        return;
    }
    entry_t *entry = path ? add_entry(w) : NULL;
    if (!entry) {
        w->failed = true;
        return;
    }
    entry->path = path;
    entry->name = path + strlen(path) - len;
    entry->size = (uint64_t)item->EndOfFile.QuadPart;
    entry->mtime = (uint64_t)item->LastWriteTime.QuadPart;
    entry->changed = (uint64_t)item->ChangeTime.QuadPart;
    entry->id = id;
    entry->wanted = wanted;
    entry->descriptor = descriptor;
    if (is_dir) {
        entry->dir = cbm_arena_calloc(&w->arena, sizeof(*entry->dir));
        w->failed |= !entry->dir;
    }
}

enum { SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE };

/* Twice as fast as by path: Windows need not look up every folder on the way. */
static HANDLE open_by_id(const tree_t *tree, const dir_t *dir) {
    FILE_ID_DESCRIPTOR id = {.dwSize = sizeof(id), .Type = FileIdType, .FileId.QuadPart = (LONGLONG)dir->id};
    if (!dir->id || tree->no_ids || tree->volume == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    return OpenFileById(tree->volume, &id, FILE_LIST_DIRECTORY, SHARE_ALL, NULL, FILE_FLAG_BACKUP_SEMANTICS);
}

static HANDLE open_by_path(const tree_t *tree, walker_t *w, const dir_t *dir) {
    enum { MAX_WIDE_PATH = 32767 };
    size_t root_len = wcslen(tree->wide_root);
    if (!w->wide_path) {
        w->wide_path = malloc((MAX_WIDE_PATH + 1) * sizeof(wchar_t));
        if (!w->wide_path) {
            return INVALID_HANDLE_VALUE;
        }
        wmemcpy(w->wide_path, tree->wide_root, root_len);
        w->wide_path[root_len] = L'\\';
    }
    wchar_t *rest = w->wide_path + root_len + 1;
    int room = MAX_WIDE_PATH - (int)root_len - 1;
    int len = dir->path_len ? MultiByteToWideChar(CP_UTF8, 0, dir->path, (int)dir->path_len, rest, room) : 0;
    rest[len] = L'\0';
    cbm_win_path_normalize_wide_separators(rest);
    return CreateFileW(w->wide_path, FILE_LIST_DIRECTORY, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                       NULL);
}

static HANDLE open_dir(tree_t *tree, walker_t *w, const dir_t *dir) {
    HANDLE handle = open_by_id(tree, dir);
    if (handle == INVALID_HANDLE_VALUE) {
        handle = open_by_path(tree, w, dir);
        if (handle != INVALID_HANDLE_VALUE && dir->id) {
            InterlockedExchange(&tree->no_ids, 1);
        }
    }
    return handle;
}

static void note_problem(walker_t *w, const dir_t *dir, DWORD error) {
    enum { SHOWN = 20 };
    if (dir->path_len && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)) {
        return; /* deleted since its parent was read */
    }
    w->failed |= !add_string(&w->unreadable, join(&w->arena, dir, "", 0));
    if (w->problem_count++ < SHOWN) {
        add_line(&w->problems, "Folder not readable (Windows error %lu): %s", (unsigned long)error,
                 dir->path_len ? dir->path : ".");
    }
}

/* The next entries of a folder. Not every file system can tell their ids: then without. */
static bool read_buffer(tree_t *tree, walker_t *w, HANDLE handle, bool *with_ids) {
    if (*with_ids) {
        if (GetFileInformationByHandleEx(handle, FileIdBothDirectoryInfo, w->buffer, READ_BUFFER)) {
            return true;
        }
        if (GetLastError() == ERROR_NO_MORE_FILES) {
            return false;
        }
        *with_ids = false;
        InterlockedExchange(&tree->no_ids, 1);
    }
    return GetFileInformationByHandleEx(handle, FileFullDirectoryInfo, w->buffer, READ_BUFFER);
}

static siblings_t read_items(tree_t *tree, walker_t *w, const dir_t *dir) {
    siblings_t beside = {0};
    bool with_ids = !tree->no_ids;
    HANDLE handle = open_dir(tree, w, dir);
    if (handle == INVALID_HANDLE_VALUE) {
        note_problem(w, dir, GetLastError());
        w->failed |= dir == tree->top;
        return beside;
    }
    while (read_buffer(tree, w, handle, &with_ids)) {
        const char *at = w->buffer;
        for (;;) {
            const FILE_FULL_DIR_INFO *item = (const void *)at; /* the other structure begins with the same fields */
            const FILE_ID_BOTH_DIR_INFO *more = (const void *)at;
            take_item(tree, w, dir, item, with_ids ? more->FileName : item->FileName,
                      with_ids ? (uint64_t)more->FileId.QuadPart : 0, &beside);
            if (!item->NextEntryOffset) {
                break;
            }
            at += item->NextEntryOffset;
        }
    }
    DWORD error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) {
        note_problem(w, dir, error);
    }
    CloseHandle(handle);
    return beside;
}

/* By name; a folder compares as if its name ended in a slash. */
static int compare_entries(const void *left, const void *right) {
    const entry_t *a = left, *b = right;
    const unsigned char *x = (const unsigned char *)a->name, *y = (const unsigned char *)b->name;
    while (*x && *x == *y) {
        x++;
        y++;
    }
    int cx = *x ? *x : (a->dir ? '/' : 0), cy = *y ? *y : (b->dir ? '/' : 0);
    return cx - cy;
}

/* ---- the parallel walk ---- */

static void push_dir(tree_t *tree, walker_t *w, dir_t *dir) {
    InterlockedIncrement64(&tree->pending);
    AcquireSRWLockExclusive(&w->lock);
    if (w->stack_count == w->stack_cap) {
        size_t cap = w->stack_cap ? w->stack_cap * 2 : 1024;
        dir_t **grown = realloc(w->stack, cap * sizeof(*grown));
        if (grown) {
            w->stack = grown;
            w->stack_cap = cap;
        }
    }
    bool room = w->stack_count < w->stack_cap;
    if (room) {
        w->stack[w->stack_count++] = dir;
    }
    ReleaseSRWLockExclusive(&w->lock);
    if (!room) {
        w->failed = true;
        InterlockedDecrement64(&tree->pending);
    }
}

/* From the own stack, else from another walker's. */
static dir_t *pop_dir(tree_t *tree, int self) {
    dir_t *dir = NULL;
    for (int i = 0; i < tree->walker_count && !dir; i++) {
        walker_t *w = &tree->walkers[(self + i) % tree->walker_count];
        AcquireSRWLockExclusive(&w->lock);
        if (w->stack_count) {
            dir = w->stack[--w->stack_count];
        }
        ReleaseSRWLockExclusive(&w->lock);
    }
    return dir;
}

static void load_gitignore(const tree_t *tree, walker_t *w, dir_t *dir) {
    const char *path =
        cbm_arena_sprintf(&w->arena, "%s/%s%s.gitignore", tree->root, dir->path, dir->path_len ? "/" : "");
    cbm_gitignore_t *rules = path ? cbm_gitignore_load(path) : NULL;
    ignore_t *ignore = rules ? cbm_arena_calloc(&w->arena, sizeof(*ignore)) : NULL;
    if (!ignore) {
        cbm_gitignore_free(rules);
        return;
    }
    *ignore = (ignore_t){.rules = rules, .base_len = dir->path_len, .outer = dir->ignore, .next_owned = w->ignores};
    w->ignores = ignore;
    dir->ignore = ignore;
}

static void update_from_siblings(const tree_t *tree, walker_t *w, dir_t *dir, const siblings_t *beside) {
    const char *path = dir->path_len ? dir->path : tree->root;
    const char *slash = strrchr(path, '/');
    bool engine = beside->plugins && _stricmp(slash ? slash + 1 : path, "Engine") == 0;
    if (beside->unreal_root || engine) {
        dir->flags |= DIR_UNREAL;
    }
    if (beside->git || (dir->flags & DIR_UNREAL)) {
        dir->ignore = NULL;
    }
    if (beside->gitignore && !(dir->flags & DIR_UNREAL)) {
        load_gitignore(tree, w, dir);
    }
}

static void init_subdir(dir_t *sub, const dir_t *parent, const entry_t *entry) {
    size_t name_len = strlen(entry->name);
    sub->path = entry->path;
    sub->id = entry->id;
    sub->path_len = (size_t)(entry->name - entry->path) + name_len;
    sub->ignore = parent->ignore;
    sub->flags = parent->flags & DIR_INHERITED;
    if (cbm_is_third_party_name(entry->name, name_len)) {
        sub->flags |= DIR_THIRD_PARTY;
    }
}

static uint32_t file_flags(uint32_t dir_flags) {
    return (dir_flags & DIR_THIRD_PARTY ? CBM_FILEF_THIRD_PARTY : 0) | (dir_flags & DIR_PLUGIN ? CBM_FILEF_PLUGIN : 0) |
           (dir_flags & DIR_PROJECT ? CBM_FILEF_PROJECT : 0);
}

static cbm_listed_file_t listed_file(const tree_t *tree, const entry_t *entry, uint32_t dir_flags) {
    return (cbm_listed_file_t){.path = entry->path,
                               .size = entry->size,
                               .mtime = entry->mtime,
                               .changed = entry->changed,
                               .flags = file_flags(dir_flags),
                               .id = tree->no_ids ? 0 : entry->id,
                               .early = entry->early};
}

/* May the files of this folder be left out after the walk? */
static bool is_certain(uint32_t dir_flags, uint32_t uncertain) {
    return (dir_flags & DIR_KEPT) || !(dir_flags & uncertain);
}

static void pass_on_files(const tree_t *tree, walker_t *w, const dir_t *dir) {
    if (!tree->on_files || !is_certain(dir->flags, tree->uncertain)) {
        return;
    }
    if (w->early_cap < dir->count) {
        free(w->early);
        w->early = malloc(2 * dir->count * sizeof(*w->early));
        w->early_cap = w->early ? 2 * dir->count : 0;
    }
    size_t count = 0;
    for (size_t i = 0; w->early && i < dir->count; i++) {
        if (dir->entries[i].wanted) {
            dir->entries[i].early = true;
            w->early[count++] = listed_file(tree, &dir->entries[i], dir->flags);
        }
    }
    if (count) {
        tree->on_files(tree->on_files_context, w->early, count);
    }
}

static void read_dir(tree_t *tree, walker_t *w, dir_t *dir) {
    w->found_count = 0;
    siblings_t beside = read_items(tree, w, dir);
    update_from_siblings(tree, w, dir, &beside);
    size_t kept = 0;
    for (size_t i = 0; i < w->found_count; i++) {
        entry_t *entry = &w->found[i];
        if (entry->dir) {
            init_subdir(entry->dir, dir, entry);
            if (is_skipped_dir(tree, w, entry->dir, entry->name, &beside)) {
                w->failed |= !add_string(&w->skipped_dirs, entry->path);
                continue;
            }
            if (_stricmp(entry->name, "Source") == 0 || _stricmp(entry->name, "src") == 0) {
                entry->dir->flags |= DIR_IN_SOURCE;
            }
        } else if (cbm_gitignore_match_result(tree->cbmignore, entry->path, false) > 0) {
            if (entry->wanted) {
                leave_out(w, entry->path, "cbmignore");
            }
            entry->wanted = false;
            if (!entry->descriptor) {
                continue;
            }
        }
        if (entry->descriptor && ends_with(entry->name, strlen(entry->name), ".uplugin", 8)) {
            dir->flags |= DIR_PLUGIN;
        }
        w->found[kept++] = *entry;
    }
    dir->entries = kept ? cbm_arena_alloc(&w->arena, kept * sizeof(entry_t)) : NULL;
    if (kept && !dir->entries) {
        w->failed = true;
        return;
    }
    dir->count = kept;
    if (kept) {
        memcpy(dir->entries, w->found, kept * sizeof(entry_t));
        qsort(dir->entries, kept, sizeof(entry_t), compare_entries);
    }
    for (size_t i = kept; i-- > 0;) {
        if (dir->entries[i].dir) {
            dir->entries[i].dir->flags |= dir->flags & DIR_INHERITED; /* a .uplugin was perhaps found later */
            push_dir(tree, w, dir->entries[i].dir);
        }
    }
    pass_on_files(tree, w, dir);
}

static void walk_part(int index, void *context) {
    tree_t *tree = context;
    while (InterlockedCompareExchange64(&tree->pending, 0, 0) > 0) {
        dir_t *dir = pop_dir(tree, index);
        if (!dir) {
            SwitchToThread();
            continue;
        }
        read_dir(tree, &tree->walkers[index], dir);
        InterlockedDecrement64(&tree->pending);
    }
}

static int walker_count(int wanted) {
    int cores = cbm_system_info().total_cores;
    int count = wanted > 0 ? wanted : (cores < MAX_WALKERS ? cores : MAX_WALKERS);
    return count < 1 ? 1 : (count > 64 ? 64 : count);
}

static wchar_t *extended_root(const char *root) {
    wchar_t *wide = cbm_utf8_to_wide(root);
    if (!wide) {
        return NULL;
    }
    cbm_win_path_normalize_wide_separators(wide);
    bool prefixed = wcsncmp(wide, L"\\\\?\\", 4) == 0;
    bool unc = !prefixed && wcsncmp(wide, L"\\\\", 2) == 0;
    size_t size = wcslen(wide) + 9;
    wchar_t *full = malloc(size * sizeof(*full));
    if (full) {
        swprintf_s(full, size, L"%ls%ls", prefixed ? L"" : (unc ? L"\\\\?\\UNC" : L"\\\\?\\"), unc ? wide + 1 : wide);
    }
    free(wide);
    return full;
}

/* Fills `tree` (zeroed, with root, cbmignore and keep set). */
static bool walk(tree_t *tree, const char *const *extensions, int threads) {
    tree->extensions = extensions;
    for (; extensions && extensions[tree->extension_count] && tree->extension_count < MAX_EXTENSIONS;
         tree->extension_count++) {
        tree->extension_lens[tree->extension_count] = strlen(extensions[tree->extension_count]);
    }
    tree->walker_count = walker_count(threads);
    tree->walkers = calloc((size_t)tree->walker_count, sizeof(walker_t));
    tree->wide_root = extended_root(tree->root);
    if (!tree->walkers || !tree->wide_root) {
        return false;
    }
    tree->volume = CreateFileW(tree->wide_root, FILE_LIST_DIRECTORY, SHARE_ALL, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, NULL);
    for (int i = 0; i < tree->walker_count; i++) {
        cbm_arena_init_lazy(&tree->walkers[i].arena, (size_t)256 * 1024);
        tree->walkers[i].buffer = malloc(READ_BUFFER);
        if (!tree->walkers[i].buffer) {
            return false;
        }
    }
    tree->top = cbm_arena_calloc(&tree->walkers[0].arena, sizeof(dir_t));
    if (!tree->top) {
        return false;
    }
    tree->top->path = "";
    push_dir(tree, &tree->walkers[0], tree->top);
    cbm_pool_for(tree->walker_count, tree->walker_count, walk_part, tree);
    if (tree->volume != INVALID_HANDLE_VALUE) {
        CloseHandle(tree->volume);
    }
    bool ok = true;
    for (int i = 0; i < tree->walker_count; i++) {
        ok &= !tree->walkers[i].failed;
    }
    return ok;
}

static void free_tree(tree_t *tree) {
    for (int i = 0; tree->walkers && i < tree->walker_count; i++) {
        walker_t *w = &tree->walkers[i];
        for (ignore_t *ignore = w->ignores; ignore; ignore = ignore->next_owned) {
            cbm_gitignore_free(ignore->rules);
        }
        free(w->stack);
        free(w->found);
        free(w->early);
        free(w->buffer);
        free(w->wide_path);
        free(w->problems);
        free(w->git_ignored);
        free((void *)w->skipped_dirs.items);
        free((void *)w->left_out.items);
        free((void *)w->links.items);
        free((void *)w->unreadable.items);
        cbm_arena_destroy(&w->arena);
    }
    free(tree->walkers);
    free(tree->wide_root);
    memset(tree, 0, sizeof(*tree));
}

/* ---- the Unreal Engine project ---- */

/* The descriptors with absolute paths and, if wanted, the folders with relative ones. */
static bool collect(CBMArena *arena, const tree_t *tree, const dir_t *dir, strings_t *descriptors, strings_t *dirs) {
    bool ok = true;
    for (size_t i = 0; ok && i < dir->count; i++) {
        const entry_t *entry = &dir->entries[i];
        if (entry->dir) {
            ok = (!dirs || add_string(dirs, entry->path)) && collect(arena, tree, entry->dir, descriptors, dirs);
        } else if (entry->descriptor) {
            ok = add_string(descriptors, cbm_arena_sprintf(arena, "%s/%s", tree->root, entry->path));
        }
    }
    return ok;
}

static dir_t *find_dir(dir_t *dir, const char *path) {
    while (dir && *path) {
        size_t len = strcspn(path, "/");
        dir_t *next = NULL;
        for (size_t i = 0; i < dir->count && !next; i++) {
            const entry_t *entry = &dir->entries[i];
            if (entry->dir && strlen(entry->name) == len && _strnicmp(entry->name, path, len) == 0) {
                next = entry->dir;
            }
        }
        dir = next;
        path += len + (path[len] == '/');
    }
    return dir;
}

/* Projects that are part of the engine or only examples. */
static bool is_own_project(const char *path, const char *root) {
    static const char *const others[] = {"Templates", "Samples", "FeaturePacks", "Engine", "Programs", "Plugins", NULL};
    char name[256];
    for (const char *at = path + strlen(root) + 1; strchr(at, '/'); at = strchr(at, '/') + 1) {
        snprintf(name, sizeof(name), "%.*s", (int)strcspn(at, "/"), at);
        if (in_list(name, others)) {
            return false;
        }
    }
    return true;
}

static const char *find_project(const strings_t *descriptors, const char *root, char **warnings) {
    const char *found = NULL;
    size_t count = 0;
    for (size_t i = 0; i < descriptors->count; i++) {
        const char *path = descriptors->items[i];
        if (ends_with(path, strlen(path), ".uproject", 9) && is_own_project(path, root)) {
            found = path;
            count++;
        }
    }
    if (count > 1) {
        add_line(warnings, "%zu game projects found, all plugins are taken. Name one of them:", count);
        for (size_t i = 0; i < descriptors->count; i++) {
            const char *path = descriptors->items[i];
            if (ends_with(path, strlen(path), ".uproject", 9) && is_own_project(path, root)) {
                add_line(warnings, "  %s", path);
            }
        }
    }
    return count == 1 ? found : NULL;
}

/* A folder of the project that is not below the root: only its descriptors count. */
static void walk_outside(memory_t *memory, const char *root, const char *dir, int threads, strings_t *descriptors,
                         char **warnings) {
    if (is_below(dir, root)) {
        return;
    }
    for (size_t i = 0; i < memory->tree_count; i++) {
        if (is_below(dir, memory->trees[i].root)) {
            return;
        }
    }
    tree_t *grown = realloc(memory->trees, (memory->tree_count + 1) * sizeof(*grown));
    if (!grown) {
        return;
    }
    memory->trees = grown;
    tree_t *tree = &memory->trees[memory->tree_count++];
    memset(tree, 0, sizeof(*tree));
    tree->root = dir;
    if (!walk(tree, NULL, threads) || !collect(&memory->arena, tree, tree->top, descriptors, NULL)) {
        add_line(warnings, "Folder of the project not readable: %s", dir);
    }
}

static void mark_unused(dir_t *top, const char **paths, size_t count, dir_flag_t flag) {
    for (size_t i = 0; i < count; i++) {
        dir_t *dir = find_dir(top, paths[i]);
        if (dir) {
            dir->flags |= flag;
        }
    }
}

static bool copy_names(memory_t *memory, const cbm_ue_usage_t *usage, cbm_file_list_t *out) {
    out->enabled_plugins = cbm_arena_calloc(&memory->arena, (usage->plugin_count + 1) * sizeof(char *));
    for (size_t i = 0; out->enabled_plugins && i < usage->plugin_count; i++) {
        out->enabled_plugins[i] = cbm_arena_strdup(&memory->arena, usage->plugins[i]);
        out->enabled_plugin_count++;
    }
    return out->enabled_plugins != NULL;
}

static bool apply_project(cbm_ue_project_t *project, const cbm_file_list_opts_t *opts, memory_t *memory,
                          strings_t *descriptors, const strings_t *dirs, cbm_file_list_t *out) {
    const char *root = memory->trees[0].root;
    const char *dir = cbm_ue_project_dir(project);
    if (!is_below(dir, root)) {
        add_line(&out->warnings, "The project is not below the indexed folder, its own files are not listed: %s", dir);
    }
    walk_outside(memory, root, dir, opts->threads, descriptors, &out->warnings);
    const char *const *plugin_dirs;
    size_t plugin_dir_count = cbm_ue_project_plugin_dirs(project, &plugin_dirs);
    for (size_t i = 0; i < plugin_dir_count; i++) {
        walk_outside(memory, root, plugin_dirs[i], opts->threads, descriptors, &out->warnings);
    }
    cbm_ue_tree_t input = {.root = root,
                           .dirs = dirs->items,
                           .dir_count = dirs->count,
                           .descriptors = descriptors->items,
                           .descriptor_count = descriptors->count,
                           .third_party = opts->third_party == CBM_THIRD_PARTY_USED,
                           .threads = opts->threads > 0 ? opts->threads : cbm_system_info().total_cores};
    cbm_ue_usage_t usage;
    if (!cbm_ue_project_usage(project, &input, &usage) || !copy_names(memory, &usage, out)) {
        return false;
    }
    dir_t *top = memory->trees[0].top;
    mark_unused(top, usage.unused_plugins, usage.unused_plugin_count, DIR_UNUSED_PLUGIN);
    mark_unused(top, usage.unused_third_party, usage.unused_third_party_count, DIR_UNUSED_THIRD_PARTY);
    dir_t *project_dir = is_below(dir, root) ? find_dir(top, dir + strlen(root) + (dir[strlen(root)] == '/')) : NULL;
    if (project_dir) {
        project_dir->flags |= DIR_PROJECT;
        out->project_dir = project_dir->path;
    }
    if (usage.warnings[0]) {
        add_line(&out->warnings, "%.*s", (int)strlen(usage.warnings) - 1, usage.warnings);
    }
    return true;
}

/* ---- the list ---- */

static bool is_module(const entry_t *entry) {
    return entry->descriptor && ends_with(entry->name, strlen(entry->name), ".Build.cs", 9);
}

static size_t count_files(const dir_t *dir) {
    size_t count = 0;
    for (size_t i = 0; i < dir->count; i++) {
        count += dir->entries[i].dir ? count_files(dir->entries[i].dir) : dir->entries[i].wanted;
    }
    return count;
}

static size_t count_modules(const dir_t *dir) {
    size_t count = 0;
    for (size_t i = 0; i < dir->count; i++) {
        count += dir->entries[i].dir ? count_modules(dir->entries[i].dir) : is_module(&dir->entries[i]);
    }
    return count;
}

static bool emit(const tree_t *tree, const dir_t *dir, uint32_t flags, bool no_third_party, strings_t *skipped,
                 cbm_file_list_t *out) {
    flags |= dir->flags;
    bool certain = is_certain(flags, DIR_PLUGIN | DIR_THIRD_PARTY);
    size_t *unused = certain                                       ? NULL
                     : dir->flags & DIR_UNUSED_PLUGIN              ? &out->unused_plugin_files
                     : dir->flags & DIR_UNUSED_THIRD_PARTY         ? &out->unused_third_party_files
                     : no_third_party && (flags & DIR_THIRD_PARTY) ? &out->unused_third_party_files
                                                                   : NULL;
    if (unused) {
        *unused += count_files(dir);
        return add_string(skipped, dir->path);
    }
    bool ok = true;
    for (size_t i = 0; ok && i < dir->count; i++) {
        const entry_t *entry = &dir->entries[i];
        if (entry->dir) {
            ok = emit(tree, entry->dir, flags & DIR_INHERITED, no_third_party, skipped, out);
        } else if (entry->wanted) {
            out->files[out->count++] = listed_file(tree, entry, flags);
        }
        if (is_module(entry)) {
            out->modules[out->module_count++] = listed_file(tree, entry, flags);
        }
    }
    return ok;
}

static int compare_strings(const void *left, const void *right) {
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

/* The same in one sorted list. */
static bool gather(const tree_t *tree, size_t offset, strings_t *out) {
    bool ok = true;
    for (int i = 0; ok && tree->walkers && i < tree->walker_count; i++) {
        const strings_t *part = (const void *)((const char *)&tree->walkers[i] + offset);
        for (size_t k = 0; ok && k < part->count; k++) {
            ok = add_string(out, part->items[k]);
        }
    }
    if (out->count) {
        qsort((void *)out->items, out->count, sizeof(*out->items), compare_strings);
    }
    return ok;
}

static bool report_links(const tree_t *tree, cbm_file_list_t *out) {
    enum { SHOWN = 5 };
    strings_t links = {0};
    bool ok = gather(tree, offsetof(walker_t, links), &links);
    out->links = links.count;
    if (ok && links.count) {
        add_line(&out->warnings,
                 "Links not followed (symbolic links, junctions), what is behind them is not indexed: %zu",
                 links.count);
        for (size_t i = 0; i < links.count && i < SHOWN; i++) {
            add_line(&out->warnings, "  %s", links.items[i]);
        }
    }
    free((void *)links.items);
    return ok;
}

static bool report_walk(const tree_t *tree, cbm_file_list_t *out) {
    size_t problems = 0, git_ignored = 0;
    for (int i = 0; tree->walkers && i < tree->walker_count; i++) {
        const walker_t *w = &tree->walkers[i];
        problems += w->problem_count;
        git_ignored += w->git_ignored_count;
        if (w->problems) {
            add_line(&out->warnings, "%.*s", (int)strlen(w->problems) - 1, w->problems);
        }
        if (w->git_ignored) {
            add_line(&out->warnings, "%.*s", (int)strlen(w->git_ignored) - 1, w->git_ignored);
        }
    }
    if (problems) {
        add_line(&out->warnings, "Folders not readable: %zu", problems);
    }
    if (git_ignored) {
        add_line(&out->warnings, "Folders left out because of .gitignore: %zu", git_ignored);
    }
    strings_t unreadable = {0};
    bool ok = gather(tree, offsetof(walker_t, unreadable), &unreadable);
    out->unreadable = unreadable.items;
    out->unreadable_count = unreadable.count;
    return report_links(tree, out) && ok;
}

static const char *absolute(CBMArena *arena, const char *base, const char *path) {
    bool relative = base && path[0] != '/' && path[0] != '\\' && !(path[0] && path[1] == ':');
    wchar_t *wide = cbm_utf8_to_wide(relative ? cbm_arena_sprintf(arena, "%s/%s", base, path) : path);
    DWORD need = wide ? GetFullPathNameW(wide, 0, NULL, NULL) : 0;
    wchar_t *full = need ? malloc(need * sizeof(*full)) : NULL;
    char *utf8 = full && GetFullPathNameW(wide, need, full, NULL) ? cbm_wide_to_utf8(full) : NULL;
    char *result = utf8 ? cbm_arena_strdup(arena, utf8) : NULL;
    size_t len = result ? strlen(result) : 0;
    for (size_t i = 0; i < len; i++) {
        result[i] = result[i] == '\\' ? '/' : result[i];
    }
    while (len > 1 && result[len - 1] == '/') {
        result[--len] = '\0';
    }
    free(wide);
    free(full);
    free(utf8);
    return result;
}

static cbm_ue_project_t *open_project(CBMArena *arena, const char *root, const char *uproject, cbm_file_list_t *out) {
    out->uproject = absolute(arena, root, uproject);
    cbm_ue_project_t *project = out->uproject ? cbm_ue_project_open(out->uproject) : NULL;
    if (!project) {
        add_line(&out->warnings, "The project file cannot be read: %s", uproject);
    }
    return project;
}

static int compare_left_out(const void *left, const void *right) {
    return strcmp(((const cbm_left_out_file_t *)left)->path, ((const cbm_left_out_file_t *)right)->path);
}

static bool add_left_out(const tree_t *tree, cbm_file_list_t *out) {
    size_t count = 0;
    for (int i = 0; i < tree->walker_count; i++) {
        count += tree->walkers[i].left_out.count / 2;
    }
    out->left_out_files = malloc((count + 1) * sizeof(*out->left_out_files));
    if (!out->left_out_files) {
        return false;
    }
    for (int i = 0; i < tree->walker_count; i++) {
        const strings_t *left_out = &tree->walkers[i].left_out;
        for (size_t k = 0; k < left_out->count; k += 2) {
            out->left_out_files[out->left_out_file_count++] =
                (cbm_left_out_file_t){left_out->items[k], left_out->items[k + 1]};
        }
    }
    qsort(out->left_out_files, count, sizeof(*out->left_out_files), compare_left_out);
    return true;
}

static bool finish_list(const cbm_file_list_opts_t *opts, const tree_t *tree, cbm_file_list_t *out) {
    size_t count = count_files(tree->top);
    out->files = malloc((count + 1) * sizeof(*out->files));
    out->modules = malloc((count_modules(tree->top) + 1) * sizeof(*out->modules));
    if (!out->files || !out->modules) {
        return false;
    }
    strings_t skipped = {0};
    bool ok =
        emit(tree, tree->top, 0, opts->third_party == CBM_THIRD_PARTY_NONE, &skipped, out) && add_left_out(tree, out);
    for (int i = 0; ok && i < tree->walker_count; i++) {
        const strings_t *dirs = &tree->walkers[i].skipped_dirs;
        for (size_t k = 0; ok && k < dirs->count; k++) {
            ok = add_string(&skipped, dirs->items[k]);
        }
    }
    if (skipped.count) {
        qsort((void *)skipped.items, skipped.count, sizeof(*skipped.items), compare_strings);
    }
    out->skipped_dir_paths = skipped.items;
    out->skipped_dirs = skipped.count;
    return ok;
}

bool cbm_file_list_build(const cbm_file_list_opts_t *opts, cbm_file_list_t *out) {
    memset(out, 0, sizeof(*out));
    memory_t *memory = calloc(1, sizeof(*memory));
    tree_t *tree = memory ? calloc(1, sizeof(*tree)) : NULL;
    if (!tree) {
        free(memory);
        return false;
    }
    cbm_arena_init(&memory->arena);
    memory->trees = tree;
    memory->tree_count = 1;
    out->memory = memory;
    const char *root = tree->root = absolute(&memory->arena, NULL, opts->root);
    if (!root) {
        return false;
    }
    cbm_ue_project_t *project = NULL;
    if (opts->uproject) {
        project = open_project(&memory->arena, root, opts->uproject, out);
        if (!project) {
            return false;
        }
        const char *dir = cbm_ue_project_dir(project);
        tree->keep = is_below(dir, root) && dir[strlen(root)] ? dir + strlen(root) + 1 : NULL;
    }
    cbm_gitignore_t *cbmignore = cbm_gitignore_load(cbm_arena_sprintf(&memory->arena, "%s/.cbmignore", root));
    tree->cbmignore = cbmignore;
    bool selects = opts->uproject || opts->find_uproject;
    tree->on_files = opts->on_files;
    tree->on_files_context = opts->on_files_context;
    tree->own_code = opts->third_party == CBM_THIRD_PARTY_ALL ? NULL : opts->own_code;
    tree->uncertain = (selects ? DIR_PLUGIN : 0) | (opts->third_party == CBM_THIRD_PARTY_NONE ||
                                                            (selects && opts->third_party == CBM_THIRD_PARTY_USED)
                                                        ? DIR_THIRD_PARTY
                                                        : 0);
    bool ok = walk(tree, opts->extensions, opts->threads);
    cbm_gitignore_free(cbmignore);
    tree->cbmignore = NULL;
    tree->keep = NULL;
    ok = report_walk(tree, out) && ok;

    strings_t descriptors = {0}, dirs = {0};
    if (ok && (project || opts->find_uproject)) {
        ok = collect(&memory->arena, tree, tree->top, &descriptors, &dirs);
        const char *found = ok && !project ? find_project(&descriptors, root, &out->warnings) : NULL;
        if (found) {
            project = open_project(&memory->arena, root, found, out);
        }
        /* realloc in apply_project may move the trees */
        ok = ok && (!project || apply_project(project, opts, memory, &descriptors, &dirs, out));
    }
    free(descriptors.items);
    free(dirs.items);
    cbm_ue_project_free(project);
    return ok && finish_list(opts, &memory->trees[0], out);
}

void cbm_file_list_free(cbm_file_list_t *list) {
    memory_t *memory = list->memory;
    for (size_t i = 0; memory && i < memory->tree_count; i++) {
        free_tree(&memory->trees[i]);
    }
    if (memory) {
        cbm_arena_destroy(&memory->arena);
        free(memory->trees);
        free(memory);
    }
    free(list->files);
    free(list->modules);
    free((void *)list->skipped_dir_paths);
    free((void *)list->unreadable);
    free(list->left_out_files);
    free(list->warnings);
    memset(list, 0, sizeof(*list));
}
