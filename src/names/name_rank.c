#include "names/name_rank.h"

#include "names/name_match.h"

enum { STANDING_AT = 10, FINE_AT = 8, FAME_AT = 5, ORIGIN_AT = 3, SIZE_AT = 1 };

/* ---- files ---- */

enum { PLACE_OPEN = 0, PLACE_INNER, PLACE_SOURCE };
enum { ORIGIN_PROJECT = 0, ORIGIN_ENGINE, ORIGIN_TOOLS, ORIGIN_PLUGIN };

/* What the name of a folder says about the code in it. */
typedef enum {
    FOLDER_ASIDE = 1 << 0, /* repeats names of the real code: tests, samples, programs with their own basic types */
    FOLDER_TOOLS = 1 << 1,
    FOLDER_INNER = 1 << 2,   /* not for the users of a library */
    FOLDER_FOREIGN = 1 << 3, /* for a platform that is not Windows */
    FOLDER_WINDOWS = 1 << 4
} folder_t;

static const struct {
    const char *name;
    folder_t kind;
} folders[] = {
    {"Tests", FOLDER_ASIDE},        {"Test", FOLDER_ASIDE},     {"Extras", FOLDER_ASIDE},
    {"Programs", FOLDER_ASIDE},     {"Samples", FOLDER_ASIDE},  {"Examples", FOLDER_ASIDE},
    {"Developer", FOLDER_TOOLS},    {"Editor", FOLDER_TOOLS},   {"Experimental", FOLDER_TOOLS},
    {"Private", FOLDER_INNER},      {"Internal", FOLDER_INNER}, {"detail", FOLDER_INNER},
    {"details", FOLDER_INNER},      {"impl", FOLDER_INNER},     {"Windows", FOLDER_WINDOWS},
    {"Android", FOLDER_FOREIGN},    {"IOS", FOLDER_FOREIGN},    {"TVOS", FOLDER_FOREIGN},
    {"VisionOS", FOLDER_FOREIGN},   {"Mac", FOLDER_FOREIGN},    {"MacOS", FOLDER_FOREIGN},
    {"Apple", FOLDER_FOREIGN},      {"Darwin", FOLDER_FOREIGN}, {"Linux", FOLDER_FOREIGN},
    {"LinuxArm64", FOLDER_FOREIGN}, {"Unix", FOLDER_FOREIGN},   {"Posix", FOLDER_FOREIGN},
    {"FreeBSD", FOLDER_FOREIGN},    {"PS4", FOLDER_FOREIGN},    {"PS5", FOLDER_FOREIGN},
    {"XboxOne", FOLDER_FOREIGN},    {"Switch", FOLDER_FOREIGN}, {"Wasm", FOLDER_FOREIGN},
};

static uint32_t folder_kind(const char *name, size_t len) {
    static const char tail[] = "Tests"; /* also the module of the tests of something: ChaosTests */
    size_t tail_len = sizeof(tail) - 1;
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
        const char *known = folders[i].name;
        if (cbm_name_lower(known[0]) == cbm_name_lower(name[0]) && strlen(known) == len &&
            _strnicmp(name, known, len) == 0) {
            return folders[i].kind;
        }
    }
    return len > tail_len && memcmp(name + len - tail_len, tail, tail_len) == 0 ? FOLDER_ASIDE : 0;
}

static uint32_t path_kinds(const char *path) {
    static const char templates[] = "Templates/"; /* the project templates beside the engine */
    uint32_t kinds = _strnicmp(path, templates, sizeof(templates) - 1) == 0 ? FOLDER_ASIDE : 0;
    for (const char *slash; (slash = strchr(path, '/')) != NULL; path = slash + 1) {
        kinds |= slash > path ? folder_kind(path, (size_t)(slash - path)) : 0;
    }
    return kinds;
}

static const char *const source_tails[] = {".cpp", ".c", ".cc", ".cxx", ".mm", ".m", NULL};
/* ISPC repeats the basic types of C++ for its kernels. */
static const char *const kernel_tails[] = {".ispc", ".isph", NULL};

static bool ends_with_any(const char *path, const char *const *tails) {
    const char *dot = strrchr(path, '.');
    while (dot && *tails && _stricmp(dot, *tails) != 0) {
        tails++;
    }
    return dot && *tails;
}

static bool is_in_project(const char *path, const char *project) {
    size_t len = project ? strlen(project) : 0;
    return len && (strcmp(project, ".") == 0 || (_strnicmp(path, project, len) == 0 && path[len] == '/'));
}

void ni_rank_file(ni_new_file_t *file, const char *project) {
    file->flags |= is_in_project(file->path, project) ? CBM_FILEF_PROJECT : 0;
    bool own = file->flags & CBM_FILEF_PROJECT;
    uint32_t kinds = path_kinds(file->path);
    file->aside = (file->flags & CBM_FILEF_THIRD_PARTY) || (!own && (kinds & FOLDER_ASIDE));
    file->foreign = ((kinds & FOLDER_FOREIGN) && !(kinds & FOLDER_WINDOWS)) || ends_with_any(file->path, kernel_tails);
    file->place = ends_with_any(file->path, source_tails) ? PLACE_SOURCE
                  : kinds & FOLDER_INNER                  ? PLACE_INNER
                                                          : PLACE_OPEN;
    file->origin = own                              ? ORIGIN_PROJECT
                   : file->flags & CBM_FILEF_PLUGIN ? ORIGIN_PLUGIN
                   : kinds & FOLDER_TOOLS           ? ORIGIN_TOOLS
                                                    : ORIGIN_ENGINE;
}

/* ---- symbols ---- */

typedef enum {
    FINE_TYPE = 0,
    FINE_ALIAS,
    FINE_MACRO,
    FINE_FUNCTION,
    FINE_CONSTRUCTOR, /* from here on NI_STEP_VALUE */
    FINE_VALUE,
    FINE_NAMESPACE
} fine_t;

static fine_t fine_of(uint32_t kind, bool constructor) {
    switch (kind) {
    case CBM_SYM_CLASS:
    case CBM_SYM_STRUCT:
    case CBM_SYM_UNION:
    case CBM_SYM_INTERFACE:
    case CBM_SYM_ENUM:
        return FINE_TYPE;
    case CBM_SYM_ALIAS:
    case CBM_SYM_DELEGATE:
        return FINE_ALIAS;
    case CBM_SYM_MACRO:
        return FINE_MACRO;
    case CBM_SYM_FUNCTION:
    case CBM_SYM_METHOD:
    case CBM_SYM_TEST:
        return constructor ? FINE_CONSTRUCTOR : FINE_FUNCTION; /* a constructor tells no more than its class */
    case CBM_SYM_NAMESPACE:
        return FINE_NAMESPACE;
    default:
        return FINE_VALUE;
    }
}

enum { FAME_BEST = 0, FAME_GLOBAL = 4 /* a function outside of any type */, FAME_WORST = 7, FAMOUS = 2 };

/* 0 for the most famous: 512 forward declarations and more, 7 for less than 8. */
static uint32_t fame_of(const ni_fame_t *fame) {
    uint32_t declared = (uint32_t)fame->forwards >> 3;
    uint32_t bits = declared ? 32 - (uint32_t)__builtin_clz(declared) : 0;
    return bits < FAME_WORST ? FAME_WORST - bits : FAME_BEST;
}

void ni_count_fame(const ni_new_file_t *file, const ni_new_symbol_t *symbol, ni_fame_t *name) {
    if (symbol->flags & CBM_SYMF_FORWARD) {
        InterlockedIncrementNoFence(&name->forwards);
    } else if (symbol->kind == CBM_SYM_FUNCTION && !symbol->scope && file->place == PLACE_OPEN) {
        InterlockedIncrementNoFence(&name->open_functions);
    }
}

/* Type.h for FType, or type.h for type. */
static bool is_home(const char *path, const ni_new_name_t *type) {
    const char *slash = strrchr(path, '/');
    const char *file = slash ? slash + 1 : path;
    uint32_t len = (uint32_t)strcspn(file, ".");
    for (uint32_t skip = 0; skip <= cbm_name_prefix_len(type->text, type->len); skip++) {
        if (len == type->len - skip && _strnicmp(file, type->text + skip, len) == 0) {
            return true;
        }
    }
    return false;
}

static uint32_t size_rank(const ni_new_file_t *file, const ni_new_symbol_t *symbol, const ni_new_name_t *name) {
    enum { UNKNOWN_SIZE = 1 }; /* a type named by a macro: the lines are those of the macro */
    uint32_t lines = symbol->end_line > symbol->line ? symbol->end_line - symbol->line : 0;
    if (lines >= 500 || is_home(file->path, name)) {
        return 0;
    }
    return symbol->flags & CBM_SYMF_VIA_MACRO ? UNKNOWN_SIZE : lines >= 100 ? 1 : lines >= 20 ? 2 : 3;
}

static ni_step_t step_of(const ni_new_file_t *file, const ni_new_symbol_t *symbol, fine_t fine) {
    bool source_macro = (symbol->flags & CBM_SYMF_VIA_MACRO) && file->place == PLACE_SOURCE;
    bool only_here = file->place == PLACE_SOURCE || (file->place == PLACE_INNER && symbol->scope);
    if (symbol->flags & CBM_SYMF_FORWARD) {
        return NI_STEP_FORWARD + file->aside;
    }
    if (fine >= FINE_CONSTRUCTOR) {
        return NI_STEP_VALUE + (file->aside || (symbol->flags & CBM_SYMF_MIRROR));
    }
    if (symbol->flags & CBM_SYMF_MIRROR) {
        return NI_STEP_MIRROR;
    }
    bool declared = fine == FINE_FUNCTION && !(symbol->flags & CBM_SYMF_DEFINITION);
    if (file->aside) {
        return NI_STEP_THIRD_PARTY + declared;
    }
    if (file->foreign || source_macro || (fine != FINE_FUNCTION && only_here)) {
        return NI_STEP_HIDDEN;
    }
    return NI_STEP_DEFINITION + declared;
}

static uint32_t standing_of(const ni_new_file_t *file, const ni_new_symbol_t *symbol, fine_t fine, uint32_t fame,
                            const ni_fame_t *name) {
    enum { WORST = 3 };
    if (file->foreign || (symbol->flags & CBM_SYMF_MIRROR)) {
        return WORST;
    }
    if (fine >= FINE_CONSTRUCTOR) {
        return file->place;
    }
    if (symbol->kind == CBM_SYM_METHOD) {
        return fame > FAMOUS;
    }
    if (fine == FINE_FUNCTION && !symbol->scope && name->open_functions) {
        return 0; /* the definition in a source file of what a header offers */
    }
    bool open = file->place == PLACE_OPEN;
    bool local = symbol->scope || (fine == FINE_FUNCTION && !open && (symbol->flags & CBM_SYMF_STATIC));
    return (local ? 2 : 0) + !open;
}

uint16_t ni_rank_symbol(const ni_new_file_t *file, const ni_new_symbol_t *symbol, const ni_new_name_t *name,
                        const ni_new_name_t *scope, const ni_fame_t *fame, const ni_fame_t *scope_fame) {
    bool constructor = scope && scope->len == name->len && memcmp(scope->text, name->text, name->len) == 0;
    fine_t fine = fine_of(symbol->kind, constructor);
    uint32_t known = fine == FINE_TYPE ? fame_of(fame) : scope ? fame_of(scope_fame) : FAME_GLOBAL;
    uint32_t size = fine <= FINE_ALIAS ? size_rank(file, symbol, name)
                                       : fine == FINE_CONSTRUCTOR && !(symbol->flags & CBM_SYMF_DEFINITION);
    uint32_t detail = standing_of(file, symbol, fine, known, fame) << STANDING_AT;
    detail |= (uint32_t)(fine < FINE_CONSTRUCTOR ? fine : fine - FINE_CONSTRUCTOR) << FINE_AT;
    detail |= known << FAME_AT | (uint32_t)file->origin << ORIGIN_AT | size << SIZE_AT;
    detail |= (symbol->flags & CBM_SYMF_VIA_MACRO) != 0;
    return (uint16_t)(step_of(file, symbol, fine) << NI_DETAIL_BITS | detail);
}

bool ni_order_is_minor_function(uint32_t order, uint32_t kind) {
    return kind == CBM_SYM_METHOD || (kind == CBM_SYM_FUNCTION && (order >> STANDING_AT & 3) != 0);
}

bool ni_order_is_famous_type(uint32_t order) {
    return ni_order_step(order) == NI_STEP_DEFINITION && (order >> FINE_AT & 3) == FINE_TYPE &&
           (order >> FAME_AT & 7) <= FAMOUS;
}
