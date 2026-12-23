// Base classes, and which functions override which.
#include "refs/refs_shared.h"

#include <algorithm>

namespace refs {

// Appends the base classes of above[i] that are not in the list yet. `file`: who asks; it may know the definition of a
// class that is only declared where the base is written.
void Resolver::add_bases(std::vector<Type> &above, size_t i, uint32_t file) {
    enum { MOST = 400 };
    Type t = above[i];
    uint32_t cls = real_class(t.symbol);
    if (ix.decls[cls].flags & CBM_SYMF_FORWARD) {
        uint32_t better = choose(group(ix.decls[cls].scope, ix.decls[cls].name), WANT_TYPE, file);
        cls = better == NONE ? cls : better;
    }
    const std::vector<Type> *list = &bases(cls);
    std::vector<Type> special;
    if ((t.arg_count || t.outer) && !list->empty()) { // "class A : public TBase": depends on the arguments
        depth++;
        special = read_bases_in(cls, context_of(cls, &t));
        depth--;
        list = &special;
    }
    for (const Type &b : *list) {
        if (b.kind == T_CLASS && !b.pointers &&
            std::none_of(above.begin(), above.end(), [&](const Type &x) { return x.symbol == b.symbol; })) {
            if (above.size() == MOST) {
                hit_limit();
                return;
            }
            above.push_back(b);
        }
    }
}

uint32_t Resolver::class_behind(uint32_t alias) {
    Type t;
    if (ix.decls[alias].kind == CBM_SYM_DELEGATE) {
        const std::vector<Type> &b = bases(alias);
        t = b.empty() ? t : b[0];
    } else {
        t = alias_target(alias, nullptr, nullptr, 0);
    }
    if (!is_object(t)) {
        return NONE;
    }
    uint32_t cls = known_here(t, ix.decls[alias].file).symbol;
    return is_class_kind(ix.decls[cls].kind) ? cls : uint32_t(NONE);
}

uint32_t Resolver::member_of(uint32_t cls, uint32_t name, uint32_t *owner) {
    Type t;
    t.kind = T_CLASS;
    t.symbol = cls;
    Found f;
    if (!find_member(t, name, WANT_ANY, ix.decls[cls].file, f) || f.made) {
        return NONE;
    }
    *owner = f.owner.symbol;
    return *f.group.begin();
}

bool Resolver::has_parameters(uint32_t function, const std::vector<std::string> &names) {
    begin();
    Function f = this->function(function);
    std::vector<uint32_t> known;
    std::vector<Type> own;
    if (!is_function_kind(ix.decls[function].kind) || !f.known) {
        return false;
    }
    for (const Type &t : parameters(function, Type(), own)) {
        known.push_back(t.kind == T_CLASS ? ix.decls[t.symbol].name : NONE);
    }
    View v = file_view(ix.decls[function].file); // FVector is an alias
    for (uint32_t i = f.open + 1; i < f.close; i++) {
        known.push_back(v.name(i));
    }
    return std::all_of(names.begin(), names.end(), [&](const std::string &wanted) {
        std::vector<uint16_t> word = tokens_of(wanted); // "int" is no name
        if (word.size() == 1 && word[0] < CBM_FIRST_NAME) {
            return std::find(v.t + f.open, v.t + f.close, word[0]) != v.t + f.close;
        }
        uint32_t name = ix.find_name(wanted);
        return name != NONE && std::find(known.begin(), known.end(), name) != known.end();
    });
}

static std::vector<Type> list_with(uint32_t cls) {
    std::vector<Type> above(1);
    above[0].kind = T_CLASS;
    above[0].symbol = cls;
    return above;
}

bool Resolver::derives_from(uint32_t cls, uint32_t base) {
    std::vector<Type> above = list_with(cls);
    for (size_t i = 0; i < above.size(); i++) {
        if (same_class(above[i].symbol, base)) {
            return true;
        }
        add_bases(above, i, ix.decls[cls].file);
    }
    return false;
}

bool Resolver::has_unknown_base(uint32_t cls) {
    std::vector<Type> above = list_with(cls);
    for (size_t i = 0; i < above.size(); i++) {
        for (const Type &b : bases(real_class(above[i].symbol))) {
            if (b.kind == T_NAMED || b.kind == T_UNKNOWN) {
                return true;
            }
        }
        add_bases(above, i, ix.decls[cls].file);
    }
    return false;
}

// False only if they differ for sure.
bool Resolver::can_be_same(const Type &a, const Type &b) {
    auto vague = [](const Type &t) {
        return t.kind == T_UNKNOWN || t.kind == T_PARAM || t.kind == T_AUTO || t.kind == T_NAMED || t.kind == T_LOCAL;
    };
    if (vague(a) || vague(b)) {
        return true;
    }
    if (a.pointers != b.pointers || a.kind != b.kind || a.ref != b.ref ||
        (a.constant != b.constant && (a.pointers || a.ref))) {
        return false;
    }
    if (a.kind == T_BUILTIN) {
        return a.symbol == b.symbol && a.name == b.name;
    }
    if (a.kind != T_CLASS) {
        return true;
    }
    if (!same_class(a.symbol, b.symbol)) {
        return false;
    }
    for (int i = 0; i < a.arg_count && i < b.arg_count; i++) {
        if (!can_be_same(a.args[i], b.args[i])) {
            return false;
        }
    }
    return true;
}

bool Resolver::fits_override(uint32_t symbol, uint32_t base) {
    const ni_decl_t &s = ix.decls[symbol], &b = ix.decls[base];
    if ((s.flags | b.flags) & (CBM_SYMF_STATIC | CBM_SYMF_TEMPLATE)) {
        return false;
    }
    if (is_destructor(ix.name(s.name))) {
        return is_destructor(ix.name(b.name));
    }
    Function f = function(symbol), g = function(base);
    if (!f.known || !g.known) {
        return true;
    }
    bool constant = file_view(s.file).at(f.close + 1) == K_CONST;
    if (f.max_args != g.max_args || constant != (file_view(b.file).at(g.close + 1) == K_CONST)) {
        return false;
    }
    std::vector<Type> own, other;
    const std::vector<Type> &p = parameters(symbol, Type(), own), &q = parameters(base, Type(), other);
    for (size_t i = 0; i < p.size() && i < q.size(); i++) {
        if (!can_be_same(p[i], q[i])) {
            return false;
        }
    }
    return true;
}

void Resolver::overridden(uint32_t symbol, uint32_t owner, Overridden &out) {
    std::vector<Type> above = list_with(owner);
    uint32_t name = ix.decls[symbol].name;
    bool destructor = is_destructor(ix.name(name));
    Overridden fitting; // but maybe not virtual
    add_bases(above, 0, ix.decls[owner].file);
    for (size_t i = 1; i < above.size(); i++) {
        const ni_decl_t &cls = ix.decls[real_class(above[i].symbol)];
        name = destructor ? ix.find_name("~" + std::string(ix.name(cls.name))) : name;
        for (uint32_t s : group(cls.inner, name)) {
            if (is_function_kind(ix.decls[s].kind) && !(ix.decls[s].marks & CBM_PLACE_QUALIFIED) &&
                fits_override(symbol, s)) {
                fitting.push_back({above[i].symbol, s});
            }
        }
        add_bases(above, i, ix.decls[owner].file);
    }
    // The first ones that declare it need the word "virtual"; those below may leave it out.
    size_t last = fitting.size();
    while (last && !(ix.decls[fitting[last - 1].second].flags & CBM_SYMF_VIRTUAL)) {
        last--;
    }
    out.insert(out.end(), fitting.begin(), fitting.begin() + ptrdiff_t(last));
}

bool Resolver::is_virtual(uint32_t symbol, uint32_t owner) {
    if (owner == NONE || !is_function_kind(ix.decls[symbol].kind) || (ix.decls[symbol].flags & CBM_SYMF_STATIC)) {
        return false;
    }
    if (ix.decls[symbol].flags & CBM_SYMF_VIRTUAL) {
        return true;
    }
    Overridden above;
    overridden(symbol, owner, above);
    return !above.empty();
}

} // namespace refs
