// Questions about calls and uses, answered from the index by many threads at once.
#pragma once
#include "refs/refs.h"
#include "refs/refs_resolve.h"
#include "refs/refs_shared.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace refs {

// In a large tree one scope can have a function and a type of the same name: they belong to different programs.
enum Sort : uint8_t { SORT_VALUE /* functions, too */, SORT_TYPE, SORT_NAMESPACE, SORT_MACRO };
inline Sort sort_of(uint8_t kind) {
    return kind == CBM_SYM_MACRO       ? SORT_MACRO
           : kind == CBM_SYM_NAMESPACE ? SORT_NAMESPACE
           : is_type_kind(kind)        ? SORT_TYPE
                                       : SORT_VALUE;
}
inline uint64_t sort_key(uint32_t scope, Sort sort) {
    return uint64_t(sort) << 32 | scope;
}

// One thing that a name stands for: all declarations of a name in one scope that are of one sort.
struct Target {
    uint32_t name = NONE, scope = NONE;
    Sort sort = SORT_VALUE;
    std::vector<uint32_t> symbols;       // all declarations
    std::unordered_set<uint32_t> above;  // scopes of base classes with the function that it overrides
    int min_args = 0, max_args = 0xFFFF; // of the function with the fewest and the one with the most
    bool is_function = false, is_macro = false, is_virtual = false;
    bool is_constructor = false, is_destructor = false;
    bool is_operator = false; // called with a sign: "==", "->"
    bool only_near = false; // others of this name and scope may be something else: those whose files know nothing of it
    bool only_these = false; // the other overloads do not count
    bool generated = false;  // StaticClass() of a reflected class: no source declares it, the symbol is the class
    bool sure = true;        // false: a limit was hit, some of `above` may be missing
    // Classes that share the text of their members, as FString and FAnsiString do: the one that was asked for.
    uint32_t as_class = NONE;
    // Written by the header tool: "Foo", which calls Foo_Implementation, and the name "Execute_Foo", which calls Foo.
    uint32_t generated_caller = NONE, wrapper = NONE;
};

struct Place {
    uint32_t file, token, around; // around: symbol of the function, class ... it stands in
    int target;                   // index, or -1
    cbm_ref_certainty_t certainty;
    Use use;
};

struct Limits {
    uint32_t uses = ~0u;                      // bit mask of cbm_ref_use_t
    bool calls_only = false;                  // arguments must follow
    bool signs = false;                       // also calls that are written as an operator
    bool writes_only = false;                 // of values only the places that write them
    uint32_t first_file = 0, end_file = NONE; // only places in these
    bool keep_unresolved = true;
    ULONGLONG stop_at = 0; // GetTickCount64(), 0 = never
    const volatile long *cancelled = nullptr;
    bool is_over() const {
        return (cancelled && *cancelled) || (stop_at && GetTickCount64() >= stop_at);
    }
};

struct Answer {
    std::vector<Place> places; // ordered by certainty, file and token
    uint64_t by_certainty[CBM_REF_CERTAINTY_COUNT] = {};
    uint64_t left_out = 0, unlikely = 0, other = 0, files = 0;
    uint64_t limited = 0;         // unresolved because of the work limit
    uint64_t signs = 0;           // the sign of the operator, but operands of unknown type: not in `places`
    uint64_t changed = 0;         // places in files that have changed since they were indexed
    uint64_t unknown_aliases = 0; // that may be other names of the class
    bool aliases_left = false;    // those of third-party classes were not looked for: too many classes
    bool stopped = false;         // time is up, or cancelled
    void add(const Answer &part);
};

cbm_ref_use_t use_of(const Use &use);
std::string_view without_tail(std::string_view name);

class Engine {
  public:
    Engine(const RefIndex &ix, int threads);

    // "AActor::Tick". `kinds`: bit mask of cbm_sym_kind_t; only what is declared in files [first_file, end_file).
    // If the class only inherits the name, the target is that of the base class.
    std::vector<Target> find(const char *text, uint32_t kinds, uint32_t first_file, uint32_t end_file);
    // The last find("A::operator==") met several classes A, and one of them has no such operator.
    bool classes_without = false;
    // The targets must have the same name.
    Answer uses(const std::vector<Target> &targets, const Limits &limits);
    // What the body of a function uses, in the order of the source.
    std::vector<Place> uses_in(uint32_t function, const Limits &limits);
    // Functions below that override it, each with its class; and those above. False if a limit was hit.
    bool overriders(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out, const Limits &limits);
    bool overridden(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out);
    // The target that a symbol belongs to.
    Target target_of(uint32_t symbol);
    // The same without what only shares its name: static functions of other files, overloads in headers that the file
    // `from` does not include (NONE: any may be meant).
    Target near_target(uint32_t symbol, uint32_t from);

    // Does the place change the value that is named there? See cbm_ref_hit_t.written.
    bool is_written(const Place &p) const;

    // Calls run(from, to, thread) for parts of [0, count). Throws what a thread threw.
    void parallel(size_t count, size_t step, const std::function<void(size_t, size_t, int)> &run);
    Resolver &resolver(int thread = 0);

    const RefIndex &ix;

  private:
    typedef std::pair<uint32_t, uint32_t> Member; // scope of a class and name of a field, or Super
    struct Worker {                               // of one thread at a time
        std::unique_ptr<Resolver> resolver;
        Body body;
        std::vector<uint32_t> tokens;
        std::vector<Member> members;
    };
    Shared shared;
    std::vector<Worker> workers;
    struct Asked; // the targets of a question, by scope
    void look_at_file(uint32_t file, const Asked &asked, const Limits &limits, Worker &w, Answer &out);
    void look_at_name(uint32_t file, uint32_t token, bool wrapper, const Asked &asked, const Limits &limits, Worker &w,
                      Answer &out);
    bool look_at_object(uint32_t file, uint32_t token, const Asked &asked, Worker &w, Answer &out);
    void look_for_token(const Asked &asked, const Limits &limits, std::vector<Answer> &parts);
    void look_at_members(const Asked &asked, const Limits &limits, std::vector<Answer> &parts);
    void add_generated(const std::vector<Target> &targets, const Limits &limits, Answer &all) const;
    void generated_uses(uint32_t function, std::vector<Place> &out) const;
    void read_operators();

    struct Filter {
        uint32_t kinds, first_file, end_file;
        bool takes(const ni_decl_t &d) const {
            return (!kinds || (kinds >> d.kind & 1)) && d.file >= first_file && d.file < end_file;
        }
    };
    void finish(Target &t);
    uint32_t reflected(uint32_t scope, std::string_view name) const;
    std::vector<uint32_t> classes_named(const std::string &scope);
    std::vector<Target> find_here(const std::string &scope, uint32_t name, const Filter &filter);
    std::vector<uint32_t> find_inherited(const std::string &scope, uint32_t name, const Filter &filter,
                                         std::vector<Target> &out);
    void find_friends(std::vector<uint32_t> &classes, uint32_t name, const Filter &filter, std::vector<Target> &out);
    void find_generated(const std::string &scope, std::string_view name, std::vector<Target> &out);
    const std::vector<uint32_t> &aliases_of(uint32_t cls, bool foreign, uint64_t &unknown);
    bool has_token(const ni_decl_t &d, uint16_t token) const;
    bool has_name(const ni_decl_t &d, uint32_t name) const;
    // By scope and name of the class. Those of third-party code are added when somebody asks for such a class.
    std::unordered_map<uint64_t, std::vector<uint32_t>> aliases;
    std::unordered_set<uint64_t> foreign_done;
    std::vector<uint32_t> foreign_aliases;
    std::vector<uint32_t> unknown_aliases; // too much work
    bool aliases_known = false;
};

} // namespace refs
