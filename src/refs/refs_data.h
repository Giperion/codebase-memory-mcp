/* What the reference search knows by name: about Unreal Engine, its build and the standard library. Only data, so that
 * another code base needs changes in refs_data.c alone. Lists of names are separated by blanks. */
#ifndef CBM_REFS_DATA_H
#define CBM_REFS_DATA_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- folders: parts of a path; NULL-terminated ---- */
extern const char *const cbm_refs_open_folders[];     /* what other modules include */
extern const char *const cbm_refs_root_folders[];     /* where the paths in an #include start */
extern const char *const cbm_refs_aside_folders[];    /* repeats files of the real code */
extern const char *const cbm_refs_platform_folders[]; /* for a platform other than the one of the conditions below */
extern const char *const cbm_refs_source_tails[];     /* file names of sources that nobody includes, with the dot */
extern const char *const cbm_refs_unforced_tails[];   /* the build puts no header of the module in front of these */
extern const char *const cbm_refs_dialect_tails[];    /* of a related language: C and C++ never include them */
extern const char cbm_refs_core_folder[];    /* start of the path of headers that every file gets, included or not */
extern const char cbm_refs_generated_tail[]; /* end of the names of headers that the header tool writes */
extern const char cbm_refs_generated_includes[]; /* what all of those include */

/* ---- the preprocessor ---- */

/* What the compiler and the command line of the build define: an editor build for 64-bit Windows with clang. */
extern const char cbm_refs_defined_1[];
extern const char cbm_refs_defined_0[];
extern const char cbm_refs_predefined[];  /* the compiler knows them, too: no header has to define them */
extern const char cbm_refs_api_tail[];    /* end of the names of export macros: CORE_API */
extern const char cbm_refs_text_macros[]; /* turn their argument into a string of wide characters */
extern const char cbm_refs_same_macros[]; /* start of the names of macros with the value of their argument */

/* Macros for the header tool: what stands in their parentheses is no C++. Only behind "=" of some words it names a
 * function of the class. */
extern const char cbm_refs_specifier_macros[];
extern const char cbm_refs_function_specifiers[];

/* Signs of the operators that a class can define; of two that start alike, the longer one first. */
extern const char cbm_refs_signs[];

/* ---- types ---- */

/* The type a helper template yields: argument `arg`, one pointer more or less. */
typedef struct {
    const char *names;
    int arg, pointers;
    bool likely; /* it depends */
} cbm_refs_transform_t;
extern const cbm_refs_transform_t cbm_refs_transforms[]; /* ends with names == NULL */

/* Numbers of the standard library. Every compiler has its own header for them, and the sources many copies of it. */
typedef struct {
    const char *names;
    int bytes;
    bool is_signed;
} cbm_refs_number_t;
extern const cbm_refs_number_t cbm_refs_numbers[]; /* ends with names == NULL */
extern const char cbm_refs_standard_scope[];

extern const char cbm_refs_pointer_classes[]; /* "->" gives their first argument */
extern const char cbm_refs_array_classes[];   /* elements are of their first argument */
extern const char cbm_refs_map_classes[];     /* "[]" gives their second argument, a loop pairs of both */
extern const char cbm_refs_fixed_classes[]; /* of these: an array in a struct, so braces can stand twice: "{{1, 2}}" */
extern const char cbm_refs_adders[]; /* methods that take an element last, of such classes that are not in the index */
extern const char cbm_refs_pair_classes[];
extern const char cbm_refs_standard_pairs[]; /* the same in the standard library: no index has their fields */
extern const char cbm_refs_pair_first[], cbm_refs_pair_second[]; /* their fields */

/* Function templates that make an object of a class that is their argument: "MakeShared<FType>(1)". */
typedef enum {
    CBM_REFS_FIRST,  /* of the first one, and hand their arguments on to its constructor */
    CBM_REFS_OBJECT, /* of the last one, and give its constructor nothing or a `cbm_refs_object_argument` */
    CBM_REFS_TAG     /* no function, but a value that says what the function around it makes with the values behind */
} cbm_refs_made_t;
typedef struct {
    const char *names;
    cbm_refs_made_t what;
} cbm_refs_maker_t;
extern const cbm_refs_maker_t cbm_refs_makers[]; /* ends with names == NULL */
extern const char cbm_refs_object_argument[];

/* Base classes of what the macros DECLARE_..._DELEGATE declare. */
typedef struct {
    const char *bases;
    const char *specialized; /* a class whose partial specializations have these bases, too */
    bool dynamic, several;
} cbm_refs_delegate_t;
extern const cbm_refs_delegate_t cbm_refs_delegates[4];
extern const char cbm_refs_dynamic_words[]; /* parts of the names of the macros */
extern const char cbm_refs_several_words[];

/* ---- names with a meaning of their own ---- */
typedef struct {
    const char *super, *this_class;      /* written by the header tool into every reflected class */
    const char *static_class, *class_of; /* function, and the class it returns a pointer to */
    const char *static_struct, *struct_of;
    const char *generated_start; /* of other generated functions: Execute_Foo() */
    const char *outer_start;     /* and of those for UCLASS(Within = AFoo): GetOuterAFoo() */
    const char *created;         /* what the macros below give: created<SType> */
} cbm_refs_names_t;
extern const cbm_refs_names_t cbm_refs_names;

/* Macros that make an object of the class that argument `type` names, and then call its method `calls` with the
 * arguments behind it: SAssignNew(Field, SType, 1). Argument `assigns` gets the object, -1: none does. */
typedef struct {
    const char *name;
    int type;
    const char *calls;
    int assigns;
} cbm_refs_creator_t;
extern const cbm_refs_creator_t cbm_refs_creators[]; /* ends with name == NULL */

/* "FFoo_Execute() { ... }" defines a macro of the header tool: the body of a method that gets the members of FFoo and
 * one parameter. The type of that stands behind "word = " in the annotation of the class or of a base class. */
typedef struct {
    const char *tail, *parameter, *type, *word;
} cbm_refs_method_t;
extern const cbm_refs_method_t cbm_refs_method;

/* The header tool writes the body of a marked function Foo(), and that calls what the programmer writes. */
extern const char cbm_refs_body_tails[];

#ifdef __cplusplus
}
#endif

#endif
