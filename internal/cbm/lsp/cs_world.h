/*
 * cs_world.h — the C# types and members of a whole project, and the rules by which C# looks a name up in them.
 *
 * Every file contributes one text of declaration facts, written when the file is parsed. The world is built from
 * those texts, is read-only afterwards and is shared by all resolve workers. A type that no file declares is
 * "external": it belongs to .NET or a package, and so do its members.
 */
#ifndef CBM_LSP_CS_WORLD_H
#define CBM_LSP_CS_WORLD_H

#include "../cbm.h"
#include "cs_lsp.h"

/* The label of the pseudo definition that carries a file's facts in embedded_types. */
#define CBM_CS_FACTS_LABEL "CsFacts"

/* A slice of source text or of the facts. */
typedef struct {
    const char *s;
    int n;
} CsStr;

typedef enum {
    CS_UNKNOWN,  /* nothing is known about the type */
    CS_PROJECT,  /* a type of the project: decl */
    CS_EXTERNAL, /* a type of a library: name, "" when even that is unknown; an array is "Array" */
    CS_PARAM,    /* a type parameter: name, args[0] is its constraint if there is one */
    CS_TUPLE,    /* a tuple or an anonymous object: args, names */
} CsKind;

typedef struct CsType CsType;
struct CsType {
    CsKind kind;
    int decl;
    int argc;
    CsStr name;
    const CsType *const *args;
    const CsStr *names;
};

extern const CsType cs_unknown;
extern const CsType cs_library; /* external, name unknown */

enum { CS_NS_NONE = -1, CS_NS_UNKNOWN = -2 }; /* CsDecl.ns: a nested type; lost to a parse error */
enum { CS_DECL_CLASS = 'c', CS_DECL_STRUCT = 's', CS_DECL_INTERFACE = 'i', CS_DECL_ENUM = 'e', CS_DECL_DELEGATE = 'd' };

typedef struct {
    const char *qn;      /* graph QN: module, outer types, name with arity */
    const char *name;    /* without arity */
    const char *tparams; /* "T,U" */
    const char *limits;  /* "T:IFoo;U:Bar", the constraints that name a type */
    const char *bases_text;
    const CsType *const *bases;
    int base_count;
    int arity;
    int ns; /* index of the declared namespace */
    int outer;
    int file;
    int next_name; /* next type of the same name */
    int next_part; /* ring of the parts of a partial type; itself when alone */
    char kind;
    bool partial;
    bool recovered; /* the namespace was read from the text around a parse error */
} CsDecl;

enum { CS_MEMBER_METHOD = 'm', CS_MEMBER_CONSTRUCTOR = 'c', CS_MEMBER_FIELD = 'f' };

typedef struct {
    const char *name;
    const char *type;   /* return type or field type as written, "" for a constructor */
    const char *params; /* "(this Foo a, int b = 1)" */
    const char *tparams;
    const char *limits;
    int decl;
    int next_same; /* hash chains */
    int next_name;
    char kind;
    bool extension;
    bool primary; /* a constructor written as parameters of the type: the type is its node */
} CsMember;

typedef struct {
    const char *alias; /* NULL when it is none */
    const char *target;
    int ns;   /* the namespace it opens, or CS_NS_NONE */
    int decl; /* the type it names (using static, alias), or -1 */
    int file;
    int scope; /* the namespace block it stands in, 0 for the file itself */
    bool global, is_static;
} CsUsing;

typedef struct {
    const char *module;
    int first_using;
    int using_count;
} CsFile;

typedef struct CBMCsWorld {
    CsFile *files;
    CsDecl *decls;
    CsMember *members;
    CsUsing *usings;
    const char **ns_names;
    int *ns_parent;
    int *ns_next;
    bool *ns_has_types; /* itself, not only a namespace in it */
    int *globals; /* usings that apply to every file below their folder */
    int file_count, decl_count, member_count, using_count, ns_count, global_count;
    /* bucket -> first index + 1 */
    int *decl_by_name, *decl_by_qn, *member_by_key, *method_by_name, *ns_by_name, *file_by_module;
    int *decl_qn_next, *file_next;
    unsigned mask;
} CsWorld;

/* Where a type reference stands: what its names can mean. */
typedef struct {
    int file;
    int ns;
    int decl;               /* innermost enclosing type, -1 outside */
    const CsMember *member; /* for its type parameters; NULL */
} CsPlace;

/* One parameter of a member, as the facts spell it. */
typedef struct {
    CsStr type;
    CsStr name;
    bool is_this, is_params, is_out, optional;
} CsParam;

enum { CS_MAX_PARAMS = 48 };

/* The type parameters of a declaration and their constraints, as CsMember.tparams and .limits. */
void cs_generic_names(CBMArena *a, const char *source, TSNode decl, const char **tparams, const char **limits);

bool cs_str_eq(CsStr a, const char *b);
CsStr cs_str(const char *s);
int cs_file_by_module(const CsWorld *w, const char *module);
int cs_decl_by_qn(const CsWorld *w, const char *qn);
int cs_ns_find(const CsWorld *w, CsStr name);
/* The namespace a name means at a place: relative to each enclosing one, then in full. CS_NS_NONE for none. */
int cs_ns_at(const CsWorld *w, const CsPlace *at, CsStr name);
/* Of a type and a namespace with one name: the namespace lies in a nearer enclosing one than the type. One that only
 * holds others does not count: `X.Hash.Tests` lies in another assembly than the code that means the type X.Hash. */
bool cs_ns_hides(const CsWorld *w, const CsPlace *at, CsStr name, int decl);
/* The members of one type by name, then all methods by name; -1 ends. */
int cs_first_member(const CsWorld *w, int decl, CsStr name);
int cs_next_member(const CsWorld *w, int i, CsStr name);
int cs_first_method(const CsWorld *w, CsStr name);
int cs_next_method(const CsWorld *w, int i, CsStr name);
/* The next type a `using static` of the file names; *k starts at 0; -1 ends. */
/* The library type whose members a file sees by `using static`, NULL when there is not exactly one. */
const char *cs_library_static(const CsWorld *w, int file);
int cs_static_using(const CsWorld *w, int file, int *k);
/* Index of a name in "A,B,C", -1 for none. */
int cs_item_index(const char *list, CsStr name);
/* Dotted segments two module QNs share from the left: how near two files are. */
int cs_nearness(const char *a, const char *b);
/* How a file sees a namespace: 0 the innermost enclosing one, higher later; -1 not at all. */
int cs_ns_rank(const CsWorld *w, int file, int from_ns, int ns);

const CsType *cs_new_type(CBMArena *a, CsKind kind, int decl, CsStr name, const CsType *const *args, int argc);
const CsType *cs_external(CBMArena *a, const char *name, const CsType *arg);
const CsType *cs_tuple(CBMArena *a, const CsType **types, const CsStr *names, int n);
/* The type a text means at a place. Never NULL. */
const CsType *cs_type_of_text(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr text);
/* The type a dotted name means at a place, NULL when the project declares none. */
const CsType *cs_project_type(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr text);
/* `t` with the type parameters named in `tparams` replaced by args[]. */
const CsType *cs_substitute(CBMArena *a, const CsType *t, const char *tparams, const CsType *const *args, int argc);
/* The parameters of a member; their number, at most CS_MAX_PARAMS. */
int cs_params(const char *text, CsParam *out);
CsPlace cs_place_of_member(const CsWorld *w, const CsMember *m);

/* --- cs_net.c: what .NET itself means --- */

typedef enum {
    CS_RULE_NONE,
    CS_RULE_SELF,       /* the receiver's own type */
    CS_RULE_SEQ,        /* a sequence of the receiver's elements */
    CS_RULE_ITEM,       /* one element */
    CS_RULE_KEY,        /* first type argument of a map */
    CS_RULE_VALUE,      /* its second */
    CS_RULE_KEYS,       /* a sequence of the first */
    CS_RULE_VALUES,     /* a sequence of the second */
    CS_RULE_ARG,        /* the first type argument */
    CS_RULE_LAMBDA_SEQ, /* a sequence of what the lambda returns */
    CS_RULE_LAMBDA_FLAT,/* a sequence of the elements of what the lambda returns */
    CS_RULE_LAMBDA,     /* what the lambda returns */
    CS_RULE_FIRST_ARG_ITEM, /* one element of the first argument */
    CS_RULE_FIRST_ARG,  /* the type of the first argument */
    CS_RULE_TASK_OF_ARG,/* a task of the first argument's type */
    CS_RULE_TARG_SEQ,   /* a sequence of the written type argument */
    CS_RULE_STRING,
    CS_RULE_GROUPS,     /* a sequence of groups of the elements */
    CS_RULE_MAP,        /* a map of the elements */
} CsRule;

/* What a member of a library type gives. */
CsRule cs_net_rule(const CsType *recv, CsStr member);
/* The element type of a sequence, NULL when `t` is none. */
const CsType *cs_net_item(CBMArena *a, const CsType *t);
bool cs_net_is_map(CsStr type);
/* A method name so common in .NET that a name alone says nothing. */
bool cs_net_common_name(CsStr name);
/* The library type itself, not an extension, has a method that projects like to add overloads of. */
bool cs_net_declares(CsStr type, CsStr method);
/* A library type can be passed where another library type is wanted. */
bool cs_net_converts(CsStr from, CsStr to);
/* The parameters of a library delegate and its result in `ret` (NULL for none); their number, -1 for no delegate. */
int cs_net_delegate(const CsType *t, const CsType *const **params, const CsType **ret);
/* The library name of a C# keyword type, NULL for none. */
const char *cs_net_keyword(CsStr name);

#endif
