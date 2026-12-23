// Reference calls and uses of one source file, as libclang sees them.
//
// One text file per source file, UTF-8, fields separated by tabs. Paths are relative to the engine root, or absolute
// outside of it. Lines and columns are 1-based, columns count bytes. Ids are indices within the file.
//
//   oracle-calls 4
//   path / module / variant ("plain" or "pch") / errors <n> <fatal>
//   message  <line> <text>             the first errors
//   inactive <first line> <last line>  switched off by the preprocessor
//   S <id> <kind> <qualified name> <signature> <flags> <decl file> <line> <col> <def file> <line> <template>
//     <overrides> <usr>
//       A symbol that is called, used or defined here. Template instantiations are replaced by what they were made
//       from. <template>: the primary template of an explicit specialization, or -1. <overrides>: ids of the directly
//       overridden methods, joined by commas. Flags: V virtual, P pure virtual, S static, T template or member of one,
//       G made by the compiler, M declared by a macro, D deleted or defaulted, I in an unnamed namespace or static at
//       file level.
//   H <symbol> <symbol>
//       A method declared here that overrides nothing, and a method of the same name in one of its base classes.
//   F <id> <symbol> <line> <col> <first line> <last line> <flags>
//       A function body in this file. Flags: T it is a template (calls may be dependent), M made by a macro.
//   C <function> <line> <col> <kind> <flags> <symbol> <name> <via>
//       A call. <function>: -1 outside of function bodies. <symbol>: -1 if the callee is unknown. Kinds: free, static,
//       method, virtual (dispatched at run time), delegate (Broadcast, Execute ...), ctor, dtor, operator,
//       functor (operator() of an object, <name> is that of the object), lambda (the same), conversion,
//       pointer (through a variable or an expression, <symbol> is the variable), builtin,
//       dependent (in a template; <symbol> is the first candidate if there is one, <via> the number of candidates).
//   R <function> <line> <col> <kind> <flags> <symbol> <name> <via>
//       A use that is no call. Kinds: read, write, rw, addr (of fields and of variables that are not local), type,
//       namespace (not in files of format 2), enum (a member), funcref (a function named without a call), macro,
//       dependent (a member name that cannot be resolved in a template). Last come fields that a braced list gives a
//       value by its position, "T{1, 2}": write with the flags p and i, at the place of the value (not in files of
//       format 3).
//   Flags of C and R: i implicit, the name is not written there; m comes from the body of a macro, line and column are
//       those of the macro name; a written in the arguments of a macro; l inside a lambda; t inside a template;
//       d operator that is only known when the template is used (<symbol> is -1); x macro use found by its text, see
//       walker.cpp; q virtual method called with its class, so not dispatched. Of constructors: n the type is written
//       at the call; v a variable or field is declared, p as "T x(...)" or "T x{...}" and with the place of x; b in an
//       initializer list; z without arguments. <via>: the macro for m and a; but of
//       constructors the name the type is written with, if that is an alias.
#pragma once
#include "../util.h"
#include <unordered_map>

struct Place {
    std::string file;
    int line = 0, column = 0;
    bool operator==(const Place &o) const {
        return line == o.line && file == o.file;
    }
};

struct Symbol {
    std::string kind, name, signature, flags, usr;
    Place decl, def;
    int primary = -1;
    std::vector<int> overrides;
    bool has(char flag) const {
        return flags.find(flag) != std::string::npos;
    }
};

struct Function {
    int symbol, line, column, first, last;
    std::string flags;
};

struct Use {
    int function, line, column;
    std::string kind, flags;
    int symbol;
    std::string name, via;
    bool has(char flag) const {
        return flags.find(flag) != std::string::npos;
    }
    bool by_position() const { // of a field
        return kind == "write" && has('p');
    }
};

struct CallFile {
    std::string path, module, variant, failure;
    int errors = 0, fatal = 0;
    bool has_namespaces = true, has_positions = true;
    std::vector<std::pair<int, std::string>> messages;
    std::vector<std::pair<int, int>> inactive;
    std::vector<Symbol> symbols;
    std::vector<std::pair<int, int>> hides; // a method and one of a base class that it does not override
    std::vector<Function> functions;
    std::vector<Use> calls, uses;

    bool is_inactive(int line) const;
    bool usable() const; // false: do not judge anything by it
    std::string to_text() const;
    bool from_text(const std::string &text);
};

// Named as the references of symbols are, see reference_file().
bool load_calls(const std::string &folder, const std::string &path, CallFile &out);
std::string last_name(const std::string &qualified); // "A::B::operator<" -> "operator<"
std::string scope_of(const std::string &qualified);
std::string code_only(std::string source); // comments, literals and preprocessor lines become blanks
