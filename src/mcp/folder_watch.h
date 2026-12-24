/* Notices changes below a folder, so that an index is only checked when something happened. Windows collects the
 * notifications by itself: no thread, no work until somebody asks. */
#ifndef CBM_FOLDER_WATCH_H
#define CBM_FOLDER_WATCH_H

typedef struct cbm_folder_watch cbm_folder_watch_t;

enum {
    CBM_CHANGED_SYMBOLS = 1, /* what the index of C and C++ depends on */
    CBM_CHANGED_GRAPH = 2,   /* the same for the graph of C# and Rust */
    CBM_CHANGED_FILES = 4,   /* a file that cbm_editor_lists() came or went */
    CBM_CHANGED_ALL = 7
};

/* NULL if the file system does not tell. The thread that opens or polls must not end before the next poll. */
cbm_folder_watch_t *cbm_folder_watch_open(const char *root);
/* What happened since the last call: CBM_CHANGED_*. If Windows lost notifications, or while the folder is gone, all of
 * it. */
unsigned cbm_folder_watch_poll(cbm_folder_watch_t *watch);
void cbm_folder_watch_close(cbm_folder_watch_t *watch);

#endif
