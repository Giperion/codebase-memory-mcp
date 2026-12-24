/* What a *.Build.cs says about headers that nobody includes: UnrealBuildTool puts them in front of every C++ source of
 * the module (UEBuildModuleCPP.SetupPrecompiledHeaders). */
#ifndef CBM_UE_MODULE_H
#define CBM_UE_MODULE_H

#include "foundation/arena.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *path; /* relative to the folder of the module, forward slashes, "../" possible */
    bool likely;      /* only under a condition, or one of several */
} cbm_forced_header_t;

enum { CBM_FORCED_HEADERS = 8 };

typedef struct {
    cbm_forced_header_t headers[CBM_FORCED_HEADERS];
    size_t count;
} cbm_ue_module_t;

/* PrivatePCHHeaderFile, unless PCHUsage says that the sources include it themselves or that there is none, and
 * ForceIncludeFiles. A path that is put together from more than constants is left out. */
void cbm_ue_module_read(CBMArena *arena, const char *text, cbm_ue_module_t *out);

/* `path` as written in a *.Build.cs in the folder `dir`, as a path relative to the same root as `dir`. NULL if it
 * leaves the root or memory runs out. */
const char *cbm_ue_module_path(CBMArena *arena, const char *dir, const char *path);

#endif
