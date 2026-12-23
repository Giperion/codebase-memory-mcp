/* The interface of a language module: source text in, symbols out.
 *
 * One module per language, one table entry per module (lang.c). Nothing here is specific to C++: a scope is a chain of
 * parent symbols, kinds are the common ones. A module never does I/O, never allocates per symbol outside the sink,
 * and must cope with any bytes: broken code, half-edited files, unknown macros. It reports what it recognised. */
#ifndef CBM_LANG_H
#define CBM_LANG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    CBM_SYM_NAMESPACE = 1, /* namespace, module, package */
    CBM_SYM_CLASS,
    CBM_SYM_STRUCT,
    CBM_SYM_UNION,
    CBM_SYM_INTERFACE, /* interface, trait, protocol, concept */
    CBM_SYM_ENUM,
    CBM_SYM_ENUM_MEMBER,
    CBM_SYM_FUNCTION,
    CBM_SYM_METHOD, /* also constructors, destructors, operators of a type */
    CBM_SYM_FIELD,
    CBM_SYM_PROPERTY, /* with accessors, as in C# */
    CBM_SYM_VARIABLE,
    CBM_SYM_ALIAS,    /* typedef, using X = ..., type X = ... */
    CBM_SYM_DELEGATE, /* C# delegate, DECLARE_*DELEGATE* */
    CBM_SYM_MACRO,
    CBM_SYM_TEST, /* a test case named by a test framework */
    CBM_SYM_KIND_COUNT
} cbm_sym_kind_t;

enum {
    CBM_SYMF_DEFINITION = 1u << 0, /* has a body or is the defining occurrence; clear for a mere declaration */
    CBM_SYMF_FORWARD = 1u << 1,    /* forward declaration of a type */
    CBM_SYMF_VIA_MACRO = 1u << 2,  /* the name comes from a macro invocation (delegates, log categories, tests ...) */
    CBM_SYMF_REFLECTED = 1u << 3,  /* marked for reflection: UCLASS, UPROPERTY, attributes ... */
    CBM_SYMF_DEPRECATED = 1u << 4,
    CBM_SYMF_EXPORTED = 1u << 5, /* visible outside its module: *_API, pub, public type */
    CBM_SYMF_STATIC = 1u << 6,
    CBM_SYMF_VIRTUAL = 1u << 7,
    CBM_SYMF_TEMPLATE = 1u << 8,
    CBM_SYMF_NON_PUBLIC = 1u << 9, /* private or protected member */
    CBM_SYMF_MIRROR = 1u << 10     /* read by a code generator only and never compiled: a copy of the real thing */
};

typedef struct {
    const char *name;      /* points into the source or into the sink's text arena; not terminated */
    const char *qualifier; /* scope written at the definition itself, "A::B" in "void A::B::f() {}"; NULL if none */
    uint32_t name_len;
    uint32_t qualifier_len;
    int32_t parent;       /* index of the enclosing symbol in the same sink, -1 at file level */
    uint32_t name_offset; /* byte offset in the file of the name, or of the macro argument it was made from */
    uint32_t decl_offset; /* where the declaration starts, with "template <" but without annotations; for a name that a
                           * macro call makes: the '(' of the call */
    uint32_t body_offset; /* its '{', 0 = none */
    uint32_t end_offset;  /* behind its last character */
    uint32_t line;     /* 1-based line of the name; of the body if the name comes last: typedef struct { ... } Name */
    uint32_t end_line; /* last line of the definition */
    uint16_t flags;    /* CBM_SYMF_* */
    uint8_t kind;      /* cbm_sym_kind_t */
} cbm_symbol_t;

/* Per-thread output buffer, reused from file to file. */
typedef struct {
    cbm_symbol_t *items;
    uint32_t count;
    uint32_t cap;
    char *text; /* arena for names that are not a slice of the source; blocks never move while a file is scanned */
    size_t text_used;
    size_t text_cap;
    void *scratch; /* one malloc block of the module that ran last; its first field is a pointer that identifies it */
    bool failed;   /* out of memory: the results are incomplete */
} cbm_sym_sink_t;

void cbm_sym_sink_init(cbm_sym_sink_t *sink);
void cbm_sym_sink_reset(cbm_sym_sink_t *sink); /* keep the memory, drop the symbols */
void cbm_sym_sink_free(cbm_sym_sink_t *sink);
/* Appends a zeroed symbol and returns its index, or -1. */
int32_t cbm_sym_sink_add(cbm_sym_sink_t *sink);
/* Copies text into the arena. NULL when out of memory. */
const char *cbm_sym_sink_text(cbm_sym_sink_t *sink, const char *text, size_t len);

/* ---- references: the source as tokens ----
 * A language that has them can be asked who uses a name (refs/refs.h). A token below CBM_FIRST_NAME means whatever the
 * language wants; the others are names: names[token - CBM_FIRST_NAME]. */
enum { CBM_FIRST_NAME = 256, CBM_MAX_FILE_NAMES = 65536 - CBM_FIRST_NAME };

typedef struct {
    const char *text; /* points into the source; not terminated */
    uint64_t hash;    /* cbm_name_hash() */
    uint32_t len;
} cbm_token_name_t;

enum {
    CBM_PLACE_QUALIFIED = 1, /* the scope is written at the definition itself: "A::f" */
    CBM_PLACE_MADE = 2,      /* the name does not stand at `name`: a macro makes it */
    CBM_PLACE_OPEN = 4       /* its members belong to the scope around as well: a plain enum */
};
typedef struct {
    uint32_t name, decl, body, end; /* token numbers; body: its '{', UINT32_MAX = none; end: behind it */
    uint8_t marks;                  /* CBM_PLACE_* */
} cbm_token_place_t;

/* Per-thread output buffer, reused from file to file. */
typedef struct {
    uint16_t *tokens;
    uint32_t *positions; /* of each token: byte offset in the source */
    uint32_t count, cap;
    uint8_t *lines; /* tokens on each line; 255 = 255 of them and more in the next entry */
    uint32_t line_count, line_cap;
    cbm_token_name_t *names; /* each name of the file once */
    uint32_t name_count, name_cap;
    cbm_token_place_t *places; /* one per symbol */
    uint32_t place_count, place_cap;
    uint16_t *links; /* index in `names`: files that the source includes, as written */
    uint32_t link_count, link_cap;
    void *scratch;  /* one malloc block of the module */
    bool truncated; /* more than CBM_MAX_FILE_NAMES names: the last ones are missing */
    bool failed;    /* out of memory */
} cbm_token_sink_t;

void cbm_token_sink_init(cbm_token_sink_t *sink);
void cbm_token_sink_reset(cbm_token_sink_t *sink); /* keep the memory, drop the contents */
void cbm_token_sink_free(cbm_token_sink_t *sink);

typedef struct {
    const char *name;              /* "c++", stable: stored in the index */
    const char *const *extensions; /* with the dot, lower case, NULL-terminated */
    const char *scope_separator;   /* "::" or "." */
    /* `source` has `len` bytes followed by at least 32 readable zero bytes. `path` is for diagnostics and for rules
     * that depend on the file name; it may be NULL. */
    void (*scan)(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink);
    /* The same source as tokens, after scan() gave its symbols. NULL if the language has no references. */
    void (*tokenize)(const char *path, const char *source, size_t len, const cbm_sym_sink_t *symbols,
                     cbm_token_sink_t *out);
} cbm_lang_module_t;

/* All modules, NULL-terminated. A module without scan() (C#, Rust, Verse later) is not listed until it has one. */
extern const cbm_lang_module_t *const cbm_lang_modules[];
const cbm_lang_module_t *cbm_lang_for_path(const char *path); /* by extension, any case; NULL if unknown */
const char *cbm_sym_kind_name(cbm_sym_kind_t kind);           /* "class", "enum_member", ... */

/* Writes the chain of enclosing names of a symbol, joined by `separator` and followed by its qualifier, without the
 * name itself. Returns the length it needs without the terminator, as snprintf does. */
size_t cbm_sym_scope(const cbm_sym_sink_t *sink, int32_t index, const char *separator, char *out, size_t cap);
/* One line per symbol: path, line, kind, scope, name, separated by tabs. */
void cbm_sym_print_tsv(FILE *out, const char *path, const cbm_lang_module_t *lang, const cbm_sym_sink_t *sink);

#endif
