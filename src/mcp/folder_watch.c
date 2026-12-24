#include "mcp/folder_watch.h"

#include "discover/discover.h"
#include "foundation/constants.h"
#include "foundation/win_utf8.h"
#include "mcp/editor_files.h"
#include "names/name_source.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BUFFER = 256 * 1024 /* also of the kernel: about 1,500 changes between two polls */ };

struct cbm_folder_watch {
    HANDLE folder;
    OVERLAPPED pending;
    bool waiting;
    bool config_changed;
    char *root;
    wchar_t *path; /* the same */
    FILE_ID_INFO id;
    const char **extensions; /* of C and C++; those of the user's config point into `config` */
    cbm_userconfig_t *config;
    DWORD *buffer;
};

/* Files that decide which others are indexed. */
static bool is_setting(const char *name) {
    static const char *const names[] = {".cbmignore", ".gitignore", ".codebase-memory.json"};
    static const char *const tails[] = {".uproject", ".uplugin", ".target.cs", ".build.cs"};
    size_t len = strlen(name);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (_stricmp(name, names[i]) == 0) {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); i++) {
        size_t tail = strlen(tails[i]);
        if (len > tail && _stricmp(name + len - tail, tails[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool has_extension(const cbm_folder_watch_t *w, const char *name) {
    size_t len = strlen(name);
    for (const char **e = w->extensions; e && *e; e++) {

        size_t tail = strlen(*e);
        if (len > tail && _stricmp(name + len - tail, *e) == 0) {
            return true;
        }
    }
    return false;
}

/* Is it in a folder that is full of what programs write? No list of files has it. */
static bool is_generated(const char *path) {
    static const char *const folders[] = {"Intermediate", "Saved", "Binaries", "DerivedDataCache"};
    for (const char *p = path, *end; (end = strchr(p, '/')) != NULL; p = end + 1) {
        size_t len = (size_t)(end - p);
        for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
            if (*p == '.' || (strlen(folders[i]) == len && _strnicmp(p, folders[i], len) == 0)) {
                return true;
            }
        }
    }
    return false;
}

static unsigned look_at(cbm_folder_watch_t *w, const FILE_NOTIFY_EXTENDED_INFORMATION *change) {
    if (change->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        /* A folder that comes or goes takes its files with it; that something changed in it, they say themselves. */
        return change->Action == FILE_ACTION_MODIFIED ? 0 : CBM_CHANGED_ALL;
    }
    char path[CBM_SZ_8K];
    int len = WideCharToMultiByte(CP_UTF8, 0, change->FileName, (int)(change->FileNameLength / sizeof(wchar_t)), path,
                                  sizeof(path) - 1, NULL, NULL);
    if (len <= 0) {
        return CBM_CHANGED_ALL;
    }
    path[len] = '\0';
    const char *text = path;
    for (char *p = path; *p; p++) {
        *p = *p == '\\' ? '/' : *p;
        text = *p == '/' ? p + 1 : text;
    }
    if (is_setting(text)) {
        w->config_changed |= _stricmp(text, ".codebase-memory.json") == 0;
        return CBM_CHANGED_ALL;
    }
    const cbm_userconfig_t *previous = cbm_get_user_lang_config();
    cbm_set_user_lang_config(w->config);
    CBMLanguage lang = cbm_language_for_filename(text);
    cbm_set_user_lang_config(previous);
    unsigned changed = lang == CBM_LANG_CSHARP || lang == CBM_LANG_RUST ? CBM_CHANGED_GRAPH : 0;
    if (change->Action != FILE_ACTION_MODIFIED && cbm_editor_lists(text) && !is_generated(path)) {
        changed |= CBM_CHANGED_FILES;
    }
    return changed | (!w->extensions || has_extension(w, text) ? CBM_CHANGED_SYMBOLS : 0);
}

static bool load_config(cbm_folder_watch_t *w) {
    free((void *)w->extensions);
    cbm_userconfig_free(w->config);
    w->config_changed = false;
    w->config = cbm_userconfig_load(w->root);
    const cbm_userconfig_t *previous = cbm_get_user_lang_config();
    cbm_set_user_lang_config(w->config);
    w->extensions = cbm_source_extensions();
    cbm_set_user_lang_config(previous);
    return w->extensions != NULL;
}

static bool start(cbm_folder_watch_t *w) {
    const DWORD wanted = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
                         FILE_NOTIFY_CHANGE_SIZE;
    HANDLE event = w->pending.hEvent;
    ResetEvent(event);
    w->pending = (OVERLAPPED){.hEvent = event};
    w->waiting = ReadDirectoryChangesExW(w->folder, w->buffer, BUFFER, TRUE, wanted, NULL, &w->pending, NULL,
                                         ReadDirectoryNotifyExtendedInformation);
    return w->waiting;
}

static HANDLE open_folder(const wchar_t *path, FILE_ID_INFO *id) {
    HANDLE folder = CreateFileW(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (folder != INVALID_HANDLE_VALUE && !GetFileInformationByHandleEx(folder, FileIdInfo, id, sizeof(*id))) {
        *id = (FILE_ID_INFO){0}; /* a file system without them: then all folders are the same */
    }
    return folder;
}

static void stop(cbm_folder_watch_t *w) {
    if (w->waiting) {
        DWORD bytes;
        CancelIoEx(w->folder, &w->pending);
        GetOverlappedResult(w->folder, &w->pending, &bytes, TRUE);
        w->waiting = false;
    }
    if (w->folder != INVALID_HANDLE_VALUE) {
        CloseHandle(w->folder);
        w->folder = INVALID_HANDLE_VALUE;
    }
}

cbm_folder_watch_t *cbm_folder_watch_open(const char *root) {
    cbm_folder_watch_t *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->path = cbm_path_to_wide(root);
    w->folder = w->path ? open_folder(w->path, &w->id) : INVALID_HANDLE_VALUE;
    w->pending.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    w->buffer = malloc(BUFFER);
    w->root = _strdup(root);
    if (w->folder == INVALID_HANDLE_VALUE || !w->pending.hEvent || !w->buffer || !w->root || !load_config(w) ||
        !start(w)) {
        cbm_folder_watch_close(w);
        return NULL;
    }
    return w;
}

/* A folder that gets another name is watched on, and a new one in its place is not. True if the root was gone or is
 * another folder now. */
static bool follow_root(cbm_folder_watch_t *w) {
    FILE_ID_INFO id;
    HANDLE folder = open_folder(w->path, &id);
    bool same =
        w->folder != INVALID_HANDLE_VALUE && folder != INVALID_HANDLE_VALUE && memcmp(&id, &w->id, sizeof(id)) == 0;
    if (same) {
        CloseHandle(folder);
        return false;
    }
    stop(w);
    w->folder = folder;
    w->id = id;
    if (folder != INVALID_HANDLE_VALUE && (!load_config(w) || !start(w))) {
        stop(w); /* the next poll tries again */
    }
    return true;
}

unsigned cbm_folder_watch_poll(cbm_folder_watch_t *w) {
    enum { MOST = 1000 };
    unsigned changed = 0;
    if (follow_root(w)) {
        return CBM_CHANGED_ALL;
    }
    for (int i = 0; i < MOST; i++) {
        DWORD bytes = 0;
        if (w->waiting && !GetOverlappedResult(w->folder, &w->pending, &bytes, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) {
                return changed;
            }
            bytes = 0;
        }
        if (!bytes) {
            changed = CBM_CHANGED_ALL; /* too many at once, or the watch broke */
        }
        for (const char *p = (const char *)w->buffer; bytes;) {
            const FILE_NOTIFY_EXTENDED_INFORMATION *change = (const void *)p;
            changed |= look_at(w, change);
            if (!change->NextEntryOffset) {
                break;
            }
            p += change->NextEntryOffset;
        }
        if ((w->config_changed && !load_config(w)) || !start(w)) {
            break; /* the next poll tries again */
        }
    }
    return CBM_CHANGED_ALL;
}

void cbm_folder_watch_close(cbm_folder_watch_t *w) {
    if (!w) {
        return;
    }
    stop(w);
    if (w->pending.hEvent) {
        CloseHandle(w->pending.hEvent);
    }
    free(w->buffer);
    free((void *)w->extensions);
    cbm_userconfig_free(w->config);
    free(w->path);
    free(w->root);
    free(w);
}
