// What all resolvers share: facts about declarations once they are found out, and names with a special meaning.
#pragma once
#include "refs/refs_data.h"
#include "refs/refs_resolve.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace refs {

// One fact per symbol or file. The first thread that stores it wins; nothing ever changes afterwards. Types in here
// point into the memory of the resolver that stored them: it must live as long.
template <class T> class Facts {
  public:
    explicit Facts(uint32_t count) : pages(count / PAGE + 1) {}
    Facts(const Facts &) = delete;
    ~Facts() {
        for (std::atomic<Page *> &p : pages) {
            Page *page = p.load();
            for (uint32_t i = 0; page && i < PAGE; i++) {
                delete page->slots[i].load();
            }
            delete page;
        }
    }
    const T *find(uint32_t number) const { // NULL if it is not known
        const Page *page = pages[number / PAGE].load(std::memory_order_acquire);
        return page ? page->slots[number % PAGE].load(std::memory_order_acquire) : nullptr;
    }
    const T *store(uint32_t number, T value) {
        std::atomic<const T *> &slot = page_of(number).slots[number % PAGE];
        const T *mine = new T(std::move(value)), *other = nullptr;
        if (slot.compare_exchange_strong(other, mine)) {
            return mine;
        }
        delete mine;
        return other;
    }

  private:
    static constexpr uint32_t PAGE = 512;
    struct Page {
        std::atomic<const T *> slots[PAGE] = {};
    };
    std::vector<std::atomic<Page *>> pages;
    Page &page_of(uint32_t number) {
        std::atomic<Page *> &p = pages[number / PAGE];
        if (Page *known = p.load(std::memory_order_acquire)) {
            return *known;
        }
        Page *mine = new Page(), *other = nullptr;
        if (p.compare_exchange_strong(other, mine)) {
            return *mine;
        }
        delete mine;
        return *other;
    }
};

struct Shared {
    enum : uint32_t { NOT_ASKED = 0, NO_CLASS = 0xFFFFFFFEu, SEVERAL = 0xFFFFFFFDu };
    struct Transform {
        uint32_t arg;
        int pointers;
        bool likely;
    };
    typedef std::pair<uint32_t, uint32_t> Span; // tokens from, to

    const RefIndex &ix;
    // by symbol, all without template arguments
    Facts<Type> alias_types, value_types;
    Facts<Function> functions;
    Facts<std::vector<Type>> class_bases, parameters, special_arguments; // the last of specializations
    Facts<std::unordered_map<uint32_t, Made>> made_members;              // by name
    Facts<Layout> layouts;
    Facts<uint32_t> templates_made;               // of function templates, see Resolver::templates_made
    Facts<std::unordered_set<uint32_t>> imported; // names of using-declarations
    Facts<int8_t> macro_values;                   // by name
    std::mutex reach_locks[256];
    Facts<std::vector<Using>> usings;                                       // by file
    Facts<std::vector<uint32_t>> needs;                                     // by operator, see Resolver
    Facts<uint32_t> member_parameters, text_parameters, written_parameters; // by symbol, see Resolver
    // by file
    Facts<std::vector<Span>> inactive[2];            // see Resolver::macro_value
    Facts<std::vector<Span>> unclear;                // branches that may count or not; not the include guards
    Facts<std::vector<uint32_t>> includes;           // files, only those in branches that count
    Facts<Reach> reaches;                            // who knows the file, see Resolver::reach_of
    std::vector<uint32_t> includers, first_includer; // of all files: who includes them, in any branch
    std::unordered_map<uint32_t, std::vector<uint32_t>> forced; // by header: who gets it from the build
    std::vector<uint32_t> generated_includes;                   // see cbm_refs_generated_includes
    // "#include <Eigen/Dense>": the index has no file without a tail. Folders, "/Eigen/", and who includes from there.
    std::vector<std::pair<std::string, std::vector<uint32_t>>> outside;
    std::vector<std::atomic<int8_t>> strangers;     // see Resolver::is_stranger; 0 = not asked yet, 1 = yes, 2 = no
    std::vector<std::atomic<uint32_t>> scope_class; // the class that a scope belongs to

    std::unordered_map<uint32_t, Type> numbers; // size_t
    std::unordered_set<uint32_t> predefined;    // macros
    uint32_t n_standard;
    std::unordered_map<uint32_t, Transform> transforms;
    std::unordered_set<uint32_t> pointer_classes, array_classes, map_classes, text_macros, function_specifiers;
    std::unordered_set<uint32_t> fixed_classes, adders, standard_pairs;
    std::unordered_map<uint32_t, cbm_refs_made_t> makers;
    std::vector<uint32_t> specifier_macros;
    std::vector<uint32_t> delegates[2][2];                          // base classes: dynamic, several
    std::unordered_map<uint32_t, std::vector<uint32_t>> more_bases; // see cbm_refs_delegate_t.specialized
    std::unordered_map<uint32_t, int> values;                       // macros of the command line
    std::vector<Sign> signs[256];                                   // by the first token; longer texts first
    // Free functions for an operator, by the types of their parameters.
    enum : uint32_t { KEY_NOTHING = NONE - 1, KEY_BUILTIN = NONE - 2, KEY_POINTER = NONE - 3, KEY_ANY = NONE - 4 };
    struct Operators { // keys: the name of the class, or one of the above
        std::unordered_map<uint64_t, std::vector<uint32_t>> by_types;
        std::unordered_map<uint32_t, std::vector<uint32_t>> by_first;
    };
    std::unordered_map<uint32_t, Operators> operators; // by name; empty until the engine has filled it
    uint32_t pair_class = NONE, uclass = NONE, uscriptstruct = NONE, shared_ref_class = NONE;
    uint32_t object_argument = NONE; // see cbm_refs_object_argument
    std::vector<Creator> creators;
    const Creator *creator(uint32_t name) const {
        for (const Creator &c : creators) {
            if (c.name == name) {
                return &c;
            }
        }
        return nullptr;
    }
    uint32_t n_defined, n_va_args, n_va_opt, n_pair_first, n_pair_second;

    explicit Shared(const RefIndex &ix);
    bool is_generated(uint32_t include) const { // "Actor.generated.h"
        return ix.name(include).ends_with(cbm_refs_generated_tail);
    }
    bool is_foreign(uint32_t file) const {
        return (ix.file_marks[file] & FILE_THIRD_PARTY) != 0;
    }
    // The #include may mean a file of another library as well, none is nearer.
    bool is_guess(uint32_t file, const ni_link_t &link) const;
    Range included_by(uint32_t file) const {
        return {includers.data() + first_includer[file], includers.data() + first_includer[file + 1]};
    }
    // The first token of a call of the operator, 0 if the name is no operator that is called with a sign.
    uint16_t sign_token(uint32_t name) const;
    // The token of a name that the scanner takes for a keyword, else 0.
    uint16_t keyword_token(uint32_t name) const;
    // The same if it is a macro and no word of the language: "FORCEINLINE", not "nullptr", whoever defines that.
    uint16_t macro_token(uint32_t name) const;
    bool is_macro(uint32_t name) const {
        return name != NONE && (ix.kinds_of(name) >> CBM_SYM_MACRO & 1);
    }

  private:
    std::vector<uint32_t> classes(const char *names) const; // at file level, with a body
    uint32_t real_class(const char *name) const;            // not a copy for a code generator
    void read_delegates();
    void read_includers();
    void read_forced();
    void read_libraries();
    std::vector<std::pair<uint64_t, uint32_t>> library_files; // hash of the name without folders, file; sorted
};

} // namespace refs
