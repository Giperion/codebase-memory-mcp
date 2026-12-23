// Judges what a tool says about calls, uses and overrides, place by place.
//
// Tool format, one line per answer, fields separated by tabs, "-" or nothing for what the tool does not know:
//   caller file, line, column, callee name, callee file, callee line, kind [, caller name, caller line [, note]]
// Kinds: call; override (caller = the overriding method, callee = an overridden one); read, write, type, namespace,
// enum, funcref, macro, position (a field that a braced list gives a value by its position, at the place of the
// value), or usage for a use of unknown kind. Several lines for one place are candidates. The callee line
// may be that of its declaration or its definition, and of the name or of the start of the declaration. The note is
// only repeated in the --details file.
//   Operators are called "operator==" and so on, at the place of the operator. A constructor is called like its class
// or like the alias that is written there; for "FFoo Name(1)" the column may be that of the type or that of the name.
//
// Without --pairs a call is found if the tool has the name at the right line (and column, if it gives one). With
// --pairs, for the old graph, the tool has one line per caller and callee, with the line of the first call or none: a
// call is found if the tool has its name for the right caller, and so one answer can satisfy many calls.
//
// Judged are calls and uses whose name is written in the source. What is made inside of macros or by the compiler, and
// constructors and conversions that nobody wrote, are counted in their own rows, marked with "~". The target is
//   right      the declaration, the definition, or another declaration with the same parameters
//   overload   the same name in the same class or namespace, other parameters; the class instead of a constructor or
//              the other way round; a forward declaration instead of the type
//   relative   a method that the right one overrides, or that overrides it
//   wrong      something else, as a class of the same name in another program
//   none       the tool names no target
// Targets outside of the source tree (system headers, generated code) and functions declared by a macro are not judged,
// and neither are calls in templates that libclang cannot resolve; those with candidates want one of that name.
// For a namespace any place that opens it is right.
// Of fields the rows "field: read" and "field: written" also want the right kind: a tool that knows the field but calls
// "x = 1" a read is wrong there, and so is one that calls "f(x)" a write. "x[0] = 1" may be either.
// Superfluous answers are counted only in files without errors, and not in code that the preprocessor switched off.
#pragma once
#include "links.h"
#include <set>

enum Verdict { NONE, WRONG, RELATIVE, OVERLOAD, RIGHT, VERDICTS };

struct Row { // an answer of the tool
    std::string file;
    int line, column;
    std::string name, callee_file;
    int callee_line;
    std::string kind, caller;
    int caller_line;
    std::string note;
    int function = -1; // of the reference, in --pairs mode
};

struct ToolFile {
    std::vector<Row> rows;
    std::unordered_map<std::string, std::vector<size_t>> by_name;
    void add(Row row);
};
using ToolFiles = std::unordered_map<std::string, ToolFile>; // by path in lower case

struct Counts {
    // `targets` are counted among the judged ones; what is not found counts in none of them
    size_t wanted = 0, found = 0, judged = 0, targets[VERDICTS] = {}, elsewhere = 0;
    size_t several = 0; // found with more than one candidate
    double percent(int verdict) const;
};

struct Extra { // seen from the answers of the tool
    size_t rows = 0, judged = 0, in_place = 0, macro = 0, other_use = 0, other_caller = 0, nothing = 0;
    size_t judged_targets = 0, targets[VERDICTS] = {};
};

struct Report {
    std::map<std::string, Counts> calls, uses, overrides;
    std::map<std::string, Extra> extra;
    std::string details;
    size_t silent = 0;
};
// Names of the rows that have a limit.
extern const char *const NAMED_CALLS,
    *const DECLARED_OBJECTS, *const OPERATORS, *const MACROS, *const QUALIFIERS, *const IN_ARGUMENTS,
                                                                                     *const FIELDS_READ,
                                                                                         *const FIELDS_WRITTEN,
                                                                                             *const BY_POSITION;

// The reference files of a list, and what can be said about a symbol with the help of all of them.
class References {
  public:
    explicit References(const std::string &root) : index(root), root(root) {}
    bool load(const Options &options); // --ref, --list, --links
    void print_summary() const;

    Verdict target(const CallFile &r, const Symbol &s, const Row &t, bool any_overload);
    std::vector<Place> places(const Symbol &s) const; // declaration and all known definitions

    SymbolIndex index;
    std::string root;
    std::vector<CallFile> files; // the usable ones
    size_t listed = 0, clean = 0, unusable = 0, missing = 0;
    size_t without_namespaces = 0, without_positions = 0; // of an old format

  private:
    using Relation = std::unordered_map<std::string, std::set<std::string>>;
    Links links_;
    Links definitions_; // of types and variables, seen in any of the files
    Relation parents_, children_;
    std::unordered_map<std::string, std::string> methods_; // any place of a method -> that of its declaration

    void learn(const CallFile &r);
    Verdict target_namespace(const Symbol &s, const Row &t);
    bool is_other_one(const Symbol &s, const std::vector<Place> &good, const NamedSymbol &there);
    bool is_other_class(const Symbol &s, const std::vector<Place> &good, const NamedSymbol &there);
    bool has_macro_name(const std::vector<Place> &type);
    bool is_related(const Symbol &s, const Place &given, const Place &named) const;
    static bool reaches(const Relation &map, const std::string &from, const std::string &to, int depth = 0);
};

bool can_be_judged(const Symbol &s);
bool same_file(const Place &a, const Place &b);
std::string normal_name(const std::string &name);
std::string relative_path(const std::string &root, const std::string &path); // of a tool: may be absolute

bool read_tool(const std::string &file, const std::string &root, ToolFiles &out);
void read_tool_text(const std::string &text, const std::string &root, ToolFiles &out);
Report judge_places(References &references, ToolFiles &tool, bool pairs);
std::string answers_of(const CallFile &r); // the reference in the format of a tool; the note is the kind and the flags
