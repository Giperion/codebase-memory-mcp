#ifndef CBM_GITIGNORE_INTERNAL_H
#define CBM_GITIGNORE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *pattern;
    bool negated;
    bool dir_only;
    bool rooted;
} gi_pattern_t;

enum { GI_MATCH_MAX_STEPS = 20000 };

/* Verdict of the last matching pattern: 1 ignored, -1 re-included, 0 none. */
int gi_core_match(const gi_pattern_t *rows, size_t count, const char *path, bool is_directory);

#endif
