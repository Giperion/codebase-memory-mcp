/* The state of the C/C++ scanner. Everything that a preprocessor branch may change lives in state_t, the scope stack
 * and the token buffer, so that "#else" can put it back. */

#define RARE __attribute__((noinline)) /* not worth a copy inside the loop that calls it */

enum {
    MAX_TOKENS = 512, /* of one declaration; the rest is dropped */
    MAX_SCOPES = 200,
    MAX_FRAMES = 200,
    MAX_RENAMES = 64,
    SAVE_BYTES = 1 << 20
};

typedef enum {
    T_NAME,
    T_KEYWORD,
    T_NUMBER,
    T_STRING,
    T_PUNCT,
    T_SCOPE,     /* :: */
    T_PARENS,    /* ( ... ) as a whole */
    T_SQUARES,   /* [ ... ] */
    T_ATTRIBUTE, /* [[ ... ]] */
    T_ANGLES,    /* template arguments */
    T_BRACES,    /* an initialiser */
    T_TYPE       /* a whole "struct X { ... }" before its declarators */
} token_kind_t;

enum { TF_CAPS = 1, TF_LINE_START = 2 }; /* no lower-case letter; first on its line */
enum { CH_ARROW = 'A', CH_AND = 'D', CH_OR = 'O', CH_COMPARE = 'E', CH_SHIFT = 'S' }; /* two-character operators */

typedef struct {
    uint32_t pos, end;
    uint8_t kind;
    uint8_t kw;
    char ch;
    uint8_t flags;
} token_t;

typedef enum { IN_NAMESPACE, IN_CLASS, IN_ENUM } scope_kind_t;

typedef struct {
    const char *name; /* as written in the source, to recognise constructors */
    uint32_t name_len;
    int32_t parent; /* symbol the members belong to */
    int32_t own;    /* symbol that ends with this scope, -1 = none */
    int32_t twin;   /* the same symbol opened by another preprocessor branch */
    uint32_t indent;
    uint16_t flags; /* for the declarators behind the closing brace */
    uint8_t kind;
    char close; /* '}', ')' or 0 = closed by a macro */
    bool type;  /* declarators may follow the closing brace */
    bool is_typedef;
    bool non_public;
    bool objc; /* @interface ... @end */
} scope_t;

typedef enum { IN_DECLARATION, IN_GROUP, IN_BODY, IN_BRACES } mode_t;

typedef struct {
    uint8_t mode;
    /* the declaration read so far */
    uint32_t serial;
    uint32_t count;
    uint32_t angles; /* depth of template arguments being skipped */
    uint32_t angles_pos;
    uint32_t template_pos; /* '<' of the first "template <" in front, 0 = none */
    uint16_t flags; /* CBM_SYMF_* collected from annotations */
    bool template_header;
    bool has_group;
    bool has_equals;
    bool in_operator;
    bool is_typedef;
    bool after_macro; /* an unknown macro call stood on the line before */
    bool quiet;       /* reports nothing: the constructor behind SLATE_BEGIN_ARGS */
    /* the bracket or brace being skipped */
    char open, close;
    uint32_t depth;
    uint32_t braces;                          /* inside parentheses */
    uint32_t recover;                         /* first ';' inside: where to go on if the bracket is never closed */
    int32_t group;                            /* its token, -1 = not recorded */
    uint32_t group_frames;                    /* conditionals open at the start of the bracket */
    int32_t body_first, body_last, body_twin; /* symbols that end with the body */
    uint32_t body_indent;
    uint32_t scopes; /* depth of the stack */
} state_t;

typedef struct {
    state_t state;
    uint32_t scopes_at, tokens_at; /* in the save area */
} snapshot_t;

typedef struct {
    snapshot_t before;
    snapshot_t branch; /* end of the first branch that changed the nesting */
    uint32_t save_top;
    bool saved, has_branch;
    bool taken;                       /* "#if 1": the other branches are dead */
    bool plain_c, mirror;             /* around the conditional */
    bool other_plain_c, other_mirror; /* behind its first "#else" or "#elif" */
} frame_t;

/* "#define UE_STRING_CLASS FString": the spelling of a class whose head uses the macro */
typedef struct {
    const char *macro;
    const char *name;
    uint32_t macro_len, name_len;
} rename_t;

typedef struct {
    const char *text;
    uint32_t len;
    uint32_t pos;
} slice_t;

/* Calls of one unknown macro in a row: ITEM(Red, 1) ITEM(Green, 2) ITEM(Blue, 3) */
enum { SERIES_MIN = 3 };
typedef struct {
    slice_t macro;
    slice_t names[SERIES_MIN]; /* first arguments, until there are enough of them */
    uint32_t count;
    bool known;       /* the names are those of earlier symbols: the calls only do something with them */
    uint32_t symbols; /* reported before the next call: another one in between ends the series */
    int32_t scope;
} series_t;

typedef struct {
    const void *owner;
    const char *path;
    const char *src, *end, *p;
    cbm_sym_sink_t *sink;
    bool plain_c; /* C++ keywords are names; not so inside "#ifdef __cplusplus" */
    bool mirror;  /* inside "#if !CPP": only a code generator reads it */
    bool header, recovering;
    bool broken;     /* braces did not balance */
    bool line_start; /* only blanks between the last line end and p */
    uint32_t line_pos, line;
    int64_t budget;                      /* bytes that may be read more than once */
    uint32_t entered;                    /* last position gone back to inside macro arguments: never twice to one */
    const char *indent_at, *indent_line; /* last position asked for by line_indent() and the start of its line */
    const char *old_style_body;          /* '{' of a K&R function whose parameter declarations are being read */
    uint32_t unclosed_raw;               /* raw strings without an end */
    bool split_names;                    /* a name goes on behind a backslash at the line end */
    bool digraphs;                       /* the source uses <% %> <: :> %: and must be translated */
    bool translated;                     /* that has been done */
    int32_t repeated;                    /* last symbol that was reported once more */
    uint32_t last_pos;                   /* largest name offset reported so far */
    uint32_t unnamed;                    /* symbols without a name: anonymous types, removed at the end */
    uint32_t frames, dead_frames, save_top;
    uint32_t rename_count;
    series_t series;
    state_t st;
    token_t tokens[MAX_TOKENS];
    scope_t scopes[MAX_SCOPES];
    frame_t frame[MAX_FRAMES];
    rename_t renames[MAX_RENAMES];
    char save[SAVE_BYTES] __attribute__((aligned(16)));
} scanner_t;

static inline uint32_t offset_of(const scanner_t *s, const char *p) {
    return (uint32_t)(p - s->src);
}
static inline scope_t *top_scope(scanner_t *s) {
    return s->st.scopes ? &s->scopes[s->st.scopes - 1] : NULL;
}
static inline bool in_class(const scanner_t *s) {
    return s->st.scopes && s->scopes[s->st.scopes - 1].kind == IN_CLASS;
}
static inline bool in_enum(const scanner_t *s) {
    return s->st.scopes && s->scopes[s->st.scopes - 1].kind == IN_ENUM;
}
static inline int32_t scope_symbol(const scanner_t *s) {
    return s->st.scopes ? s->scopes[s->st.scopes - 1].parent : -1;
}

static inline void new_declaration(scanner_t *s) {
    state_t *st = &s->st;
    st->mode = IN_DECLARATION;
    st->serial++;
    st->count = 0;
    st->angles = 0;
    st->flags = 0;
    st->template_pos = 0;
    st->template_header = st->has_group = st->has_equals = st->in_operator = false;
    st->is_typedef = st->after_macro = st->quiet = false;
}

/* Every byte that is read once more is paid for, so the time stays linear whatever the source looks like. False when
 * the budget is used up: then nothing may be read again. */
static inline bool spend(scanner_t *s, int64_t bytes) {
    s->budget -= bytes;
    return s->budget >= 0;
}

/* Line of a position. Positions are asked for in nearly ascending order, so the total is about one pass. */
static uint32_t line_at(scanner_t *s, uint32_t pos) {
    if (pos >= s->line_pos) {
        s->line += count_lines(s->src + s->line_pos, s->src + pos);
    } else {
        if (!spend(s, s->line_pos - pos)) {
            return s->line;
        }
        s->line -= count_lines(s->src + pos, s->src + s->line_pos);
    }
    s->line_pos = pos;
    return s->line;
}

static inline slice_t slice(const scanner_t *s, uint32_t pos, uint32_t end) {
    slice_t r = {s->src + pos, end - pos, pos};
    return r;
}

/* "void f(int a / #if A / ) { / #else / , int b) { / #endif" reads the part before the "#if" again and again.
 * Returns the symbol of the first time or -1. */
static int32_t find_repeated(const scanner_t *s, cbm_sym_kind_t kind, uint32_t pos) {
    enum { LOOK_BACK = 64 };
    uint32_t n = s->sink->count;
    if (pos > s->last_pos || !n) {
        return -1;
    }
    for (uint32_t i = n; i > 0 && n - i < LOOK_BACK; i--) {
        const cbm_symbol_t *sym = &s->sink->items[i - 1];
        if (sym->name_offset == pos && sym->kind == kind && sym->name_len) {
            return (int32_t)i - 1;
        }
    }
    return -1;
}

/* Parents always come before their members; a symbol that is reported once more keeps its first one. */
static void set_parent(scanner_t *s, int32_t index, int32_t parent) {
    if (index >= 0 && parent < index) {
        s->sink->items[index].parent = parent;
    }
}

/* "Fo\<line end>o" is Foo. */
static RARE slice_t join_lines(scanner_t *s, slice_t name) {
    char *copy = (char *)(uintptr_t)cbm_sym_sink_text(s->sink, name.text, name.len);
    if (!copy) {
        return name;
    }
    uint32_t len = 0;
    for (uint32_t i = 0; i < name.len; i++) {
        uint32_t line_end = i + 1 + (i + 1 < name.len && copy[i + 1] == '\r');
        if (copy[i] == '\\' && line_end < name.len && copy[line_end] == '\n') {
            i = line_end;
        } else {
            copy[len++] = copy[i];
        }
    }
    name.text = copy;
    name.len = len;
    return name;
}

static int32_t add_symbol(scanner_t *s, cbm_sym_kind_t kind, slice_t name, slice_t qualifier, uint32_t flags) {
    if (s->split_names && name.len && memchr(name.text, '\\', name.len)) {
        name = join_lines(s, name);
    }
    if (name.len && !(flags & CBM_SYMF_VIA_MACRO)) {
        int32_t repeated = find_repeated(s, kind, name.pos);
        if (repeated >= 0) {
            s->repeated = repeated;
            s->sink->items[repeated].flags |= (uint16_t)(flags & CBM_SYMF_DEFINITION);
            return repeated;
        }
    }
    int32_t index = cbm_sym_sink_add(s->sink);
    if (index < 0) {
        return -1;
    }
    cbm_symbol_t *sym = &s->sink->items[index];
    sym->name = name.text;
    sym->name_len = name.len;
    sym->name_offset = name.pos;
    sym->decl_offset = sym->end_offset = name.pos;
    sym->qualifier = qualifier.len ? qualifier.text : NULL;
    sym->qualifier_len = qualifier.len;
    sym->parent = scope_symbol(s);
    sym->line = sym->end_line = line_at(s, name.pos);
    sym->kind = (uint8_t)kind;
    flags |= s->st.flags | (s->mirror ? CBM_SYMF_MIRROR : 0);
    if (s->st.scopes && s->scopes[s->st.scopes - 1].non_public) {
        flags |= CBM_SYMF_NON_PUBLIC;
    }
    sym->flags = (uint16_t)flags;
    s->last_pos = name.pos > s->last_pos ? name.pos : s->last_pos;
    s->unnamed += name.len == 0;
    return index;
}

static void set_end_line(scanner_t *s, int32_t index, uint32_t line) {
    if (index >= 0 && s->sink->items[index].end_line < line) {
        s->sink->items[index].end_line = line;
    }
}

static void set_end_offset(scanner_t *s, int32_t index, uint32_t end) {
    if (index >= 0 && s->sink->items[index].end_offset < end) {
        s->sink->items[index].end_offset = end;
    }
}

/* NULL when nested too deeply. */
static scope_t *push_scope(scanner_t *s, scope_kind_t kind, int32_t own, char close) {
    if (s->st.scopes == MAX_SCOPES) {
        return NULL;
    }
    scope_t *scope = &s->scopes[s->st.scopes];
    memset(scope, 0, sizeof *scope);
    scope->parent = own >= 0 ? own : scope_symbol(s);
    scope->own = own;
    scope->twin = -1;
    scope->kind = (uint8_t)kind;
    scope->close = close;
    s->st.scopes++;
    return scope;
}
