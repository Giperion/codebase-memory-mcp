// The targets of a question, so that it is quick to tell whether a place means one of them.
#pragma once
#include "refs/refs_engine.h"

#include <algorithm>

namespace refs {

struct Engine::Asked {
    const RefIndex &ix;
    const std::vector<Target> &targets;
    std::vector<uint32_t> names;      // to look for in the sources; the first is that of the targets
    std::vector<uint32_t> made_names; // the same, see Target
    std::vector<uint32_t> creators;   // the same: macros that call the target, see cbm_refs_creator_t
    bool functions = false, only_functions = true, destructors = false, operators = false;
    bool objects = false; // also constructors that nothing calls by name
    bool foreign = false; // some of it is third-party code
    bool macros = false;
    std::unordered_multimap<uint32_t, int> by_symbol; // several classes can share the text of a member
    std::unordered_map<uint64_t, int> by_scope;       // sort_key() -> the first target; for what has no symbol
    std::unordered_map<uint32_t, int> above;          // scope of a base class -> target
    std::unordered_map<uint32_t, int> made;           // class -> target
    std::unordered_map<uint32_t, int> generated;      // the same for StaticClass()
    std::unordered_set<uint32_t> classes;             // of the constructors that were asked for
    std::unordered_set<uint64_t> declared;            // file and token of the names of all `targets`
    Asked(const RefIndex &ix, const std::vector<Target> &targets, const Limits &limits, const Resolver &r, Engine &e)
        : ix(ix), targets(targets), names{targets[0].name} {
        bool constructs = limits.uses >> CBM_REF_CONSTRUCT & 1;
        const uint32_t destructor = ix.find_name("~" + std::string(ix.name(targets[0].name)));
        for (int i = 0; i < int(targets.size()); i++) {
            const Target &t = targets[size_t(i)];
            for (uint32_t s : t.generated ? std::vector<uint32_t>() : t.symbols) {
                add_declared(s);
                if (is_class_kind(ix.decls[s].kind) && ix.decls[s].inner != ix.decls[s].scope) {
                    for (uint32_t f : ix.symbols_in(ix.decls[s].inner, t.name)) { // constructors
                        add_declared(f);
                    }
                    for (uint32_t f : ix.symbols_in(ix.decls[s].inner, destructor)) {
                        add_declared(f);
                    }
                }
            }
            foreign |= (ix.files[ix.decls[t.symbols[0]].file].flags & CBM_FILEF_THIRD_PARTY) != 0;
            functions |= t.is_function;
            only_functions &= t.is_function && t.made_names.empty();
            destructors |= t.is_destructor;
            operators |= t.is_operator;
            if (!t.generated) {
                for (uint32_t s : t.symbols) {
                    by_symbol.emplace(s, i);
                }
            }
            if (t.is_macro) {
                macros = true;
                continue;
            }
            objects |= constructs && t.is_constructor;
            made_names.insert(made_names.end(), t.made_names.begin(), t.made_names.end());
            for (uint32_t s : t.generated ? ix.symbols_in(ix.decls[t.symbols[0]].scope, ix.decls[t.symbols[0]].name)
                                          : Range()) { // two programs can have a class of this name
                if (is_type_kind(ix.decls[s].kind) && e.same_symbol(s) == e.same_symbol(t.symbols[0])) {
                    generated.emplace(s, i);
                }
            }
            if (!t.generated && is_class_kind(ix.decls[t.symbols[0]].kind)) {
                objects |= constructs && limits.calls_only;
                for (uint32_t s : t.symbols) {
                    made.emplace(s, i);
                    made.emplace(r.real_class(s), i);
                }
            }
            if (t.is_constructor && ix.decls[t.symbols[0]].parent != NONE) {
                classes.insert(ix.decls[t.symbols[0]].parent);
            }
            by_scope.emplace(sort_key(t.scope, t.sort), i);
            for (uint32_t scope : t.above) {
                above.emplace(scope, i);
            }
        }
    }
    void add_declared(uint32_t symbol) {
        const ni_decl_t &d = ix.decls[symbol];
        bool sign = d.name_token != NONE && ix.tokens[ix.files[d.file].tokens + d.name_token] == '~'; // of a destructor
        declared.insert(uint64_t(d.file) << 32 | (d.name_token + sign));
    }
    bool takes(int args) const {
        return std::any_of(targets.begin(), targets.end(),
                           [&](const Target &t) { return t.is_function && args >= t.min_args && args <= t.max_args; });
    }
    bool belongs(const Target &t, const Use &use, Resolver &r) const {
        if (t.as_class != NONE && use.owner != NONE && r.real_class(use.owner) != use.owner &&
            ix.decls[use.owner].name != ix.decls[t.as_class].name) {
            return false; // FAnsiString::Len()
        }
        if (use.symbol != NONE && t.is_function &&
            t.is_destructor != Resolver::is_destructor(ix.name(ix.decls[use.symbol].name))) {
            return false; // it is looked for by the name of the class
        }
        return true;
    }
    // A target that has this symbol, or -1.
    int with_symbol(const Use &use, Resolver &r) const {
        auto found = by_symbol.equal_range(use.symbol);
        for (auto it = found.first; it != found.second; ++it) {
            if (belongs(targets[size_t(it->second)], use, r)) {
                return it->second;
            }
        }
        return -1;
    }
    // Which target is meant, or -1.
    int find(const Use &use, Resolver &r, cbm_ref_certainty_t &certainty) const {
        certainty = CBM_REF_EXACT;
        if (int target = use.symbol == NONE ? -1 : with_symbol(use, r); target >= 0 || use.kind == USE_MACRO) {
            return target;
        }
        if (!generated.empty()) {
            auto it = use.symbol == NONE && use.made != NONE ? generated.find(use.owner) : generated.end();
            return it == generated.end() ? -1 : it->second;
        }
        uint32_t scope = use.owner != NONE    ? ix.decls[r.real_class(use.owner)].inner
                         : use.symbol != NONE ? ix.decls[use.symbol].scope
                                              : uint32_t(NONE);
        Sort sort = use.kind == USE_TYPE                              ? SORT_TYPE
                    : use.kind == USE_NAMESPACE                       ? SORT_NAMESPACE
                    : use.kind == USE_CONSTRUCT && use.symbol != NONE ? sort_of(ix.decls[use.symbol].kind)
                                                                      : SORT_VALUE;
        auto same = by_scope.find(sort_key(scope, sort));
        if (same == by_scope.end() && use.symbol != NONE) { // found in a base class
            same = by_scope.find(sort_key(ix.decls[use.symbol].scope, sort));
        }
        if (sort == SORT_TYPE && use.symbol != NONE && same != by_scope.end() &&
            ix.decls[use.symbol].name != targets[size_t(same->second)].name) {
            same = by_scope.end(); // another class at file level: the member of a constructor's list is of that
        }
        if (same != by_scope.end()) {
            // A declaration that is not in the target: another symbol, or one that near_target() has left out.
            const Target &t = targets[size_t(same->second)];
            bool fits = use.symbol == NONE || ix.decls[use.symbol].name != t.name || (t.only_near && t.is_virtual);
            return fits && belongs(t, use, r) ? same->second : -1;
        }
        std::unordered_map<uint32_t, int>::const_iterator it;
        if (use.symbol != NONE &&
            (use.kind == USE_CONSTRUCT || Resolver::is_destructor(ix.name(ix.decls[use.symbol].name)))) {
            // asked for the class
            const ni_decl_t &d = ix.decls[use.symbol];
            it = made.find(use.owner != NONE  ? use.owner
                           : d.parent != NONE ? d.parent
                                              : r.class_of_scope(d.scope, d.file));
            return it == made.end() ? -1 : it->second;
        }
        certainty = CBM_REF_THROUGH_BASE;
        it = use.qualified ? above.end() : above.find(scope); // A::f() is no virtual call
        return it == above.end() ? -1 : it->second;
    }
};

} // namespace refs
