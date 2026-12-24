// Which function of a name a call means: number and types of the arguments, "using Base::f", functions found by their
// arguments.
#include "refs/refs_shared.h"

#include <algorithm>

namespace refs {

uint32_t Resolver::next_argument(const View &v, uint32_t i, uint32_t end) const {
    for (; i < end && v.t[i] != ','; i++) {
        uint16_t t = v.t[i];
        if (t == '(' || t == '[' || t == '{') {
            i = skip_group(v, i);
        } else if (t == '<' && i && v.t[i - 1] >= CBM_FIRST_NAME) {
            uint32_t behind = skip_angles(v, i);
            uint16_t next = v.at(behind);
            bool arguments = behind && behind <= end + 1 &&
                             (next == '(' || next == TK_SCOPE || next == '{' || next == ')' || next == ',' ||
                              next == '*' || next == '&' || next == TK_AND || next >= CBM_FIRST_NAME);
            i = arguments ? behind - 1 : i;
        }
    }
    return i + 1;
}

uint32_t Resolver::argument_at(const View &v, uint32_t open, int index) const {
    uint32_t i = open + 1;
    for (uint32_t close = skip_group(v, open); index > 0 && i < close; index--) {
        i = next_argument(v, i, close);
    }
    return i;
}

std::vector<Type> Resolver::argument_types(const View &v, uint32_t open, const Context &c) {
    std::vector<Type> out;
    uint32_t close = skip_group(v, open);
    for (uint32_t i = open + 1; i < close && out.size() < 12;) {
        uint32_t behind = next_argument(v, i, close), ignored;
        out.push_back(expression(v, i, behind - 1, c, ignored));
        i = behind;
    }
    return out;
}

bool Resolver::imports(uint32_t cls, uint32_t name) {
    const auto *known = shared.imported.find(cls);
    if (!known) {
        std::unordered_set<uint32_t> found;
        const ni_decl_t &c = ix.decls[cls];
        View v = file_view(c.file);
        for (uint32_t i = c.body_token == NONE ? c.end_token : c.body_token + 1; i < c.end_token && i < v.count; i++) {
            if (v.t[i] == '{') {
                i = skip_group(v, i);
            } else if (v.t[i] == K_USING && v.at(i + 1) != K_NAMESPACE) {
                Path p;
                if (parse_path(v, i + 1 + (v.at(i + 1) == K_TYPENAME), false, p) && v.at(p.next) == ';') {
                    found.insert(v.name(p.parts[p.count - 1].at));
                }
            }
        }
        known = shared.imported.store(cls, std::move(found));
    }
    return known->count(name) != 0;
}

void Resolver::add_candidates(const Found &f, int args, uint32_t file, std::vector<Candidate> &out) {
    bool inside = false;
    for (uint32_t s : f.group) {
        inside |= is_function_kind(ix.decls[s].kind) && !(ix.decls[s].marks & CBM_PLACE_QUALIFIED);
    }
    size_t before = out.size(), unknown = 0;
    bool of_class = f.owner.kind == T_CLASS; // whoever knows the class knows all of it
    for (uint32_t s : f.group) {
        const ni_decl_t &sym = ix.decls[s];
        if (!is_function_kind(sym.kind) || (inside && (sym.marks & CBM_PLACE_QUALIFIED)) ||
            !wanted(s, WANT_FUNCTION, file)) {
            continue;
        }
        if (!of_class && !knows(file, sym.file)) {
            unknown++;
            continue;
        }
        Function fn = function(s);
        bool fits = args < 0 || !fn.known || (args >= fn.min_args && args <= fn.max_args);
        out.push_back({s, f.owner, fits, 0});
    }
    for (uint32_t s : unknown &&out.size() == before ? f.group : Range()) {
        const ni_decl_t &sym = ix.decls[s];
        if (is_function_kind(sym.kind) && wanted(s, WANT_FUNCTION, file) && (f.unseen || is_around(file, sym.file))) {
            Function fn = function(s);
            bool fits = args < 0 || !fn.known || (args >= fn.min_args && args <= fn.max_args);
            out.push_back({s, f.owner, fits, 0});
        }
    }
}

// Base classes of the owner, or the namespaces around and those of the arguments.
void Resolver::add_from_elsewhere(const Found &f, uint32_t name, int args, const std::vector<Type> &types,
                                  const Context &c, std::vector<Candidate> &out) {
    if (f.owner.kind == T_CLASS) {
        Type cls = f.owner;
        for (int i = 0; i < 12 && cls.kind == T_CLASS; i++) {
            Found next;
            for (const Type &b : bases(real_class(cls.symbol))) {
                if (b.kind == T_CLASS && find_member(b, name, WANT_FUNCTION, c.file, next)) {
                    break;
                }
            }
            if (!next) {
                return;
            }
            add_candidates(next, args, c.file, out);
            cls = next.owner;
        }
        return;
    }
    std::vector<uint32_t> seen = {f.scope};
    auto look = [&](uint32_t scope) {
        if (scope == NONE || std::find(seen.begin(), seen.end(), scope) != seen.end()) {
            return;
        }
        seen.push_back(scope);
        Found g;
        g.group = group(scope, name);
        g.scope = scope;
        if (!g.group.empty() && class_of_scope(scope, c.file) == NONE) {
            add_candidates(g, args, c.file, out);
        }
    };
    for (uint32_t scope = f.scope == NONE ? 0 : f.scope; scope; scope = ix.scopes[scope].parent) {
        look(ix.scopes[scope].parent);
    }
    for (const Type &t : types) {
        if (t.kind == T_CLASS) {
            uint32_t scope = ix.decls[t.symbol].scope;
            while (scope && class_of_scope(scope, c.file) != NONE) {
                scope = ix.scopes[scope].parent;
            }
            look(scope);
        }
    }
}

// "const X &" or "X &&", for something with a name or for a temporary.
int Resolver::judge_reference(const Type &p, const Type &a) {
    bool named = a.ref == LVALUE_REF;
    if (a.kind == T_UNKNOWN || a.kind == T_NAMED || a.kind == T_PARAM) {
        return named && p.ref == RVALUE_REF && p.kind != T_PARAM ? -2 : 0;
    }
    if (p.pointers || a.pointers) {
        if (p.pointers == a.pointers && a.constant && !p.constant && p.kind != T_PARAM && p.kind != T_AUTO) {
            return MISFIT; // const X * for X *
        }
        int exact = p.pointers == a.pointers && p.constant == a.constant;
        if (p.ref == RVALUE_REF) {
            return named && p.kind != T_PARAM ? int(MISFIT) : exact + 2;
        }
        return exact + (p.ref == NO_REF);
    }
    if (p.ref == RVALUE_REF) {
        return p.kind == T_PARAM ? 2 : named ? int(MISFIT) : 3; // T &&: takes both
    }
    if (p.ref == LVALUE_REF && !p.constant) {
        return !named || (a.constant && p.kind != T_PARAM) ? int(MISFIT) : 3;
    }
    return 1 + (p.ref == LVALUE_REF && a.constant);
}

int Resolver::judge_object(uint32_t method, const Type &object) const {
    const ni_decl_t &s = ix.decls[method];
    const Function *f = shared.functions.find(method); // known since the arguments were counted
    if (!f || !f->known || (s.flags & CBM_SYMF_STATIC)) {
        return 1;
    }
    View v = file_view(s.file);
    uint32_t i = f->close + 1;
    bool constant = v.at(i) == K_CONST;
    i += constant;
    if (v.at(i) == TK_AND && object.ref == LVALUE_REF) {
        return MISFIT; // f() &&
    }
    return constant ? 1 : object.constant ? int(MISFIT) : 3;
}

// Negative = it needs a conversion or does not fit at all. -6 .. 6; same_class() and bases come later.
int Resolver::judge_type_only(const Type &p, const Type &a) {
    if (p.kind == T_CLASS && (a.kind == T_UNKNOWN || a.kind == T_NAMED)) {
        return -1; // a plain or a template parameter is more likely
    }
    if (p.kind == T_NAMED && a.kind == T_NAMED && p.name == a.name) {
        return 6;
    }
    bool null = a.kind == T_BUILTIN && a.symbol == K_NULLPTR;
    if (p.kind == T_BUILTIN && p.symbol == K_NULLPTR) {
        return null ? 6 : a.kind == T_UNKNOWN || a.kind == T_NAMED || a.kind == T_PARAM ? -1 : -6;
    }
    if (p.kind == T_NAMED && p.pointers && (a.kind == T_CLASS || a.kind == T_BUILTIN) && !null) {
        return a.pointers != p.pointers ? (a.zero ? 1 : -4) : a.kind == T_BUILTIN ? 6 : 2;
    }
    if (p.kind == T_UNKNOWN || p.kind == T_NAMED || a.kind == T_UNKNOWN || a.kind == T_NAMED || a.kind == T_PARAM) {
        return 0;
    }
    if (p.kind == T_PARAM || p.kind == T_AUTO) {
        return p.pointers > a.pointers || (null && p.pointers) ? -6 : 5;
    }
    if (a.kind == T_LAMBDA || a.kind == T_FUNCTION) {
        return p.kind == T_BUILTIN ? -4 : 0;
    }
    if (null) {
        return p.pointers ? 3 : p.kind == T_BUILTIN ? -6 : -1;
    }
    if (p.kind == T_BUILTIN && a.kind == T_BUILTIN) {
        if (p.pointers != a.pointers) {
            return a.zero ? 1 : p.symbol == K_BOOL && !p.pointers ? -2 : -6;
        }
        if (p.symbol == a.symbol && p.name == a.name) {
            return a.vague ? 5 : 6;
        }
        if (p.pointers) {
            return p.symbol == K_VOID ? 1 : p.symbol == a.symbol ? -2 : -3;
        }
        auto is_real = [](const Type &t) { return t.symbol == K_FLOAT || t.symbol == K_DOUBLE; };
        return is_real(p) && is_real(a) ? 3 + a.vague : is_real(p) != is_real(a) ? 1 : p.symbol == a.symbol ? 3 : 2;
    }
    if (p.kind == T_CLASS && a.kind == T_BUILTIN) {
        return !p.pointers ? -2 : a.zero ? 1 : -6;
    }
    if (p.kind == T_BUILTIN && a.kind == T_CLASS) {
        return p.pointers != a.pointers ? -5 : p.symbol == K_VOID && p.pointers ? 1 : -3;
    }
    return 0;
}

int Resolver::judge(const Type &p, const Type &a) {
    int fit = judge_type_only(p, a);
    if (p.kind == T_CLASS && a.kind == T_CLASS) {
        if (p.pointers != a.pointers) {
            fit = !p.pointers ? -2 : !a.pointers ? -3 : -6; // by a constructor or by "operator T *"
        } else if (same_class(p.symbol, a.symbol)) {
            bool other = p.arg_count && a.arg_count && p.args[0].kind == T_CLASS && a.args[0].kind == T_CLASS &&
                         p.args[0].symbol != a.args[0].symbol;
            fit = other ? -1 : 6;
        } else {
            fit = derives_from(a.symbol, p.symbol) ? 4 : p.pointers ? -6 : -2;
        }
    }
    if (is_object(a) && ix.decls[a.symbol].kind == CBM_SYM_ENUM && fit < 0) {
        bool plain = ix.decls[a.symbol].marks & CBM_PLACE_OPEN; // it counts as a number
        fit = plain && p.kind == T_BUILTIN && !p.pointers ? 3 : is_object(p) ? -3 : -6;
    }
    if (fit == -2 && is_object(p) && !too_deep(MOST_DEPTH)) {
        fit = converts(a, p) ? -1 : -2;
    }
    enum { EXACT = 6, TEMPLATE = 5 };
    bool converted = fit < 0 || (fit < EXACT && (a.pointers || a.kind == T_BUILTIN) && p.kind != T_PARAM && !a.vague);
    int reference;
    if (converted && a.kind != T_UNKNOWN && a.kind != T_NAMED && a.kind != T_PARAM) { // into a temporary
        Type result = a;
        result.ref = NO_REF;
        reference = fit >= 0 ? judge_reference(p, result) : p.ref == RVALUE_REF;
    } else {
        reference = fit >= 0 ? judge_reference(p, a) : 0;
    }
    if (fit < 0 && p.ref == LVALUE_REF && !p.constant && !p.pointers && a.kind != T_UNKNOWN && a.kind != T_NAMED &&
        a.kind != T_PARAM) {
        reference = MISFIT;
    }
    return reference == MISFIT ? -6 * FIT : fit * FIT + reference;
}

bool Resolver::converts(const Type &from, const Type &to) {
    enum { FEW = 60 };
    uint32_t cls = real_class(to.symbol);
    Range all = group(ix.decls[cls].inner, ix.decls[cls].name);
    if (all.size() > FEW) {
        return false;
    }
    Type owner = to;
    owner.ref = NO_REF;
    for (uint32_t s : all) {
        const ni_decl_t &d = ix.decls[s];
        if (!is_function_kind(d.kind) || (d.marks & CBM_PLACE_QUALIFIED)) {
            continue;
        }
        Function f = function(s);
        if (!f.known || f.min_args > 1 || !f.max_args ||
            (d.name_token && file_view(d.file).at(d.name_token - 1) == K_EXPLICIT)) {
            continue;
        }
        std::vector<Type> own;
        const std::vector<Type> &wanted = parameters(s, owner, own);
        if (wanted.empty() || wanted[0].kind == T_PARAM) {
            continue;
        }
        bool same = is_object(wanted[0]) && from.kind == T_CLASS && !from.pointers
                        ? same_class(wanted[0].symbol, from.symbol)
                    : wanted[0].kind == T_CLASS && from.kind == T_CLASS && wanted[0].pointers == from.pointers
                        ? same_class(wanted[0].symbol, from.symbol)
                        : wanted[0].kind == T_BUILTIN && judge_type_only(wanted[0], from) > 0;
        if (same) {
            return true;
        }
    }
    return false;
}

bool Resolver::same_class(uint32_t a, uint32_t b) const { // also a definition and its forward declaration
    if (a == b || (ix.decls[a].scope == ix.decls[b].scope && ix.decls[a].name == ix.decls[b].name)) {
        return true;
    }
    uint32_t text = real_class(a); // FString and FAnsiString share theirs, but are two classes
    return text == real_class(b) && (text == a || text == b);
}

// Of a function whose parentheses are known. `own`: memory for them, if they depend on the owner.
const std::vector<Type> &Resolver::parameters(uint32_t symbol, const Type &owner, std::vector<Type> &own) {
    bool plain = !owner.arg_count && !owner.outer;
    if (const std::vector<Type> *known = plain ? shared.parameters.find(symbol) : nullptr) {
        return *known;
    }
    bool fact = plain && begin_fact(FACT_PARAMETERS, symbol);
    Function f = function(symbol);
    View v = file_view(ix.decls[symbol].file);
    Context c = context_of(symbol, owner.kind == T_CLASS ? &owner : nullptr);
    for (uint32_t i = f.open + 1; i < f.close && v.at(i) != TK_ELLIPSIS; i = next_argument(v, i, f.close)) {
        uint32_t next;
        Type t = parse_type(v, i, f.close, c, next);
        uint32_t inner = v.at(next) == '(' ? skip_group(v, next) + 1 : 0;
        if (inner && v.at(inner) == '[') { // const double (&Name)[3]
            t.dimensions = dimensions(v, inner);
            t.pointers = uint8_t(t.pointers + t.dimensions + (v.at(next + 1) == '*'));
        } else if (v.at(next) == '(') { // void (*Name)(int)
            Type pointer;
            pointer.kind = T_FUNCTION;
            pointer.args = keep(t);
            t = pointer;
        } else if (v.is_name(next)) {
            t.dimensions = dimensions(v, next + 1);
            t.pointers = uint8_t(t.pointers + t.dimensions);
        }
        own.push_back(t);
    }
    if (fact && end_fact()) {
        return *shared.parameters.store(symbol, lasting(std::move(own)));
    }
    return own;
}

int Resolver::judge(const Candidate &candidate, const std::vector<Type> &types) {
    if (!function(candidate.symbol).known) {
        return 0;
    }
    std::vector<Type> own;
    const std::vector<Type> &known = parameters(candidate.symbol, candidate.owner, own);
    int object = candidate.owner.kind == T_CLASS ? judge_object(candidate.symbol, candidate.owner) : 0;
    return object + judge_arguments(candidate.symbol, known, types.data(), types.size());
}

// The sum for all arguments; one that is no use at all counts so much that nothing makes up for it.
int Resolver::judge_arguments(uint32_t function, const std::vector<Type> &parameters, const Type *args, size_t count) {
    int score = (this->function(function).pack ? -FIT : 0) - ((ix.decls[function].flags & CBM_SYMF_TEMPLATE) != 0);
    for (size_t i = 0; i < count && i < parameters.size(); i++) {
        const Type &p = parameters[i];
        int fit = judge(p, args[i]);
        if (p.kind == T_PARAM && p.ref != RVALUE_REF) { // f(T, T): both have to be of one type
            for (size_t k = 0; k < i; k++) {
                const Type &q = parameters[k];
                auto counts = [](const Type &t) { return !t.vague && t.kind != T_FUNCTION && t.kind != T_LAMBDA; };
                if (q.kind == T_PARAM && q.name == p.name && q.pointers == p.pointers && counts(args[k]) &&
                    counts(args[i]) && !same_value(args[k], args[i])) {
                    fit = -6 * FIT;
                }
            }
        }
        score += fit <= MISFIT ? fit + HOPELESS : fit;
    }
    return score;
}

bool Resolver::same_value(Type a, Type b) {
    a.ref = b.ref = NO_REF;
    a.constant = b.constant;
    return can_be_same(a, b);
}

Resolver::Candidate Resolver::choose_overload(const Found &f, const View &v, uint32_t open, const Context &c,
                                              uint16_t *fitting, bool any, uint32_t skipped) {
    std::vector<Candidate> list;
    int args = -1;
    if (open != NONE) {
        args = std::max(int(count_arguments(v, open)) - int(skipped), 0);
        for (uint32_t k = open, close = skip_group(v, open); k < close; k++) {
            args = v.t[k] == TK_ELLIPSIS ? -1 : args; // f(Args...)
        }
    }
    add_candidates(f, args, c.file, list);
    if (fitting) {
        *fitting = uint16_t(std::count_if(list.begin(), list.end(), [](const Candidate &x) { return x.fits; }));
    }
    if (list.empty()) {
        return {NONE, f.owner, false, 0};
    }
    uint32_t name = ix.decls[list[0].symbol].name;
    bool templates = open != NONE && open && v.t[open - 1] == '>'; // f<X>(...)
    bool active = false;
    for (Candidate &x : list) {
        x.fits &= !templates || (ix.decls[x.symbol].flags & CBM_SYMF_TEMPLATE);
        active |= x.fits && !is_inactive(ix.decls[x.symbol].file, ix.decls[x.symbol].name_token);
    }
    for (Candidate &x : list) {
        x.fits &= !active || !is_inactive(ix.decls[x.symbol].file, ix.decls[x.symbol].name_token);
    }
    size_t fit = size_t(std::count_if(list.begin(), list.end(), [](const Candidate &x) { return x.fits; }));
    bool elsewhere = f.owner.kind == T_CLASS ? !fit || imports(real_class(f.owner.symbol), name)
                                             : ix.symbols_named(name).size() > f.group.size();
    auto first_fit = std::find_if(list.begin(), list.end(), [](const Candidate &x) { return x.fits; });
    bool alone = fit == 1 && !elsewhere, none = !fit && !elsewhere;
    if (open == NONE || alone || none || too_deep(MOST_DEPTH) ||
        (any && fit && f.owner.kind == T_CLASS && !elsewhere)) {
        return first_fit != list.end() ? *first_fit : list[0];
    }
    if (f.owner.kind != T_CLASS && fit > 1) { // what is included is better than what every file gets anyway
        size_t visible = 0;
        for (Candidate &x : list) {
            visible += x.fits && sees(c.file, ix.decls[x.symbol].file);
        }
        for (Candidate &x : list) {
            x.fits &= !visible || sees(c.file, ix.decls[x.symbol].file);
        }
    }
    std::vector<Type> types = args ? argument_types(v, open, c) : std::vector<Type>();
    types.erase(types.begin(), types.begin() + ptrdiff_t(std::min<size_t>(types.size(), skipped)));
    size_t own = list.size();
    enum { WORST = -1000 * FIT };
    int best_own = WORST;
    for (Candidate &x : list) {
        x.score = x.fits ? judge(x, types) : int(WORST);
        best_own = std::max(best_own, x.score);
    }
    if (elsewhere && best_own < FIT * (1 + (f.owner.kind == T_CLASS ? 2 : int(types.size())))) {
        add_from_elsewhere(f, name, args, types, c, list);
        for (size_t i = own; i < list.size(); i++) {
            list[i].score = list[i].fits ? judge(list[i], types) - (f.owner.kind == T_CLASS ? 0 : FIT) : int(WORST);
        }
    }
    const Candidate *best = &list[0];
    for (const Candidate &x : list) {
        best = x.score > best->score ? &x : best;
    }
    return *best;
}

} // namespace refs
