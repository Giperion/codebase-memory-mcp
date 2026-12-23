/* Shared by the parts of the C/C++ module: keywords, the macro table and the two builds of the scanner core. */
#ifndef CBM_CPP_INTERNAL_H
#define CBM_CPP_INTERNAL_H

#include "lang/lang.h"
#include "lang/name_hash.h"

typedef enum {
    KW_NONE = 0,
    KW_TYPE,       /* int, void, auto, ... */
    KW_TYPE_PAREN, /* decltype(...), typeof(...) */
    KW_CV,         /* const, volatile, restrict */
    KW_SPEC,       /* inline, constexpr, typename, __forceinline, ... */
    KW_ATTR_PAREN, /* alignas(...), __declspec(...), __attribute__(...), noexcept(...) */
    KW_STATIC,
    KW_EXTERN,
    KW_VIRTUAL,
    KW_FRIEND,
    KW_EXPLICIT,
    KW_TYPEDEF,
    KW_USING,
    KW_NAMESPACE,
    KW_TEMPLATE,
    KW_CLASS,
    KW_STRUCT,
    KW_UNION,
    KW_INTERFACE,
    KW_ENUM,
    KW_OPERATOR,
    KW_ACCESS,
    KW_TRAIL, /* override, final */
    KW_REQUIRES,
    KW_CONCEPT,
    KW_EXPORT,
    KW_DEFAULT, /* default, delete */
    KW_TRY,
    KW_VALUE, /* this, nullptr, sizeof, new, ...: only inside expressions */
    KW_STMT   /* return, if, static_assert, ...: never starts a declaration of interest */
} cpp_kw_t;

cpp_kw_t cpp_keyword(const char *text, uint32_t len, bool plain_c);

typedef enum {
    MA_ATTR = 1,    /* an annotation: removed from the declaration, may set flags */
    MA_NAME,        /* declares a name; a body in braces may follow */
    MA_BODY,        /* as MA_NAME, but only when a body follows */
    MA_OPEN,        /* opens the scope of a type or namespace that ends with an MA_CLOSE macro */
    MA_OPEN_ARGS,   /* the same for SLATE_BEGIN_ARGS: a constructor's initialisers and body follow */
    MA_CLOSE,       /* ends the innermost scope of MA_OPEN */
    MA_CLASS_BRACE, /* class head: the scope is the block in braces that follows */
    MA_ENUM_BRACE,  /* the same for an enumeration */
    MA_CLASS_ARGS,  /* the members are the second argument: M(Name, (int a; int b;)) */
    MA_ENUM_ARGS,   /* the enumerators are the other arguments: M(Name, A = 1, B) */
    MA_TERMINATES,  /* stands for the body at the end of a declaration: PURE_VIRTUAL(A::f, return 0;) */
    MA_NAMESPACE    /* the block in braces that follows is a namespace, named if the macro has an argument */
} cpp_macro_action_t;

enum {
    ARG_STRING = 100, /* the first string literal */
    ARG_NONE = 101,
    /* Members of the symbol of the first row: */
    ARG_TUPLES = 102, /* the name in every "(type, name, ...)" */
    ARG_PAIRS = 103,  /* every second argument from number `qual` on: "type, name, type, name" */
    ARG_EACH = 104    /* all of them, without a symbol around: "name, name, name" */
};

/* One row of the macro table. Rows with equal patterns stand together and all of them apply. */
typedef struct {
    const char *pattern; /* exact name, or a pattern with '*'; the first matching pattern wins */
    const char *format;  /* NULL: the argument itself; otherwise "$0" ... "$9" stand for arguments, and with "!2" the
                          * row applies only to a call without argument 2 */
    uint8_t action;
    uint8_t kind; /* cbm_sym_kind_t */
    uint8_t arg;  /* argument with the name, or ARG_* */
    uint8_t qual; /* argument with the scope of the name, ARG_NONE = none */
    uint16_t flags;
} cpp_macro_t;

/* First row for the macro, NULL if the table does not know it. `*rows` = number of rows that apply. */
const cpp_macro_t *cpp_macro_find(const char *text, uint32_t len, int *rows);

/* Of a macro in "#include MACRO(File.h)": the path that it makes, with "$0" for its first argument. NULL: unknown. */
const char *cpp_include_format(const char *text, uint32_t len);

/* An unknown macro whose name says that its arguments exist already: IMPLEMENT_..., REGISTER_..., MOCK_... */
bool cpp_macro_uses_names(const char *text, uint32_t len);

/* The table knows the name although it is not written in capital letters. */
bool cpp_macro_is_mixed_case(const char *text, uint32_t len);

/* 0 where a code generator reads the source instead of a compiler: "#if !CPP" */
extern const char cpp_compiled_macro[];

/* Keywords by the hash of their text, open addressing; hash 0 = empty. */
enum { CPP_TOKEN_SLOTS = 512 };
typedef struct {
    uint64_t hash;
    uint16_t token; /* see cpp_tokens.h */
    bool cpp_only;  /* an ordinary name in a .c file */
} cpp_token_slot_t;
extern cpp_token_slot_t cpp_token_slots[CPP_TOKEN_SLOTS];
static inline uint32_t cpp_token_slot(uint64_t hash) {
    return (uint32_t)(hash >> 40) % CPP_TOKEN_SLOTS;
}

/* Builds the lookup tables once; safe from any thread. */
void cpp_tables_init(void);

/* The same source, compiled for two instruction sets. `recover` uses the indentation to repair unbalanced braces.
 * Returns false when braces or parentheses did not balance. */
bool cpp_scan_sse2(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink, bool recover);
bool cpp_scan_avx2(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink, bool recover);

/* The tokens of a source without its symbols, see cbm_lang_module_t.tokenize. */
void cpp_tokenize_sse2(const char *source, size_t len, bool plain_c, cbm_token_sink_t *out);
void cpp_tokenize_avx2(const char *source, size_t len, bool plain_c, cbm_token_sink_t *out);
/* Fills places and links from the tokens. */
void cpp_place_symbols(const cbm_sym_sink_t *symbols, cbm_token_sink_t *out);

#endif
