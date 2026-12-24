/* Just enough of C# to read *.Build.cs and *.Target.cs: tokens, and whether a statement always runs. */
#ifndef CBM_CS_TEXT_H
#define CBM_CS_TEXT_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { CBM_CS_END = 0, CBM_CS_NAME, CBM_CS_STRING, CBM_CS_LETTER, CBM_CS_SIGN } cbm_cs_kind_t;

typedef struct {
    const char *at; /* where the next token starts */
    cbm_cs_kind_t kind;
    const char *text; /* a string without its quotes, escapes left as they are */
    size_t len;
    bool filled_in; /* $"...": a string with values in it */
} cbm_cs_lexer_t;

/* False at the end. */
bool cbm_cs_next(cbm_cs_lexer_t *lexer);
/* Is the last token this word or sign? Never true for a string or a letter in quotes. */
bool cbm_cs_is(const cbm_cs_lexer_t *lexer, const char *text);

enum { CBM_CS_BLOCKS = 32 };

typedef struct {
    bool conditional[CBM_CS_BLOCKS]; /* per open block: it only runs sometimes */
    int depth;
    int branches;          /* open #if */
    bool statement_starts; /* with the next token; true at first */
    bool statement_conditional;
} cbm_cs_flow_t;

/* To be told of every token in turn. Behind a '#' it reads on to the end of the line. */
void cbm_cs_follow(cbm_cs_flow_t *flow, cbm_cs_lexer_t *lexer);
/* Does the statement of the last token run whatever the target is? */
bool cbm_cs_always(const cbm_cs_flow_t *flow);

#endif
