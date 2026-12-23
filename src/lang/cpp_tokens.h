/* What the tokens of C and C++ below CBM_FIRST_NAME mean. Punctuation of one character stands for itself. The values
 * are stored in the index: a change needs a new NI_VERSION. */
#ifndef CBM_CPP_TOKENS_H
#define CBM_CPP_TOKENS_H

enum {
    TK_END = 0,
    TK_SCOPE = 128, /* :: */
    TK_ARROW,       /* -> */
    TK_AND,         /* && */
    TK_OR,          /* || */
    TK_COMPARE,     /* == != <= >= <=> */
    TK_ASSIGN_OP,   /* += -= ... */
    TK_INCDEC,      /* ++ -- */
    TK_SHIFT_LEFT,  /* << */
    TK_ELLIPSIS,    /* ... */
    TK_NUMBER,
    TK_FLOAT,
    TK_STRING,
    TK_CHAR,
    TK_ZERO, /* the number 0: conditions are easier to judge */
    TK_ONE,
    /* Preprocessor lines end with TK_LINE_END. Lines of no interest are left out, and so is "#if 0". */
    TK_DEFINE,
    TK_INCLUDE,    /* the file name follows as a name */
    TK_INCLUDE_BY, /* the macro follows that makes the file name, then "()" if it has arguments; TK_INCLUDE behind the
                    * line if the file is known */
    TK_MACRO_PARAMETERS, /* stands between the name and the '(' of "#define NAME(a, b)" */
    TK_PASTE,            /* ## */
    TK_IF,
    TK_IFDEF,
    TK_IFNDEF,
    TK_ELIF,
    TK_ELSE_IF, /* "#else" */
    TK_ENDIF,
    TK_LINE_END,
    /* keywords; the order matters: ranges are compared */
    K_VOID = 160,
    K_BOOL,
    K_CHAR,
    K_SHORT,
    K_INT,
    K_LONG,
    K_FLOAT,
    K_DOUBLE,
    K_SIGNED,
    K_UNSIGNED,
    K_WCHAR,
    K_CHAR8,
    K_CHAR16,
    K_CHAR32,
    K_AUTO, /* K_VOID .. K_AUTO: built-in types */
    K_DECLTYPE,
    K_CONST,
    K_VOLATILE,
    K_MUTABLE,
    K_STATIC,
    K_EXTERN,
    K_INLINE,
    K_CONSTEXPR,
    K_CONSTINIT,
    K_CONSTEVAL,
    K_THREAD_LOCAL,
    K_REGISTER,
    K_VIRTUAL,
    K_EXPLICIT,
    K_FRIEND,
    K_TYPEDEF,
    K_USING,
    K_NAMESPACE,
    K_TEMPLATE,
    K_TYPENAME,
    K_CLASS,
    K_STRUCT,
    K_UNION,
    K_ENUM,
    K_OPERATOR,
    K_PUBLIC,
    K_PRIVATE,
    K_PROTECTED,
    K_OVERRIDE,
    K_FINAL,
    K_REQUIRES,
    K_CONCEPT,
    K_THIS,
    K_NULLPTR,
    K_TRUE,
    K_FALSE,
    K_NEW,
    K_DELETE,
    K_RETURN,
    K_IF,
    K_ELSE,
    K_FOR,
    K_WHILE,
    K_DO,
    K_SWITCH,
    K_CASE,
    K_DEFAULT,
    K_BREAK,
    K_CONTINUE,
    K_GOTO,
    K_TRY,
    K_CATCH,
    K_THROW,
    K_SIZEOF,
    K_ALIGNOF,
    K_ALIGNAS,
    K_NOEXCEPT,
    K_STATIC_ASSERT,
    K_DYNAMIC_CAST,
    K_STATIC_CAST,
    K_REINTERPRET_CAST,
    K_CONST_CAST,
    K_TYPEID,
    K_CO_AWAIT,
    K_CO_RETURN,
    K_CO_YIELD,
    K_FORCEINLINE /* also the macros of Unreal for it */
};

#endif
