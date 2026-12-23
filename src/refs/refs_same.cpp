// Which declarations of one name and scope are the same symbol. In a large tree several programs and libraries have an
// int32 or an FString of their own: who asks for one of them does not want the places of the others.
#include "refs/refs_engine.h"

#include <algorithm>

namespace refs {

namespace {
// Sets of numbers that grow together.
struct Sets {
    std::vector<uint32_t> above;
    explicit Sets(size_t count) : above(count) {
        for (size_t i = 0; i < count; i++) {
            above[i] = uint32_t(i);
        }
    }
    uint32_t first(uint32_t i) {
        while (above[i] != i) {
            i = above[i] = above[above[i]];
        }
        return i;
    }
    void join(uint32_t a, uint32_t b) {
        a = first(a);
        b = first(b);
        above[std::max(a, b)] = std::min(a, b);
    }
};
} // namespace

// Equal for a declaration and its definition: the types of the parameters without names, default values and scopes.
uint64_t Engine::parameter_key(uint32_t symbol) {
    enum : uint64_t { FACTOR = 0x9E3779B97F4A7C15ull };
    Function f = resolver().function(symbol);
    const ni_file_t &file = ix.files[ix.decls[symbol].file];
    const uint16_t *t = ix.tokens + file.tokens;
    const uint32_t *names = ix.local_names + file.names;
    uint64_t key = 1;
    if (!f.known || (f.close == f.open + 2 && t[f.open + 1] == K_VOID)) {
        return key;
    }
    bool type = false, value = false; // seen in this parameter
    int depth = 0;
    for (uint32_t i = f.open + 1; i < f.close; i++) {
        uint16_t token = t[i], next = t[i + 1];
        depth += token == '(' || token == '<' || token == '[' || token == '{';
        depth -= token == ')' || token == '>' || token == ']' || token == '}';
        if (token == ',' && depth <= 0) {
            type = value = false;
        } else if (token == '=' && depth <= 0) {
            value = true;
        }
        bool ends = i + 1 == f.close || next == ',' || next == '=' || next == '[';
        bool is_name = token >= CBM_FIRST_NAME, own_name = is_name && type && depth <= 0 && ends;
        if (value || own_name || token == K_CLASS || token == K_STRUCT || token == K_ENUM || token == K_TYPENAME ||
            token == TK_SCOPE || next == TK_SCOPE) {
            continue;
        }
        type |= is_name || (token >= K_VOID && token <= K_DECLTYPE);
        key = (key ^ (is_name ? uint64_t(names[token - CBM_FIRST_NAME]) << 16 : token)) * FACTOR;
        key ^= key >> 29;
    }
    return key;
}

// A type: each definition is one of its own, unless the same file has it twice. What only mentions the type belongs to
// the definition that its file means.
void Engine::join_types(const std::vector<uint32_t> &all, std::vector<uint32_t> &first) {
    enum { MANY = 200 };
    Resolver &r = resolver();
    Sets sets(all.size());
    std::vector<uint32_t> definitions, others;
    for (uint32_t i = 0; i < all.size(); i++) {
        const ni_decl_t &d = ix.decls[all[i]];
        bool other = (d.flags & CBM_SYMF_FORWARD) || r.is_self_alias(all[i]) ||
                     (is_class_kind(d.kind) && r.is_specialization(all[i]));
        (other ? others : definitions).push_back(i);
    }
    std::unordered_map<uint32_t, uint32_t> by_file, by_class;
    for (uint32_t i : definitions) {
        const ni_decl_t &d = ix.decls[all[i]];
        sets.join(by_file.emplace(d.file, i).first->second, i);
        uint32_t behind = NONE; // "using FVector = TVector<double>;" can be repeated
        if (d.kind == CBM_SYM_ALIAS && definitions.size() > 1 && definitions.size() < MANY) {
            r.try_hard([&] { behind = r.class_behind(all[i]); });
        }
        if (behind != NONE) {
            sets.join(by_class.emplace(behind, i).first->second, i);
        }
    }
    bool one = std::all_of(definitions.begin(), definitions.end(),
                           [&](uint32_t i) { return sets.first(i) == sets.first(definitions[0]); });
    std::vector<uint32_t> meant(others.size(), definitions.empty() ? others[0] : definitions[0]);
    if (!one) {
        enum { STEP = 4 };
        Range group = ix.symbols_in(ix.decls[all[0]].scope, ix.decls[all[0]].name);
        parallel(others.size(), STEP, [&](size_t from, size_t to, int thread) {
            for (size_t i = from; i < to; i++) {
                uint32_t file = ix.decls[all[others[i]]].file;
                uint32_t s = resolver(thread).meant_type(group, file);
                auto it = std::find_if(definitions.begin(), definitions.end(), [&](uint32_t d) { return all[d] == s; });
                if (it != definitions.end()) {
                    meant[i] = *it;
                    continue;
                }
                int nearest = -1; // none is visible
                for (uint32_t d : definitions) {
                    int common = common_folders(ix.path(ix.decls[all[d]].file), ix.path(file));
                    meant[i] = common > nearest ? d : meant[i];
                    nearest = std::max(nearest, common);
                }
            }
        });
    }
    for (size_t i = 0; i < others.size(); i++) {
        sets.join(others[i], meant[i]);
    }
    for (uint32_t i = 0; i < all.size(); i++) {
        first[i] = sets.first(i);
    }
}

// Functions and variables of a namespace: overloads in one file are one thing, and so are declaration and definition,
// if one file includes the other. Others of this name belong to other parts of the program, or to another one.
void Engine::join_values(const std::vector<uint32_t> &all, std::vector<uint32_t> &first) {
    enum { MANY = 20000 };
    Resolver &r = resolver();
    Sets sets(all.size());
    std::unordered_map<uint32_t, uint32_t> by_file;
    std::unordered_map<uint64_t, std::vector<uint32_t>> by_key;
    for (uint32_t i = 0; i < all.size(); i++) {
        const ni_decl_t &d = ix.decls[all[i]];
        sets.join(by_file.emplace(d.file, i).first->second, i);
        by_key[is_function_kind(d.kind) ? parameter_key(all[i]) : 0].push_back(i);
    }
    auto is_header = [&](uint32_t i) { return (ix.file_marks[ix.decls[all[i]].file] & FILE_HEADER) != 0; };
    auto is_definition = [&](uint32_t i) { return (ix.decls[all[i]].flags & CBM_SYMF_DEFINITION) != 0; };
    for (auto &[key, same] : by_key) {
        std::vector<uint32_t> headers, definitions;
        for (uint32_t i : same) {
            if (is_header(i)) {
                headers.push_back(i);
            }
            if (is_definition(i) && !(ix.decls[all[i]].flags & CBM_SYMF_STATIC)) {
                definitions.push_back(i);
            }
        }
        if (headers.size() * same.size() < MANY) {
            for (uint32_t i : same) {
                for (uint32_t h : headers) {
                    if (sets.first(i) != sets.first(h) && r.sees(ix.decls[all[i]].file, ix.decls[all[h]].file)) {
                        sets.join(i, h);
                    }
                }
            }
        }
        std::unordered_set<uint32_t> defined;
        for (uint32_t i : definitions) {
            defined.insert(sets.first(i));
        }
        for (uint32_t i : same) { // "void Load();" in a source, without the header
            if (is_definition(i) || definitions.empty() || defined.count(sets.first(i))) {
                continue;
            }
            uint32_t best = definitions[0];
            int nearest = -1;
            for (uint32_t d : definitions) {
                int common = common_folders(ix.path(ix.decls[all[d]].file), ix.path(ix.decls[all[i]].file));
                best = common > nearest ? d : best;
                nearest = std::max(nearest, common);
            }
            sets.join(i, best);
            defined.insert(sets.first(i));
        }
    }
    for (uint32_t i = 0; i < all.size(); i++) {
        first[i] = sets.first(i);
    }
}

// The first one of the declarations that are the same symbol as this one.
uint32_t Engine::same_symbol(uint32_t symbol) {
    const ni_decl_t &d = ix.decls[symbol];
    auto known = same.find(symbol);
    if (known != same.end()) {
        return known->second;
    }
    Resolver &r = resolver();
    Sort sort = sort_of(d.kind);
    std::vector<uint32_t> all;
    for (uint32_t s : ix.symbols_in(d.scope, d.name)) {
        if (sort_of(ix.decls[s].kind) == sort && !(ix.decls[s].flags & CBM_SYMF_MIRROR)) {
            all.push_back(s);
        }
    }
    if (std::find(all.begin(), all.end(), symbol) == all.end()) {
        return symbol;
    }
    std::vector<uint32_t> first(all.size(), 0);
    uint32_t cls = sort == SORT_MACRO ? uint32_t(NONE) : r.class_of_scope(d.scope, d.file);
    if (all.size() > 1 && cls != NONE) { // members: as their classes are
        std::unordered_map<uint32_t, uint32_t> by_class;
        for (uint32_t i = 0; i < all.size(); i++) {
            const ni_decl_t &m = ix.decls[all[i]];
            uint32_t own =
                m.parent != NONE && ix.is_class(ix.decls[m.parent]) ? m.parent : r.class_of_scope(m.scope, m.file);
            first[i] = by_class.emplace(own == NONE ? uint32_t(NONE) : same_symbol(own), i).first->second;
        }
    } else if (all.size() > 1 && sort == SORT_MACRO) {
        std::unordered_map<uint32_t, uint32_t> by_file;
        for (uint32_t i = 0; i < all.size(); i++) {
            first[i] = by_file.emplace(ix.decls[all[i]].file, i).first->second;
        }
    } else if (all.size() > 1 && sort == SORT_TYPE) {
        join_types(all, first);
    } else if (all.size() > 1 && sort == SORT_VALUE) {
        join_values(all, first);
    }
    for (size_t i = 0; i < all.size(); i++) {
        same[all[i]] = all[first[i]];
    }
    return same[symbol];
}

} // namespace refs
