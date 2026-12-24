#include "mcp/editor_text.h"

#include "foundation/win_utf8.h"
#include "names/name_source.h"
#include "names/name_text.h"
#include "names/pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *root, *text_path, *text;
    size_t text_len;
    cbm_editor_spot_t **sorted;
    int *starts; /* of each file in `sorted`, and the end */
} job_t;

static int compare_spots(const void *a, const void *b) {
    const cbm_editor_spot_t *x = *(cbm_editor_spot_t *const *)a, *y = *(cbm_editor_spot_t *const *)b;
    int order = strcmp(x->path, y->path);
    return order ? order : (x->line > y->line) - (x->line < y->line);
}

/* Where the symbol stands in its line. "A::A(int)" is the second one, and so is "Name Name(int)". */
static size_t find_name(const char *line, size_t len, const cbm_editor_spot_t *s) {
    size_t first = cbm_text_find(line, len, 0, s->name), size = strlen(s->name);
    for (size_t at = first; at < len && s->function; at = cbm_text_find(line, len, at + 1, s->name)) {
        size_t next = at + size;
        while (next < len && line[next] == ' ') {
            next++;
        }
        if (next < len && line[next] == '(') {
            return at;
        }
    }
    return first;
}

static void read_spot(cbm_editor_spot_t *s, const char *text, size_t len) {
    size_t start = cbm_text_line(text, len, s->line), size = cbm_text_line_length(text, len, start);
    size_t at = find_name(text + start, size, s), indent, length;
    if (start >= len) {
        return;
    }
    const char *line = cbm_text_trimmed_line(text, len, start, &indent, &length);
    s->indent = (uint32_t)indent;
    s->code = malloc(length + 1);
    if (s->code) {
        memcpy(s->code, line, length);
        s->code[length] = '\0';
    }
    if (at < size) {
        s->column = cbm_text_units(text + start, at) + 1;
        s->length = cbm_text_units(s->name, strlen(s->name));
        s->params = s->function ? cbm_text_parameters(text, len, start + at) : NULL;
    }
}

static void read_file(int file, void *context) {
    const job_t *job = context;
    const char *path = job->sorted[job->starts[file]]->path;
    cbm_source_t source = {0};
    const char *text = job->text;
    size_t len = job->text_len;
    if (!text || !job->text_path || _stricmp(path, job->text_path) != 0) {
        size_t size = strlen(job->root) + strlen(path) + 2;
        char *full = malloc(size);
        if (full) {
            snprintf(full, size, "%s/%s", job->root, path);
        }
        wchar_t *wide = full ? cbm_path_to_wide(full) : NULL;
        bool read = wide && cbm_source_read(&source, wide, 0) == CBM_SOURCE_OK;
        free(wide);
        free(full);
        text = read ? source.text : NULL;
        len = read ? source.len : 0;
    }
    for (int i = job->starts[file]; text && i < job->starts[file + 1]; i++) {
        read_spot(job->sorted[i], text, len);
    }
    cbm_source_free(&source);
}

void cbm_editor_read_spots(const char *root, cbm_editor_spot_t *spots, int count, const char *text_path,
                           const char *text, size_t text_len) {
    job_t job = {.root = root, .text_path = text_path, .text = text, .text_len = text_len};
    job.sorted = malloc(((size_t)count + 1) * sizeof(*job.sorted));
    job.starts = malloc(((size_t)count + 1) * sizeof(*job.starts));
    int files = 0;
    for (int i = 0; job.sorted && i < count; i++) {
        job.sorted[i] = &spots[i];
    }
    if (job.sorted && job.starts) {
        qsort(job.sorted, (size_t)count, sizeof(*job.sorted), compare_spots);
        for (int i = 0; i < count; i++) {
            if (!i || strcmp(job.sorted[i]->path, job.sorted[i - 1]->path) != 0) {
                job.starts[files++] = i;
            }
        }
        job.starts[files] = count;
        cbm_pool_for(files, 0, read_file, &job);
    }
    free(job.starts);
    free(job.sorted);
}

void cbm_editor_free_spots(cbm_editor_spot_t *spots, int count) {
    for (int i = 0; spots && i < count; i++) {
        free(spots[i].params);
        free(spots[i].code);
    }
    free(spots);
}
