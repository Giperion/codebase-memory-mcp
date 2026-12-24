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

// One thing that a name stands for: the declarations of a name in one scope that are of one sort and the same symbol,
// see Engine::same_symbol().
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
    std::vector<uint32_t> made_names; // of a member that a macro declares: "_Text" and "Text_Lambda" for "Text"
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
    bool likely_last = false;                 // see cbm_ref_query_t
    uint32_t first_file = 0, end_file = NONE; // only places in these
    bool keep_unresolved = true;
    int64_t stop_at = 0; // see now(), 0 = never
    const volatile long *cancelled = nullptr;
    size_t most_memory = size_t(2) << 30; // that the question may take
    bool is_over() const {
        return (cancelled && *cancelled) || (stop_at && now() >= stop_at);
    }
    // In milliseconds. GetTickCount64() only moves every 16 of them, and that is a lot of work.
    static int64_t now() {
        static const int64_t per_second = [] {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return int64_t(f.QuadPart);
        }();
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart / (per_second / 1000);
    }
};

struct Others { // places that mean something else, see cbm_ref_result_t
    uint64_t all = 0, own = 0, in_text = 0, annotation = 0, local = 0, made = 0;
    void add(const Others &o) {
        all += o.all;
        own += o.own;
        in_text += o.in_text;
        annotation += o.annotation;
        local += o.local;
        made += o.made;
    }
};

struct Answer {
    std::vector<Place> places; // ordered by certainty, file and token
    uint64_t by_certainty[CBM_REF_CERTAINTY_COUNT] = {};
    uint64_t left_out = 0, unlikely = 0, files = 0;
    Others other;
    uint64_t likely = 0;          // of the resolved ones, see cbm_ref_hit_t
    uint64_t why[WHY_COUNT] = {}; // of the unresolved ones
    uint64_t limited = 0;         // unresolved because of the work limit
    uint64_t signs = 0;           // the sign of the operator, but operands of unknown type: not in `places`
    uint64_t changed = 0;         // places in files that have changed since they were indexed
    uint64_t unknown_aliases = 0; // that may be other names of the class
    uint64_t unknown_created = 0; // places that call the method for an object of an unknown class: "SNew(T)"
    uint64_t handed_classes = 0;  // places that give the class to an unknown function template: "x.Add<FType>()"
    uint64_t of_class = 0; // a constructor was asked for, and these make an object of the class with an unknown one
    uint64_t unknown_lists = 0; // braced lists of unknown type, which may give the field its value by position
    // Of the places that do not write the value, if only those that do were asked for: see Access.
    uint64_t inside = 0, handed = 0;
    bool aliases_left = false; // those of third-party classes were not looked for: too many classes
    bool stopped = false;      // time is up, or cancelled
    bool crowded = false;      // stopped because it took too much memory
    void add(const Answer &part);
    void count(const Place &p); // in `by_certainty`, `likely` and `why`
};

cbm_ref_use_t use_of(const Use &use);
std::string_view without_tail(std::string_view name);

// The tokens where lists open that can give values by their position: "{1, 2}" with at least so many values, and '('
// behind one of these names, by their number in the file; none if it is empty.
void find_lists(const uint16_t *tokens, uint32_t count, uint32_t least, const std::vector<bool> &names,
                std::vector<uint32_t> &out);

class Engine {
  public:
    Engine(const RefIndex &ix, int threads);

    struct Filter {
        uint32_t kinds, first_file, end_file; // bit mask of cbm_sym_kind_t, 0 = all; files [first_file, end_file)
        uint32_t line = 0;                    // of the declaration, 0 = any
        bool takes(const ni_decl_t &d) const {
            return (!kinds || (kinds >> d.kind & 1)) && d.file >= first_file && d.file < end_file &&
                   (!line || d.line == line);
        }
    };
    // "AActor::Tick". If the class only inherits the name, the target is that of the base class.
    std::vector<Target> find(const char *text, const Filter &filter);
    // The last find("A::operator==") met several classes A, and one of them has no such operator.
    bool classes_without = false;
    Answer uses(const std::vector<Target> &targets, const Limits &limits);
    // What the body of a function uses, in the order of the source.
    std::vector<Place> uses_in(uint32_t function, const Limits &limits);
    // Before each question: its limits begin anew.
    void begin_question();
    bool was_crowded() const { // since then
        return crowded;
    }
    // Functions below that override it, each with its class; and those above. False if a limit was hit. `unknown`:
    // classes that may be missing, because they have such a function and a base class that is not in the index.
    bool overriders(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out, const Limits &limits,
                    std::vector<uint32_t> &unknown);
    bool overridden(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out);
    // A number that all declarations of the same symbol share.
    uint32_t same_symbol(uint32_t symbol);
    // What cbm_refs_meaning() has found.
    std::vector<Target> targets_of(const cbm_ref_id_t &id);
    // The same symbol, of functions the same overload; no forward declarations if there is a definition.
    std::vector<uint32_t> declarations_of(uint32_t symbol);
    // The target that a symbol belongs to.
    Target target_of(uint32_t symbol);
    // The same without what only shares its name: static functions of other files, overloads in headers that the file
    // `from` does not include (NONE: any may be meant).
    Target near_target(uint32_t symbol, uint32_t from);

    // Can the target get its value by position, as in "T{1, 2}"? `values`: a list needs so many for that. `unknown`: it
    // is a field of such a class, but its place among the others could not be worked out.
    bool fills_by_position(const Target &t, uint32_t &values, bool *unknown = nullptr);

    // Does the place change the value that is named there? See cbm_ref_hit_t.written.
    bool is_written(const Place &p, int thread = 0);

    // Calls run(from, to, thread) for parts of [0, count). Throws what a thread threw.
    void parallel(size_t count, size_t step, const std::function<void(size_t, size_t, int)> &run);
    Resolver &resolver(int thread = 0);
    // "#define bool int": the uses are not looked for.
    bool is_keyword(uint32_t name) const {
        return facts->keyword_token(name) && !facts->macro_token(name);
    }

    const RefIndex &ix;

  private:
    std::unordered_map<uint32_t, uint32_t> same; // see same_symbol()
    uint64_t parameter_key(uint32_t symbol);
    void join_types(const std::vector<uint32_t> &all, std::vector<uint32_t> &first);
    void join_values(const std::vector<uint32_t> &all, std::vector<uint32_t> &first);
    struct Asked;                                 // the targets of a question, by scope
    typedef std::pair<uint32_t, uint32_t> Member; // scope of a class and name of a field, or Super
    struct Worker {                               // of one thread at a time
        std::unique_ptr<Resolver> resolver;
        Body body;
        std::vector<uint32_t> tokens;
        std::vector<Member> members;
        struct Again {
            uint32_t file, token;
            bool unknown;
            bool operator<(const Again &o) const {
                return std::pair(file, token) < std::pair(o.file, o.token);
            }
        };
        std::vector<Again> again; // too much work, unless the other places have done a part of it
        uint32_t places = 0;      // looked at
    };
    std::unique_ptr<Shared> facts;
    std::vector<Worker> workers;
    size_t memory_before = 0; // of the process, when the question began
    std::atomic<bool> crowded{false};
    void forget(); // all facts, to give the memory back
    // To be asked before each place: is the time up, or the memory? Then the part of the answer says so.
    bool is_over(const Limits &limits, Worker &w, Answer &part);
    void look_at_file(uint32_t file, const Asked &asked, const Limits &limits, Worker &w, Answer &out);
    enum NameOf { OF_TARGET, OF_WRAPPER /* or of the class */, MADE_OF_TARGET };
    void look_at_name(uint32_t file, uint32_t token, NameOf what, const Asked &asked, const Limits &limits, Worker &w,
                      Answer &out);
    void look_at_created(uint32_t file, uint32_t token, const Asked &asked, const Limits &limits, Worker &w,
                         Answer &out);
    bool look_at_object(uint32_t file, uint32_t token, const Asked &asked, Worker &w, Answer &out);
    void look_for_token(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts);
    void look_at_token(uint32_t file, uint32_t token, bool sign, const Asked &asked, const Limits &limits, Worker &w,
                       Answer &out);
    void look_again(const std::function<void(uint32_t, const std::vector<uint32_t> &, int)> &look_at,
                    std::vector<Answer> &parts);
    void look_at_members(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts);
    void look_at_lists(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts);
    void look_at_lists_of(uint32_t file, const std::vector<uint32_t> &classes, const std::vector<uint32_t> &names,
                          uint32_t least, const Asked &asked, const Limits &limits, Worker &w, Answer &out);
    bool knows_another(uint32_t file, const std::vector<uint32_t> &classes, Resolver &r) const;
    // Does the file name one of these classes or an alias of it, or include it? Else it is unlikely that it uses one.
    bool knows(uint32_t file, const std::vector<uint32_t> &classes, const std::vector<uint32_t> &names, Resolver &r);
    void add_generated(const std::vector<Target> &targets, const Limits &limits, Answer &all) const;
    void generated_uses(uint32_t function, std::vector<Place> &out) const;
    void read_operators();

    void finish(Target &t);
    uint32_t reflected(uint32_t scope, std::string_view name) const;
    std::vector<uint32_t> classes_named(const std::string &scope);
    std::vector<Target> find_here(const std::string &scope, uint32_t name, const Filter &filter);
    std::vector<uint32_t> find_inherited(const std::string &scope, uint32_t name, const Filter &filter,
                                         std::vector<Target> &out);
    void find_friends(std::vector<uint32_t> &classes, uint32_t name, const Filter &filter, std::vector<Target> &out);
    void find_made(const std::string &scope, uint32_t name, const Filter &filter, bool whole_words,
                   std::vector<Target> &out);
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
