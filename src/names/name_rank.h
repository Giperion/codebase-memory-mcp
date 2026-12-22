/* The part of the ranking that does not depend on the query. It orders the symbols of one name, and names that match a
 * query equally well. Two numbers, both better when lower. The step is the coarse one and worth a penalty of its own,
 * see ni_step_t and name_search.c. The detail has these parts, the most important first:
 *
 * standing (2 bits): in a scope or local, and then in a private header or a source file; of a method: is its type
 * famous?
 *
 * fine (2 bits): types, aliases, macros, functions; or constructors, values, namespaces.
 *
 * fame (3 bits): how often the type, or the type a member belongs to, is declared forward. That is a good measure of
 * how central it is: UWorld and AActor beat test helpers with a method of that name.
 *
 * origin (2 bits): game project, engine, its tools and experiments, plugin.
 *
 * size (2 bits): lines of a type; a stand-in of ten lines is not the TArray that was meant. A file with the name of the
 * type counts as much as the largest size.
 *
 * macro (1 bit): the name comes from a macro.
 *
 * Tests, samples and stand-alone programs count as third party here: they repeat names of the real code. */
#ifndef CBM_NAME_RANK_H
#define CBM_NAME_RANK_H

#include "names/name_internal.h"

/* What the rest of the code says about a name. */
typedef struct {
    volatile LONG forwards;       /* forward declarations of a type of this name */
    volatile LONG open_functions; /* functions of this name in open headers, outside of any scope */
} ni_fame_t;

/* Sets the marks of a file. `project`: folder of the game project, "." for the root itself, NULL for none. */
void ni_rank_file(ni_new_file_t *file, const char *project);
void ni_count_fame(const ni_new_file_t *file, const ni_new_symbol_t *symbol, ni_fame_t *name);
/* step << NI_DETAIL_BITS | detail. `scope` and `scope_fame` belong to the innermost scope; NULL at file level. */
uint16_t ni_rank_symbol(const ni_new_file_t *file, const ni_new_symbol_t *symbol, const ni_new_name_t *name,
                        const ni_new_name_t *scope, const ni_fame_t *fame, const ni_fame_t *scope_fame);

#endif
