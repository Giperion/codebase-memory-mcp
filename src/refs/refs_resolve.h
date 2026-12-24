// Decides what a name in the source means, from the tokens and symbols of the reference index alone.
//
// Works on demand: a place is resolved by reading the function around it (declarations of locals, parameters), finding
// the type of what stands in front of "." or "->", and looking the name up in that class and its bases. Where the
// information does not suffice, the answer is "undecided" with a reason, not a guess.
#pragma once
#include "refs/refs_index.h"
#include "refs/refs_source.h"

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace refs {

enum TypeKind : uint8_t {
    T_UNKNOWN,
    T_BUILTIN,
    T_CLASS,
    T_PARAM,
    T_FUNCTION,
    T_LAMBDA,
    T_NAMESPACE,
    T_AUTO,
    T_NAMED,
    T_LOCAL,
    T_UNNAMED, // "struct { ... } Name;": symbol is Name
    T_NUMBER   // as a template argument: "3" stands at token `name` of file `symbol`; NONE: it is `name`, 0 or 1
};

enum Reason : uint8_t {
    WHY_NONE,
    WHY_DEPENDENT,    // the type is a template parameter or "auto" parameter
    WHY_TYPE_UNKNOWN, // a type name that is not in the index: std::, SDKs
    WHY_NAME_UNKNOWN, // an object in the expression was not found
    WHY_NO_MEMBER,    // the class is known, but has no such member: made by a macro, or the wrong class
    WHY_NO_RESULT,    // a function in the expression whose result type could not be found out
    WHY_EXPRESSION,   // syntax that is not understood
    WHY_AMBIGUOUS,    // several functions or types of this name, none is nearer
    WHY_NOT_FOUND,    // no visible function or type of this name
    WHY_TOO_MUCH,     // given up: templates within templates
    WHY_BRANCH,       // in a preprocessor branch that does not fit the function around it
    WHY_SOURCE,       // the source is needed, and it has changed
    WHY_COUNT
};
extern const char *const reason_names[WHY_COUNT];

enum RefKind : uint8_t { NO_REF, LVALUE_REF, RVALUE_REF };

struct Type {
    uint32_t symbol = NONE; // T_CLASS: class or enum; T_NAMESPACE: scope id; T_BUILTIN: keyword
    uint32_t name = NONE;   // T_PARAM, T_NAMED; T_BUILTIN: 1 = unsigned, 2 = signed is written, 4 = long long
    TypeKind kind = T_UNKNOWN;
    uint8_t pointers = 0;
    uint8_t arg_count = 0;
    Reason why = WHY_NONE;
    RefKind ref = NO_REF;        // of an expression: LVALUE_REF if it has a name or a place, else it is a temporary
    bool constant = false;       // what it is, or what it points to
    bool likely = false;         // something on the way was chosen by likelihood
    bool guessed = false;        // no #include says which class of this name it is; the file that asks may know it
    bool vague = false;          // a number like 1.0f or 1.0: float or double
    bool zero = false;           // the number 0, which can be a pointer
    uint8_t dimensions = 0;      // so many of the pointers are those of an array: "FType Name[2][3]"
    const Type *args = nullptr;  // template arguments; T_FUNCTION: the result. Its '(' is token `name` of file `symbol`
    const Type *outer = nullptr; // the class it is a member of, if that has arguments
};

struct Env { // values of template parameters
    uint32_t name;
    Type type;
    const Env *next;
};

struct Context {
    uint32_t file = 0;
    uint32_t scope = 0;          // where lookup starts
    uint32_t declaration = NONE; // its template header counts
    Type self;                   // the class with the arguments of this use, if known
    const Env *env = nullptr;
    bool constant = false; // in a method that does not change its object
};

// Tokens to parse: a file as it is, or a function made free of preprocessor lines.
struct View {
    const uint16_t *t = nullptr;
    uint32_t count = 0;
    const uint32_t *names = nullptr;
    const uint32_t *match = nullptr; // partner of each bracket, NONE if there is none
    uint32_t place = NONE;           // of an expanded macro: where the call stands in the body
    uint32_t name(uint32_t i) const {
        return t[i] >= CBM_FIRST_NAME ? names[t[i] - CBM_FIRST_NAME] : NONE;
    }
    bool is_name(uint32_t i) const {
        return i < count && t[i] >= CBM_FIRST_NAME;
    }
    uint16_t at(uint32_t i) const {
        return i < count ? t[i] : uint16_t(TK_END);
    }
};

struct Expansion { // of a macro call
    std::vector<uint16_t> tokens;
    std::vector<uint32_t> names, match, origin; // origin: index in the text with the call, NONE if from the macro
    View view;
};

struct Made {        // a member that a macro call in the class declares
    uint32_t symbol; // one that the scanner reports for the same call, or NONE
    uint32_t open;   // '(' of the call
    bool function;
};

enum LocalKind : uint8_t { LOCAL_PLAIN, LOCAL_RANGE, LOCAL_BINDING, LOCAL_ALIAS, LOCAL_CLASS };
struct Local {
    uint32_t name, at, end;  // visible in (at, end)
    uint32_t type, init;     // where they start, init NONE if there is none
    uint8_t pointers, index; // index: of a structured binding
    LocalKind kind;
    uint8_t state; // 0 = type not asked for yet, 1 = being found out, 2 = known
    Type result;
    bool parameter = false;
    uint32_t hidden = 0; // up to here its name means something else: "[X = X]", "for (auto &X : X)"
};

// One function, or the declaration around a place outside of functions.
struct Body {
    uint32_t file = NONE, first = NONE, last = 0, symbol = NONE;
    uint32_t round = 0; // of the memory that its types are in
    bool off = false;   // in a branch that does not count
    bool whole = false; // all of a function or variable
    std::vector<uint16_t> tokens;
    std::vector<uint32_t> origin, match; // place in the file
    std::vector<Local> locals;
    struct Known { // type of the expression that starts at a token, if it ends before another one
        Type type;
        uint32_t next;
    };
    std::unordered_map<uint64_t, Known> known;
    std::unordered_map<uint32_t, Type> lists; // of braced lists, by their '{'
    struct Operands {                         // of an operator with two of them
        Type left, right;
    };
    std::unordered_map<uint32_t, Operands> operands; // by its token
    struct Result { // of an operator of a class with arguments: "Matrix(1, 2)" stands in a formula many times
        Type object, type;
        uint32_t name;
    };
    std::vector<Result> results;
    std::unordered_set<uint32_t> formulas; // where those start that were worked out for them
    View view;
    Context context;
    uint32_t index_of(uint32_t token) const; // NONE: in a branch that was dropped
};

// A declaration in a text that the index does not have, or the statement around a place outside of functions.
struct Written {
    View text;                         // all tokens, with names of the index
    uint32_t first = 0, last = 0;      // [first, last) of `text`
    uint32_t name = NONE, body = NONE; // tokens: its name and '{'
    uint8_t kind = 0;                  // cbm_sym_kind_t
    bool whole = false;                // see Body
    uint32_t old = NONE;               // the same symbol in the index, or the class around the statement
    uint32_t scope = 0, self = NONE;   // without `old`: where names are looked up, and the class
};

enum UseKind : uint8_t {
    USE_NONE, // a local name, a label, the declaration itself
    USE_CALL,
    USE_CONSTRUCT, // symbol is the constructor, or the class if it declares none
    USE_FUNCTION,  // named without a call: &A::f
    USE_VALUE,     // field, variable, enumerator
    USE_TYPE,
    USE_NAMESPACE,
    USE_MACRO,
    USE_UNKNOWN
};

struct Use {
    UseKind kind = USE_NONE;
    Reason why = WHY_NONE;
    bool decided = false, likely = false, called = false;
    bool limited = false;     // undecided, or no use at all, and a limit was hit on the way
    bool qualified = false;   // A::f(): no virtual dispatch
    bool generated = false;   // in code that the header tool writes
    bool sign = false;        // written as an operator
    bool in_text = false;     // no use: a macro only makes a string of it
    bool annotation = false;  // no use: a word for the header tool or an attribute
    bool declares = false;    // no use: it is declared here
    bool by_position = false; // its name does not stand there: "T{1, 2}"
    uint32_t symbol = NONE;   // the declaration that is meant, the first one if overloads remain
    uint32_t owner = NONE;    // the class that declares it
    uint16_t overloads = 0;   // that fit the number of arguments
    uint32_t made = NONE;     // the name, if a macro in the class `owner` declares it
    bool handed = false;      // no use: a function template that may make an object of the class gets it as an argument
};

enum Access : uint8_t { // what a place does to the value that it names
    ACCESS_READ,
    ACCESS_WRITE,
    ACCESS_INSIDE, // changes a member, or calls a function that may: "x.y = 1", "x.f()"
    ACCESS_HANDED  // to a pointer, a reference, or a function that may change it
};

struct Part { // of a class: what one value of a braced list fills
    uint32_t field = NONE;
    uint32_t base = NONE;    // number among the base classes
    uint32_t open = 0;       // the '{' of `parts`
    bool one_of = false;     // see Layout, for `parts`
    bool unclear = false;    // nobody knows whether it is there, or one in front of it
    std::vector<Part> parts; // of "struct { ... };" and "union { ... };"
};

struct Layout {
    bool plain = false;  // no constructor of its own, nothing private: a list gives the values in their order
    bool unread = false; // a macro makes the class: nobody knows
    bool one_of = false; // only the first one gets a value: a union
    std::vector<Part> parts;
};

struct Filled { // a field that gets the value which starts at a token of the file
    uint32_t token, field, owner;
    bool likely;
};

struct Path {
    struct Part {
        uint32_t at, args, args_end; // template arguments between them, 0 = none
    };
    Part parts[12];
    uint32_t count = 0, next = 0;
    bool global = false;
};

struct Function { // what a declaration says
    uint16_t min_args = 0, max_args = 0;
    bool known = false, pack = false; // pack: "Args... args"
    uint32_t open = 0, close = 0;     // its parentheses
};

struct Sign {              // of an operator
    std::string_view text; // "=="
    uint32_t name;         // "operator==", NONE if nobody declares it
};

struct Using {       // "using namespace A;" or "using A::name;"
    uint32_t name;   // NONE: all of the scope
    uint32_t scope;  // A
    uint32_t within; // where it stands
    bool open;       // not in a function or class: who includes the file has it, too
};

struct Reach {                 // a set of files
    uint32_t count = 0;        // of them
    std::vector<uint32_t> few; // sorted
    std::vector<bool> all;     // instead, if there are many
    bool has(uint32_t file) const {
        return all.empty() ? std::binary_search(few.begin(), few.end(), file) : all[file];
    }
};

struct Creator { // see cbm_refs_creator_t
    uint32_t name, calls;
    int type, assigns;
};

struct Shared; // caches of all threads

class Resolver {
  public:
    explicit Resolver(const RefIndex &ix, Shared &shared);
    ~Resolver();

    // The innermost function, macro, variable ... around a token, or a class; NONE at file level.
    uint32_t enclosing(uint32_t file, uint32_t token) const;
    // One body at a time: types found for the last one are gone.
    void load(uint32_t file, uint32_t token, uint32_t enclosing, Body &body);
    Use resolve(Body &body, uint32_t token); // `token`: number in the file
    // The same for a text of the file that is not in the index. `at`: the token of each one in the body.
    void load(uint32_t file, const Written &w, Body &body, std::vector<uint32_t> &at);
    Use resolve_at(Body &body, uint32_t i);          // number in the body
    Use resolve_macro(uint32_t file, uint32_t name); // where only macros count
    // Where the local name at token i of the body stands, its declaration first if that has a place. Empty: it is none.
    std::vector<uint32_t> local_places(Body &body, uint32_t i);
    bool is_local_changed(Body &body, uint32_t i); // at such a place
    Type local_value(Body &body, uint32_t i);      // the type of the local name there
    // Of a field, a variable or an enum member; of a function what it returns.
    Type symbol_value(uint32_t symbol);
    // The same for a token that can be an operator. USE_NONE: it calls no function. `wanted`: name of the only operator
    // of interest, which saves looking into the source.
    Use resolve_sign(Body &body, uint32_t token, uint32_t wanted = NONE);
    static bool is_sign(uint16_t token);
    // The same for a token that stands for a word: only macros count. `wanted`: the only name of interest.
    Use resolve_keyword(uint32_t file, uint32_t token, uint32_t wanted = NONE);
    // The constructor that runs for the type or field that is named here, if there is no call to be seen: "FType
    // Name(1);"
    Use resolve_object(Body &body, uint32_t token);
    // "SNew(SType)": the call of the method of the class named here, see cbm_refs_creator_t.
    Use resolve_created(Body &body, uint32_t token);
    uint32_t created_type(uint32_t file, uint32_t token) const;
    bool is_no_function(Body &body, uint32_t i);                  // "x.y.z": y can only be a value
    bool is_macro_parameter(uint32_t macro, uint32_t name) const; // in the text of the macro
    bool is_changed(Body &body, uint32_t token); // the value that is named there, see cbm_ref_hit_t.written
    Access access_of(Body &body, uint32_t token);
    // The fields that get their value by its position in the list that opens at a token of the file: '{', or '(' behind
    // a class. USE_UNKNOWN: the type of the list could not be worked out; `made` is its name if that is known.
    Use filled_fields(Body &body, uint32_t token, std::vector<Filled> &out);
    const Layout &layout(uint32_t cls);                       // to be asked with try_hard()
    uint32_t operator_key(uint32_t symbol, size_t parameter); // see Shared::Operators

    const std::vector<Type> &bases(uint32_t cls);
    bool derives_from(uint32_t cls, uint32_t base);
    bool same_class(uint32_t a, uint32_t b) const;
    void add_bases(std::vector<Type> &above, size_t i, uint32_t file);
    Function function(uint32_t symbol);
    uint32_t class_of_scope(uint32_t scope, uint32_t file);
    bool is_virtual(uint32_t symbol, uint32_t owner);
    // The functions of base classes that `symbol` of class `owner` overrides: (class, function)
    typedef std::vector<std::pair<uint32_t, uint32_t>> Overridden;
    void overridden(uint32_t symbol, uint32_t owner, Overridden &out);
    // Would `symbol` override `base`, if `base` is virtual and in a base class? Unknown types fit.
    bool fits_override(uint32_t symbol, uint32_t base);
    // A definition outside of the class, which declares it, too.
    bool is_repeated(uint32_t symbol) const {
        const ni_decl_t &s = ix.decls[symbol];
        return (s.marks & CBM_PLACE_QUALIFIED) && ix.symbols_in(s.scope, s.name).size() > 1;
    }
    static bool is_destructor(std::string_view name) {
        return name.starts_with("~");
    }
    bool is_self_alias(uint32_t symbol) const; // typedef struct X X;
    bool has_unknown_base(uint32_t cls);       // one of its bases, direct or not, is not in the index
    bool is_specialization(uint32_t cls) const;
    // The type of a group that the file means.
    uint32_t meant_type(Range group, uint32_t file) {
        return choose(group, WANT_TYPE, file);
    }
    uint32_t real_class(uint32_t cls) const; // where the members of FString are: class UE_STRING_CLASS
    std::string text(const Type &t) const;
    uint32_t arguments(const View &v, uint32_t open) const {
        return count_arguments(v, open);
    }
    // The '(' of a call of the name at i: "f(", "f<int>(", "(f)(". NONE if there is none.
    uint32_t call_open(const View &v, uint32_t i) const;
    Type type_before(Body &body, uint32_t i, uint32_t *start = nullptr); // of the expression that ends at token i - 1

    // The class that an alias stands for, NONE if it is something else.
    uint32_t class_behind(uint32_t alias);
    // A member of the class or of its bases, and the class that has it.
    uint32_t member_of(uint32_t cls, uint32_t name, uint32_t *owner);
    std::vector<uint32_t> made_names(uint32_t member);
    // All these names stand in the parameters of the function, or are classes there.
    bool has_parameters(uint32_t function, const std::vector<std::string> &names);
    uint32_t super_name() const {
        return n_super;
    }

    // Does an #include lead from `file` to `other`?
    bool sees(uint32_t file, uint32_t other) {
        if (file == other) {
            return true;
        }
        const std::vector<uint32_t> &c = included(file);
        return std::binary_search(c.begin(), c.end(), other);
    }

    // How a file gets to know what another file declares. HIDDEN: not at all, so nothing of it is ever meant. AROUND:
    // only those who include the file do, or its #include is in a branch that does not count: likely at best.
    enum Sight : uint8_t { NOT_THERE, HIDDEN, AROUND, VISIBLE };
    bool knows(uint32_t file, uint32_t other) { // VISIBLE
        return sees(file, other) || (is_core(ix.path(other)) && gets_core(file));
    }
    bool is_around(uint32_t file, uint32_t other); // of one that it does not know
    bool may_know(uint32_t file, uint32_t other) { // through an #include in any branch, or of who includes it
        return reach_of(other).has(file) || (is_core(ix.path(other)) && gets_core(file));
    }

    // Third-party code that includes nothing of ours: it does not know our classes, even if it uses names like theirs.
    bool is_stranger(uint32_t file);

    // For questions that are not about a place: starts with a fresh limit.
    enum { MOST_TRIES = 64, MOST_DEPTH = 24 };
    void begin() {
        start_place();
        reset_scratch();
    }
    // Runs ask() until no limit is hit. False if that does not happen: the answer may lack something.
    template <class F> bool try_hard(F ask) {
        uint32_t before = 0;
        spent = 0;
        for (int i = 0; i < MOST_TRIES && spent < MOST_SPENT && (!i || learnt != before); i++) {
            before = learnt;
            begin();
            ask();
            if (!limited) {
                blocked = Blocked();
                return true;
            }
            unblock();
        }
        return false;
    }

    const RefIndex &ix;
    bool any_overload = false; // for the name that is asked for its class is enough, not the best overload

  private:
    struct Found {
        Type owner; // class, or T_UNKNOWN for a namespace
        Range group;
        uint32_t scope = NONE;
        bool likely = false;
        bool unseen = false;        // see is_only_one()
        const Made *made = nullptr; // declared by a macro call; then the group is empty
        Reason why = WHY_NOT_FOUND;
        explicit operator bool() const {
            return !group.empty() || made;
        }
        static Found unclear() {
            Found f;
            f.why = WHY_AMBIGUOUS;
            return f;
        }
    };
    enum Want {
        WANT_TYPE = 1,
        WANT_VALUE = 2,
        WANT_FUNCTION = 4,
        WANT_NAMESPACE = 8,
        WANT_ANY = 15,
        WANT_MACRO = 1 << 30, // only as a key of `choices`
        WANT_OFF = 1 << 21    // only as a key of `lookups`: see is_switched_off()
    };

    Shared &shared;
    Body *body = nullptr;
    int depth = 0;

    // Limits. Templates can multiply without end, so the work for one place is limited, and so is that for each fact:
    // work on a fact does not count for the place that asks first. What came out after a limit was hit is never stored.
    // Facts that were found out on the way are, so another try gets further, and what was in the way is found out in
    // between. So only what is too much work by itself remains, and the answer does not depend on what was asked
    // before.
    enum : uint32_t { MOST_WORK = 6000, MOST_TOTAL = 60000, MOST_SPENT = 120000, MOST_PENDING = 16 };
    uint32_t work = 0;   // for the place or the innermost pending fact
    uint32_t total = 0;  // since the last call from outside
    uint32_t spent = 0;  // in all tries together
    uint32_t learnt = 0; // counts what was found out and kept; if a try adds nothing, another one is of no use
    enum FactKind : uint8_t {
        FACT_ALIAS,
        FACT_VALUE,
        FACT_BASES,
        FACT_MADE,
        FACT_PARAMETERS,
        FACT_SPECIAL,
        FACT_LAYOUT
    };
    struct Pending { // a fact that is being found out, and what to go on with afterwards
        FactKind kind;
        uint32_t symbol, work, lowest;
        int depth;
        bool limited;
    };
    std::vector<Pending> pending;
    uint32_t lowest = NONE; // first of the pending facts that the value being found out depends on: a circle
    bool limited = false;   // a limit was hit on the way to the value being found out
    void start_place() {
        work = total = 0;
        depth = 0;
        limited = false;
        lowest = NONE;
        pending.clear();
        visited.clear();
    }
    struct Blocked {
        FactKind kind = FACT_ALIAS;
        uint32_t symbol = NONE;
    };
    Blocked blocked; // the first fact that could not be found out because too much was going on already
    void unblock();
    bool begin_fact(FactKind kind, uint32_t symbol); // false: it cannot be found out now
    bool end_fact();                                 // true if the value may be stored
    void hit_limit() {
        if (blocked.symbol == NONE && !pending.empty()) {
            blocked = {pending.back().kind, pending.back().symbol};
        }
        limited = true;
    }
    // Is this too deep within other things? What is behind a limit like that is found out by itself, or not at all.
    bool too_deep(int most) {
        if (depth > most) {
            hit_limit();
        }
        return depth > most;
    }
    bool too_much() {
        spent++;
        if (++work > MOST_WORK || ++total > MOST_TOTAL) {
            hit_limit();
            return true;
        }
        return false;
    }
    std::vector<uint32_t> visited; // classes of the member lookups that are running
    struct Memory {                // for types
        std::vector<std::unique_ptr<char[]>> chunks;
        size_t chunk = 0, used = 0; // the one in use
        void *take(size_t bytes);
        void reset() {
            enum { KEPT = 16 };
            chunk = used = 0;
            if (chunks.size() > KEPT) {
                chunks.resize(KEPT);
            }
        }
    };
    Memory scratch; // until the next body is loaded
    uint32_t scratch_round = 0;
    void reset_scratch() {
        scratch.reset();
        unsure_bases.clear();
        scratch_round++;
    }
    Memory permanent;                                             // for the facts that all threads share
    std::vector<std::unique_ptr<std::vector<Type>>> unsure_bases; // that could not be stored; until the next body
    mutable uint32_t regions_file = NONE;
    struct Region {                     // of a symbol
        uint32_t start, symbol, around; // `around`: the region that it lies in
        bool operator<(const Region &o) const {
            return start != o.start ? start < o.start : symbol < o.symbol;
        }
    };
    mutable std::vector<Region> regions;
    void read_regions(uint32_t file) const;
    uint32_t enclosing_scope(uint32_t file, uint32_t token) const;
    // "UPROPERTY(EditAnywhere, Category = Foo)": from '(' to ')', of the last file
    uint32_t specifiers_file = NONE;
    std::vector<std::pair<uint32_t, uint32_t>> specifiers;
    bool is_specifier(uint32_t file, uint32_t token);
    Use resolve_specifier(Body &b, uint32_t token);
    uint32_t local_class(const Local &l) const; // a class of the function itself, NONE if the index does not have it
    struct Closure {
        uint32_t file = NONE;
        std::vector<uint32_t> files; // sorted: what the file includes, directly or not
    };
    std::vector<Closure> closures;
    std::vector<uint32_t> seen_stamp;
    uint32_t seen_now = 0;
    const std::vector<uint32_t> &includes_of(uint32_t file);
    const std::vector<uint32_t> &included(uint32_t file);
    const Reach &reach_of(uint32_t file);
    uint32_t usings_file = NONE;
    std::vector<Using> usings;
    struct Cached {
        uint64_t key = ~0ull;
        Range group;
    };
    std::vector<Cached> cache;
    struct CachedLookup {
        uint32_t name = NONE, scope = NONE, file = NONE, want = 0, self = NONE;
        Found found;
    };
    std::vector<CachedLookup> lookups;
    struct CachedChoice {
        const uint32_t *first = nullptr;
        uint32_t file = NONE, want = 0, symbol = NONE;
        bool ambiguous = false, guess = false;
    };
    std::vector<CachedChoice> choices;
    CachedChoice &choice(Range g, uint32_t file, uint32_t want) {
        uint64_t key = uint64_t(g.first - ix.index->by_scope) << 32 | file;
        return choices[(key ^ want * 0xD6E8FEB86659FD93ull) * 0x9E3779B97F4A7C15ull >> 48];
    }
    bool mentions_type(uint32_t name, uint32_t file) const;
    Sight visibility(Range g, uint32_t want, uint32_t file);
    bool is_generated(
        uint32_t name) const; // by Unreal's header tool: StaticClass(), StaticStruct(), IFoo::Execute_Bar()
    Type generated_type(uint32_t name) const;
    uint32_t outer_class(uint32_t name) const;
    uint32_t choose_uncached(Range g, uint32_t want, uint32_t file, bool &ambiguous, bool &guess);
    uint32_t choose_unseen(Range g, uint32_t want, uint32_t file, uint32_t best, bool &guess);
    Type known_here(Type t, uint32_t file);

    void *allocate(size_t bytes) {
        return scratch.take(bytes);
    }
    Type lasting(const Type &t, int level = 0); // a copy in permanent memory
    std::vector<Type> lasting(std::vector<Type> types) {
        for (Type &t : types) {
            t = lasting(t);
        }
        return types;
    }
    const Type *keep(const Type &t);
    const Env *bind(uint32_t name, const Type &t, const Env *next);
    View file_view(uint32_t file) const;
    Range group(uint32_t scope, uint32_t name);

    // syntax
    uint32_t skip_group(const View &v, uint32_t i) const;                       // index of the closing bracket
    uint32_t skip_angles(const View &v, uint32_t i, bool header = false) const; // behind '>', 0 = no template arguments
    uint32_t angles_start(const View &v, uint32_t i) const;                     // the '<' for the '>' at i, 0 = none
    bool parse_path(const View &v, uint32_t i, bool expression, Path &path) const;
    uint32_t count_arguments(const View &v, uint32_t open) const;

    // lookup
    bool wanted(uint32_t symbol, uint32_t want, uint32_t file) const;
    bool any_wanted(Range g, uint32_t want, uint32_t file);
    // `ambiguous`: two are as good. `guess`: of a type, no #include leads to it, and there are others.
    uint32_t choose(Range g, uint32_t want, uint32_t file, bool *ambiguous = nullptr, bool *guess = nullptr);
    bool find_member(const Type &cls, uint32_t name, uint32_t want, uint32_t file, Found &out, int level = 0);
    Found lookup(uint32_t name, uint32_t want, const Context &c);
    Found lookup_uncached(uint32_t name, uint32_t want, const Context &c);
    // Code that is switched off means what is switched off as well. Not for facts: they are the same for all.
    bool is_switched_off() const {
        return body && body->off && pending.empty();
    }
    uint32_t best_known(const Found &f, uint32_t want, uint32_t file);
    // "A::Name": in a namespace, and in those that it takes in with "using".
    Found look_into(uint32_t scope, uint32_t name, uint32_t want, uint32_t file, int level = 0);
    Found look_through_usings(uint32_t scope, uint32_t name, uint32_t want, uint32_t file, int level);
    bool is_only_one(Range g, uint32_t want, uint32_t file);
    Found lookup_anywhere(uint32_t name, uint32_t want, const Context &c, int args);
    Found lookup_anywhere_uncached(uint32_t name, uint32_t want, const Context &c, int args);
    void read_usings(uint32_t file);
    const std::vector<Using> &usings_of(uint32_t file);
    bool is_within(uint32_t scope, uint32_t outer) const;
    bool is_vague(Range g, uint32_t want, uint32_t file);
    const Env *env_of(const Type &t, const Env *next, int level = 0);
    Context context_of(uint32_t symbol, const Type *owner);
    bool is_template_parameter(uint32_t name, const Context &c, bool *is_type);
    struct Parameter {
        uint32_t name, value, end;
        bool is_type;
    };
    std::vector<Parameter> template_parameters(uint32_t symbol) const;

    // types
    Type parse_type(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next, bool pointers = true);
    Type type_of_path(const View &v, const Path &p, uint32_t parts, const Context &c);
    Type type_from(const Found &f, uint32_t name, const Type *args, uint32_t arg_count, const Context &c);
    uint32_t place_in_file(const View &v, uint32_t i, const Context &c) const;
    const Type *parse_args(const View &v, const Path::Part &part, const Context &c, uint32_t &count);
    // The class template or its specialization for these arguments.
    uint32_t specialization(uint32_t cls, const Type *args, uint32_t count);
    bool is_specialized_for(uint32_t cls, const Type *args, uint32_t count);
    const std::vector<Type> &special_arguments(uint32_t cls, std::vector<Type> &own);
    int fits_specialization(const Type &wanted, const Type &given);
    std::string_view number_text(const Type &number);
    bool converts(const Type &from, const Type &to); // by a constructor
    bool transform(uint32_t name, const Type *args, uint32_t count, Type &out) const;
    Type alias_target(uint32_t symbol, const Type *owner, const Type *args, uint32_t arg_count);
    Type value_type(uint32_t symbol, const Type *owner);
    // `given`: types of the arguments of the call, to find template arguments with.
    Type result_type(uint32_t symbol, const Type *owner, const Type *args = nullptr, uint32_t arg_count = 0,
                     const std::vector<Type> *given = nullptr);
    void unify(const Type &parameter, const Type &argument, const Env **env);
    Type pointee(const Type &t);      // of "->"
    Type dereferenced(const Type &t); // of "*"
    Type element(const Type &t);      // of "[]"
    static Type element_of(const Type &container, uint32_t arg);
    Type range_element(const Type &t); // of "for (x : t)"
    Type call_operator(const Type &t, uint32_t name);
    Type call_operator_uncached(const Type &t, uint32_t name);
    std::vector<Type> read_bases_in(uint32_t cls, const Context &c);

    // expressions
    Type local_type(Local &l);
    Local *find_local(uint32_t name, uint32_t i);
    enum { LEVEL_ASSIGN = 2, LEVEL_POSTFIX = 20 };
    Type expression(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next, int least = 0);
    Type unary(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next);
    Type postfix(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next);
    Type postfix_uncached(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next);
    Type primary(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next);
    Type named(const View &v, uint32_t i, uint32_t end, const Context &c, uint32_t &next);
    Type member_type(const Type &t, const View &v, uint32_t i, const Context &c, uint32_t &next);
    Type lambda_result(const Type &lambda, const Context &c);
    Type call_result(const Found &f, const Type *args, uint32_t arg_count, const View &v, uint32_t open,
                     const Context &c);
    uint32_t expression_start(const View &v, uint32_t last) const;
    static uint32_t path_start(const View &v, uint32_t i) { // of "this->A.B" for B
        while (i > 1 && (v.t[i - 1] == '.' || v.t[i - 1] == TK_ARROW || v.t[i - 1] == TK_SCOPE) &&
               (v.is_name(i - 2) || v.t[i - 2] == K_THIS)) {
            i -= 2;
        }
        return i;
    }
    struct Candidate {
        uint32_t symbol;
        Type owner;
        bool fits;
        int score;
    };
    void add_candidates(const Found &f, int args, uint32_t file, std::vector<Candidate> &out);
    void add_from_elsewhere(const Found &f, uint32_t name, int args, const std::vector<Type> &types, const Context &c,
                            std::vector<Candidate> &out);
    const std::vector<Type> &parameters(uint32_t symbol, const Type &owner, std::vector<Type> &own);
    bool can_be_same(const Type &a, const Type &b);
    bool same_value(Type a, Type b); // apart from "const" and "&"
    int judge(const Candidate &candidate, const std::vector<Type> &types);
    // How well something fits, in steps of FIT for the type; what is left tells "const X &" from "X &&". MISFIT: it
    // does not fit at all.
    enum { FIT = 16, MISFIT = -4 * FIT, HOPELESS = -40 * FIT };
    int judge(const Type &parameter, const Type &argument);
    static int judge_type_only(const Type &p, const Type &a);
    static int judge_reference(const Type &p, const Type &a);
    int judge_arguments(uint32_t function, const std::vector<Type> &parameters, const Type *args, size_t count);
    int judge_object(uint32_t method, const Type &object) const;
    std::vector<Type> argument_types(const View &v, uint32_t open, const Context &c);
    // The function that a call means; `open` NONE: named without a call. Owner: the class that declares it.
    // `any`: one that fits the number of arguments is enough. `skipped`: so many arguments are not for the function.
    Candidate choose_overload(const Found &f, const View &v, uint32_t open, const Context &c, uint16_t *fitting,
                              bool any = false, uint32_t skipped = 0);
    bool imports(uint32_t cls, uint32_t name);            // "using Base::Name;" in the class
    bool is_kept(const View &v, const Context &c) const { // what comes out can be kept in the body
        return body && v.t == body->view.t && &c == &body->context && !limited && depth < DEEPEST_KEPT;
    }
    enum { DEEPEST_KEPT = 20 };
    uint32_t place_in_body(const View &v, uint32_t i) const {
        return !body ? uint32_t(NONE) : v.t == body->view.t ? i : v.place;
    }
    uint32_t next_argument(const View &v, uint32_t i, uint32_t end) const; // behind the next ','
    uint32_t argument_at(const View &v, uint32_t open, int index) const;   // where it starts

    // operators
    static int operator_level(const View &v, uint32_t i, uint32_t &length); // 0 = none with two operands
    static bool is_object(const Type &t) {                                  // operators of classes may take it
        return t.kind == T_CLASS && !t.pointers;
    }
    bool is_enum(const Type &t) const {
        return is_object(t) && ix.decls[t.symbol].kind == CBM_SYM_ENUM;
    }
    Type operated(const View &v, uint32_t sign, const Type &left, const Type &right, const Context &c);
    Candidate find_operator(uint32_t name, const std::vector<Type> &types, const Context &c);
    void keys_of(const Type &t, uint32_t file, std::vector<uint32_t> &keys);
    enum NameIs { IS_VALUE, IS_TYPE, IS_TEMPLATE, IS_UNKNOWN };
    NameIs name_is(const View &v, uint32_t i);
    bool ends_type(const View &v, uint32_t i);    // so that "*" and "&" behind it belong to a declaration
    bool ends_operand(const View &v, uint32_t i); // so that what comes next is no unary operator
    bool is_bracket(const View &v, uint32_t i);   // the '<' or '>' at i encloses template arguments
    bool is_bracket_at(const View &v, uint32_t i);
    uint32_t operand_start(const View &v, uint32_t i, int level); // of the left operand of the operator at i
    static uint32_t formula_start(const View &v, uint32_t i);     // of the whole expression around it
    const Body::Operands *find_operands(Body &b, uint32_t i);
    bool initializes(const View &v, uint32_t i) const; // the '=' at i belongs to a declaration
    bool ends_declaration(const Body &b, uint32_t i) const;
    bool calls_function(const View &v, uint32_t i);
    Type called_member(const View &v, uint32_t i, const Context &c);
    bool takes_everything(uint32_t function, const std::vector<Type> &types); // a template for whatever comes
    // Is such a template meant? Only by a class that it can see, and that has the members which it calls.
    bool is_meant(uint32_t function, const std::vector<Type> &types, const Context &c);
    const std::vector<uint32_t> &needs_of(uint32_t function);
    bool is_trailing(const Body &b, const View &v, uint32_t arrow); // "auto f() -> FType"
    Sign written_sign(Body &b, uint32_t i, Reason &why);
    Use resolve_sign_once(Body &b, uint32_t i, uint32_t wanted);
    SourceText source, number_source;
    std::unordered_map<uint64_t, std::string> number_texts; // by file and token

    // constructors
    // braced lists and types without a name
    bool unnamed_member(const Type &t, uint32_t name, Found &out);
    uint32_t bracket_around(const View &v, uint32_t i, uint32_t &commas);
    static uint32_t brace_around(const View &v, uint32_t i);
    struct {
        const uint16_t *tokens;
        uint32_t start, open, commas;
    } last_bracket = {}; // of the body
    Type parameter_type(const View &v, uint32_t open, uint32_t index, const Context &c);
    Type function_parameter(const Type &wrapper, uint32_t index);
    bool is_declared_here(const View &v, uint32_t i);
    Type returned_type(const View &v, uint32_t i, const Context &c);
    Type braced_type(const View &v, uint32_t open, const Context &c);
    Type braced_type_uncached(const View &v, uint32_t open, const Context &c);
    Type braced_member(const View &v, uint32_t i, const Context &c, Found *found = nullptr);

    // values by position
    struct List;
    bool makes_constructor(uint32_t cls, uint32_t open);
    // What stands in the braces of a type: "TArray<FType> A = {{1, 2}, {3, 4}}".
    enum Holds : uint8_t { HOLDS_OTHER, HOLDS_ELEMENTS, HOLDS_PAIRS, IS_PAIR };
    Holds held_by(const Type &t) const;
    Type held_in_base(const View &v, uint32_t open, const Type &t, uint32_t at, uint32_t index, const Context &c);
    bool has_extra_braces(const View &v, uint32_t open, const Type &element, uint32_t at);
    bool are_elements(const View &v, uint32_t open, const Type &element, const Context &c);
    Type one_or_several(const Found &f, const Type &owner, const View &v, uint32_t open, uint32_t index,
                        const Type &chosen, const Context &c);
    Layout read_layout(uint32_t cls);
    void take_value(List &l);
    int array_size(uint32_t field, uint32_t level);
    void fill_value(List &l, const Type &t, uint32_t field, uint32_t level);
    void fill_parts(List &l, const Type &t, const Layout &all);
    void fill_array(List &l, const Type &t);
    Type type_in_list(const View &v, uint32_t open, const Type &t, uint32_t at, uint32_t index, const Context &c);
    Type built_type(Body &b, uint32_t open);
    Use read_list(Body &b, uint32_t open, std::vector<Filled> &out);

    uint32_t choose_constructor(const Type &cls, const std::vector<Type> &args, bool braces, const Context &c,
                                bool &likely);
    Type named_class(const View &v, uint32_t i, const Context &c, uint32_t &behind);
    // The constructor of an object that somebody else makes, see CBM_REFS_OBJECT; the class if none fits.
    uint32_t object_constructor(const Type &cls, const Context &c);
    // The function template with an argument that lies between `start` and `behind`: "F<A, FType>(". Else NONE.
    struct TemplateCall {
        uint32_t name = NONE, index = 0, open = 0; // token, number of the argument, '('
        bool last = false;                         // there is no other argument behind it
    };
    TemplateCall template_call(const View &v, uint32_t start, uint32_t behind) const;
    uint32_t made_by_body(uint32_t function, int level);
    uint32_t templates_made(uint32_t scope, uint32_t name);
    Use resolve_made(Body &b, uint32_t start, uint32_t behind, const Type &cls);
    bool declares_object(const View &v, uint32_t &name) const;
    Use resolve_object_once(Body &b, uint32_t i);
    bool only_names_type(const View &v, uint32_t start, uint32_t open);
    bool declares_constructor(const View &v, uint32_t start, uint32_t open);
    const Creator *creator_around(const View &v, uint32_t start, uint32_t &open);
    Use resolve_created_once(Body &b, uint32_t i);

    // what changes a value
    bool is_in_initializers(const View &v, uint32_t i, uint32_t token) const;
    bool initializes(uint32_t file, uint32_t token, uint32_t around);
    bool resolve_initialized(Body &b, uint32_t i, Use &use);
    bool is_assigned(const View &v, uint32_t i, uint32_t begin = 0) const; // `begin`: of the text of a macro
    bool is_written_argument(Body &b, uint32_t i);
    bool binds_reference(const Body &b, uint32_t i) const;
    Access access_once(Body &b, uint32_t i);
    Type own_class(const Context &c) { // T_CLASS, with symbol NONE if there is none
        Type self = c.self;
        if (self.kind != T_CLASS) {
            self = Type();
            self.kind = T_CLASS;
            self.symbol = class_of_scope(c.scope, c.file);
        }
        return self;
    }

    // macros
    struct Token {
        uint16_t token;
        uint32_t name, origin = NONE;
    };
    bool is_annotation(uint32_t name) const;
    static bool is_caps(std::string_view text) {
        return std::none_of(text.begin(), text.end(), [](char c) { return c >= 'a' && c <= 'z'; });
    }
    static bool is_core(std::string_view path); // other files get its macros even if they do not include it themselves
    bool gets_core(uint32_t file) {             // but not all
        return !is_stranger(file);
    }
    // The name is a macro for this file. `sure`: not only by its capital letters.
    bool macro_here(uint32_t name, uint32_t file, bool sure = false);
    int macro_value(uint32_t name, int level, bool rough);
    bool is_default(uint32_t macro) const;
    const std::vector<std::pair<uint32_t, uint32_t>> &inactive_ranges(uint32_t file, bool rough = false);
    // `within`: branches that this token is in, too, do not count: code that is switched off means its own class.
    bool is_inactive(uint32_t file, uint32_t token, bool rough = false, uint32_t within = NONE);
    // In a branch whose condition nobody knows.
    bool is_unclear(uint32_t file, uint32_t token, uint32_t within = NONE);
    bool takes_arguments(uint32_t macro) const;
    // Parameters of the macro that stand behind "." "->" or "::" in what it becomes: "this->Assert.param". One bit
    // each.
    uint32_t member_parameters(uint32_t macro);
    // Those that only become a string: "#Name", also in a macro that they are passed to.
    uint32_t text_parameters(uint32_t macro);
    uint32_t written_parameters(uint32_t macro); // "param = 1", also in a macro that they are passed to
    // Which parameters pass `fits(view, token, macro or NONE, argument)` where they stand: in one place, or `all` of
    // them. The macro is the one that they are an argument of.
    template <class F> uint32_t judge_parameters(uint32_t macro, bool all, F fits);
    std::vector<uint32_t> macros; // for which it is running
    bool macro_circle = false;
    // The macro call around token i, and which argument that belongs to. `open`: of the next bracket around that.
    uint32_t macro_around(Body &b, uint32_t i, uint32_t &argument, uint32_t &open);
    bool is_member_argument(Body &b, uint32_t i);
    bool is_text_argument(Body &b, uint32_t i);
    bool is_mutable(uint32_t field) const;
    // An #include leads to it, or it is one of the core; and no condition switches it off.
    bool reaches_macro(uint32_t macro, uint32_t file);
    bool knows_macro(uint32_t macro, uint32_t file) { // it may be switched off
        return knows(file, ix.decls[macro].file);
    }
    uint32_t macro_definition(uint32_t name, uint32_t file, bool *ambiguous = nullptr);
    size_t expand(const std::vector<Token> &in, size_t i, uint32_t file, uint32_t from, std::vector<Token> &out,
                  int level);
    std::unique_ptr<Expansion> expansion(const View &v, uint32_t i, uint32_t file, uint32_t *behind);
    std::unique_ptr<Expansion> made_by(uint32_t file, uint32_t open);
    Type made_type(uint32_t file, uint32_t open, uint32_t name, bool function, const Context &c);
    Type made_member_type(const Type &owner, const Made &made, uint32_t name);
    std::vector<Type> made_bases(uint32_t symbol, const Context &c);
    const Made *made_member(uint32_t cls, uint32_t name);
    void read_included_members(uint32_t cls, uint32_t token, std::unordered_map<uint32_t, Made> &found);
    std::unordered_map<uint32_t, uint32_t> meant_macros; // by name: the definition that counts for expand()
    uint32_t find_scope(uint32_t scope, uint32_t file);  // the class that "A" in "void A::f()" means
    uint32_t renamed(uint32_t name, uint32_t file);      // what a macro stands for that names a class

    // the body
    static void copy_tokens(const View &v, uint32_t first, uint32_t last, Body &b);
    static std::vector<uint32_t> match_brackets(const std::vector<uint16_t> &tokens);
    void read_local_enum(Body &b, uint32_t i, uint32_t scope_end);
    void find_locals(Body &b, uint8_t kind, uint32_t name_at, uint32_t body_at);
    void read_made_parameters(Body &b);
    uint32_t class_of_method(uint32_t function); // see cbm_refs_method
    Type method_parameter(uint32_t cls);
    bool local_member(const Type &t, uint32_t name, Type &out); // of a class defined in the function
    enum DeclarationIn { IN_STATEMENT, IN_PARAMETERS, IN_CONDITION, IN_CATCH, IN_MACRO };
    void read_declaration(Body &b, uint32_t i, uint32_t scope_end, DeclarationIn in);
    uint32_t header_end(const View &v, uint32_t i) const;
    uint32_t class_name(const View &v, uint32_t i) const;
    uint32_t list_start(const View &v, uint32_t i) const;
    uint8_t dimensions(const View &v, uint32_t i) const;
    bool is_operand(Body &b, uint32_t i, const Path &p);
    void read_parameters(Body &b, uint32_t open, uint32_t scope_end);
    uint32_t statement_end(const View &v, uint32_t i) const;

    Use resolve_in(Body &body, const View &v, uint32_t i);
    // "offsetof(FType, Name)": FType
    Type offset_type(const View &v, uint32_t i, const Context &c);
    // Tries again as long as a try finds out something new.
    template <class F> Use resolve_with(Body &b, F once) {
        body = &b;
        Use use;
        uint32_t before = 0;
        spent = 0;
        for (int tries = 0; tries < MOST_TRIES && spent < MOST_SPENT && (!tries || learnt != before); tries++) {
            before = learnt;
            start_place();
            use = once();
            use.limited = limited;
            if (!limited) {
                break;
            }
            unblock();
        }
        if (use.limited && use.decided) { // something that was not found out may speak for another one
            use.likely = true;
            use.limited = false;
        }
        blocked = Blocked();
        body = nullptr; // it belongs to the caller
        return use;
    }
    void reload_large(Body &b, uint32_t token);
    bool is_declared(uint32_t symbol, uint32_t token, bool made) const;
    Use resolve_once(Body &b, uint32_t i);
    bool resolve_destructor(Body &b, const View &v, uint32_t i, Use &use);
    // After the expansion of the macro call around i. `member`: only if the token is behind "." there, whatever it
    // means.
    Use resolve_expanded(Body &body, uint32_t i, bool member = false);
    Type type_before(const View &v, uint32_t i, const Context &c, uint32_t *start);
    void decide(Use &use, Found f, const View &v, uint32_t i, const Context &c);
    bool is_qualifier(const View &v, uint32_t i) const;

    // names with a meaning of their own
    uint32_t n_super, n_this_class, n_static_class, n_static_struct, n_arrow, n_star, n_square, n_call, n_begin,
        n_assign, n_offsetof, n_builtin_offsetof, n_equal, n_initializer_list;
};

int common_folders(const char *a, const char *b);

} // namespace refs
