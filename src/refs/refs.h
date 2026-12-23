/* Who calls, uses or overrides what. Answers come from the index file of the name search (names/name_index.h), which
 * holds every source file as a stream of tokens. There is no stored graph: what a name at some place means is worked
 * out when somebody asks, from the declarations around it.
 *
 * Every answer says how certain it is. Places that could not be resolved are counted and given with the reason, and
 * when a limit was hit the answer is marked as incomplete. */
#ifndef CBM_REFS_H
#define CBM_REFS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cbm_refs cbm_refs_t;

/* NULL if the file is missing, damaged or of another version: then the index has to be built again, and `*why` says
 * what is wrong (it may be NULL). Checks the whole file. A later index at the same path is not noticed: open it anew.
 * `threads`: 0 = automatic. Every function below may be called from any thread; questions wait for each other. */
cbm_refs_t *cbm_refs_open(const char *index_path, int threads, const char **why);
void cbm_refs_close(cbm_refs_t *refs);

/* ---- questions ---- */

typedef enum {
    CBM_REF_CALL = 0,
    CBM_REF_CONSTRUCT, /* a constructor, or the type if it declares none */
    CBM_REF_NAMED,     /* a function named without a call: &A::f */
    CBM_REF_VALUE,     /* field, variable, enum member */
    CBM_REF_TYPE,
    CBM_REF_NAMESPACE,
    CBM_REF_MACRO,
    CBM_REF_UNKNOWN,  /* unresolved */
    CBM_REF_OVERRIDE, /* only in the answers about overrides */
    CBM_REF_USE_COUNT
} cbm_ref_use_t;

typedef struct {
    const char *name;        /* "AActor::Tick", "MoveTemp", "bReplicates", "UE_LOG" */
    uint32_t kinds;          /* of the symbol asked for: bit mask 1u << cbm_sym_kind_t, 0 = all */
    const char *declared_in; /* only symbols declared in files whose path starts like this, or NULL */
    uint32_t declared_at;    /* 0, or a line in the file declared_in: only the symbol whose declaration this is */
    const char *path_prefix; /* only places in files whose path starts like this, or NULL */
    uint32_t uses;           /* only these uses: bit mask 1u << cbm_ref_use_t, 0 = all that fit the question */
    bool no_unresolved;      /* count the unresolved places but do not list them */
    bool source;             /* also read the source files, for `column` and `text` of the listed hits */
    int offset, limit;       /* the part of the hits to list; limit 0 = numbers only */
    int most_per_level;      /* chains: functions followed per level, 0 = 300 */
    int time_limit_ms;       /* 0 = none */
    const volatile long *cancelled; /* stops when it is not 0; or NULL */
    bool operators; /* callees: also what operators call, as "==" and "->"; else `left_out` counts them */
    /* cbm_refs_uses(): only places that write the value, and those that give it one by its position: "T{1, 2}".
     * `left_out` counts the others, and `incomplete_reason` those of them that may let somebody else change it. */
    bool writes;
    /* Only this one of the symbols that the same name, kinds and declared_in stand for: its number in `targets`,
     * from 1. 0 = all. The answer then has this one target, and places that mean the others count as `other`. */
    int only_target;
    int memory_limit_mb; /* that this question may take; then it stops as if the time were up. 0 = 2048, below 0 = none
                          */
} cbm_ref_query_t;

/* ---- answers: all pointers are valid until cbm_ref_result_free() ---- */

typedef struct {
    const char *name, *scope, *path; /* `scope` is "" at file level; `path` is relative to the root */
    uint32_t line, end_line;
    uint16_t flags; /* CBM_SYMF_* */
    uint8_t kind;   /* cbm_sym_kind_t */
} cbm_ref_symbol_t;

/* What the name of the question stands for. Overloads are one target; a function and a macro of the same name, or
 * functions of different classes, are several. "ACharacter::GetWorld" stands for the function of the base class that
 * declares it, and a class can be named by an alias. */
typedef struct {
    cbm_ref_symbol_t symbol; /* the definition if there is one, else a declaration */
    int declarations;
    bool is_virtual;
    bool renamed;     /* the source says it with another name: FString::Len() stands in "class UE_STRING_CLASS" */
    uint64_t places;  /* cbm_refs_uses() and cbm_refs_callers(): how many of all hits mean this one */
    uint64_t likely;  /* of these: those with cbm_ref_hit_t.likely */
    int class_target; /* of a constructor: the target that is its class; -1 if none is */
} cbm_ref_target_t;

typedef enum {
    CBM_REF_EXACT = 0,
    CBM_REF_THROUGH_BASE, /* names the function of a base class: a virtual call that may arrive at the target */
    CBM_REF_UNRESOLVED,
    CBM_REF_CERTAINTY_COUNT
} cbm_ref_certainty_t;

typedef struct {
    const char *text;
    uint64_t places;
} cbm_ref_reason_t;

typedef struct {
    const char *path;
    uint32_t line;
    uint32_t column;                /* in bytes, from 1; 0 = not asked for, or the file has changed since */
    const char *text;               /* the line of the source, without blanks around it; NULL as for `column` */
    const cbm_ref_symbol_t *around; /* the function, macro, type ... the place stands in; NULL at file level */
    const cbm_ref_symbol_t *to;     /* the declaration that is meant; NULL if it is unresolved. If a macro or the header
                                     * tool declares it, the place is that of its type */
    const char *reason;             /* why it is unresolved, else NULL */
    int target;                     /* index in `targets`; -1 if unresolved, and for what a function calls */
    uint8_t use;                    /* cbm_ref_use_t */
    uint8_t certainty;              /* cbm_ref_certainty_t */
    bool called;                    /* arguments follow */
    /* A value: "x = 1", "x += 1", "x++", "x[0] = 1", "x(1)" in a constructor, or "MACRO(x)" if the macro does that.
     * Also "1" in "T{1}": then the place is that of the value, and no name stands there. */
    bool written;
    bool likely; /* one of several candidates, taken because it is nearer */
    /* chains only: the function `around` calls the one of the hit `next` from `places` places */
    int level; /* from 1 */
    int next;  /* index in the hits of the whole answer, offset not subtracted; -1 = the target itself */
    int places;
} cbm_ref_hit_t;

typedef struct {
    const cbm_ref_target_t *targets;
    int target_count; /* 0: there is no such symbol */
    const cbm_ref_hit_t *hits;
    int count;
    /* Of the whole answer, whatever `offset` and `limit` are. */
    uint64_t total; /* hits, unresolved ones included */
    uint64_t by_certainty[CBM_REF_CERTAINTY_COUNT];
    uint64_t left_out; /* they mean the target, but such uses were not asked for */
    /* Not in `total`: unresolved, but the number of arguments fits no declaration of the target, or it is a function
     * and the place takes a value, as "x.Name.y" does. If only writes were asked for: it writes nothing and hands
     * nothing to somebody who could. */
    uint64_t unlikely;
    uint64_t other;                /* places with this name that mean something else */
    uint64_t files;                /* that were looked at */
    bool incomplete;               /* something may be missing, and `incomplete_reason` says why */
    const char *incomplete_reason; /* NULL if complete */
    /* Why places are unresolved, the most frequent first, also those that are not listed. NULL if this was not counted.
     */
    const cbm_ref_reason_t *reasons;
    int reason_count;
    uint64_t likely;              /* of all resolved hits: those with cbm_ref_hit_t.likely, listed or not */
    uint64_t likely_through_base; /* of these: those with CBM_REF_THROUGH_BASE */
    /* Parts of `other`; the rest means other symbols, or declares them. */
    uint64_t own;        /* the declarations of the targets themselves, of a class also its constructors */
    uint64_t in_text;    /* names in the arguments of a macro that only makes a string of them */
    uint64_t local;      /* no symbol of the index: local variables, parameters */
    uint64_t annotation; /* words in UPROPERTY(...), UFUNCTION(...) and [[...]] */
    uint64_t made;       /* members of other classes that a macro declares, or the header tool */
    /* Chains: calls that lead to a function of the answer once more, or to the target: a circle or a second way. */
    uint64_t again;
    void *memory;
} cbm_ref_result_t;

/* They return false when out of memory, or when some source broke the resolver; `*out` is then empty. After the latter
 * every further question fails, too: close it and open it again. Hits are ordered by certainty, path and line. */

/* Only what the name stands for: `targets`. */
bool cbm_refs_targets(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* All places that mean the target. For what Unreal's header tool writes, the marked declaration stands: Foo() calls
 * Foo_Implementation() there, and a call of Execute_Foo() is one of Foo(). */
bool cbm_refs_uses(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* The same for calls: functions, constructors, macros with arguments, and unresolved places that look like a call. Also
 * calls that are written as an operator, "a == b" for "FName::operator==", or as a declaration, "FLock Lock(1);" and
 * "Field(1)" in a constructor. Of a class: who makes an object of it. An operator with many overloads can be asked for
 * with types of its parameters: "FArchive::operator<<(FName)". */
bool cbm_refs_callers(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* What the bodies of the target call, in the order of the source. */
bool cbm_refs_callees(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* Functions of derived classes that override the target: the place and `to` are their declarations, `around` is their
 * class. */
bool cbm_refs_overriders(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* Functions of base classes that the target overrides, the nearest class first. */
bool cbm_refs_overridden(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out);
/* Callers of callers, `levels` deep: one hit per function, `around` is the calling function and the place its first
 * call. With `down` what the target calls, what that calls and so on: then `to` is the function of the hit. A call
 * that stands outside of functions, as in the initialiser of a variable or a field, is a hit where the chain ends:
 * `around` is the variable, or NULL at file level. Hits are ordered by level. Operators are followed only from the
 * target itself, up: `incomplete_reason` says so where it matters. A function that is only named, as for a delegate,
 * counts as called. Unresolved calls are counted in `by_certainty`, but they are no hits. */
bool cbm_refs_chain(cbm_refs_t *refs, const cbm_ref_query_t *query, int levels, bool down, cbm_ref_result_t *out);

void cbm_ref_result_free(cbm_ref_result_t *result);
const char *cbm_ref_use_name(cbm_ref_use_t use); /* "call", "construct", "named", ... */

#ifdef __cplusplus
}
#endif

#endif
