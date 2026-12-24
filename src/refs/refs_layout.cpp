// Fields that get their value by its position: "FType{1, 2}", "Items.Add({1, 2})", "const FType Table[] = {{1, 2}}". No
// name says which one is meant, so the class has to be read: its base classes, then its fields in their order.
#include "refs/refs_shared.h"

#include <algorithm>
#include <cstdlib>

namespace refs {

// ---- what the values of a class fill ----

// Is this '{' that of a struct or union without a name? Then its keyword, else 0.
static uint16_t unnamed_type(const View &v, uint32_t open) {
    uint32_t i = open;
    while (i > 1 && v.t[i - 1] == ']' && v.t[i - 2] == ']') { // struct [[nodiscard]] {
        for (i -= 2; i > 1 && !(v.t[i] == '[' && v.t[i - 1] == '['); i--) {}
        i -= i > 0;
    }
    uint16_t t = i ? v.t[i - 1] : uint16_t(0);
    return t == K_UNION || t == K_STRUCT || t == K_CLASS ? t : uint16_t(0);
}

// "MACRO(FType)" in the class FType: does it declare a constructor?
bool Resolver::makes_constructor(uint32_t cls, uint32_t open) {
    const ni_decl_t &c = ix.decls[cls];
    View v = file_view(c.file);
    bool named = false;
    for (uint32_t i = open, end = skip_group(v, open); i < end; i++) {
        named |= v.name(i) == c.name;
    }
    std::unique_ptr<Expansion> e = named ? made_by(c.file, open) : nullptr;
    for (uint32_t i = 0; e && i < e->view.count; i++) {
        uint16_t before = i ? e->view.t[i - 1] : uint16_t(';');
        bool starts = before == ';' || before == '}' || before == '{' || before == ':' || before == K_EXPLICIT ||
                      before == K_CONSTEXPR || before == K_INLINE || before == K_FORCEINLINE;
        if (e->view.name(i) == c.name && e->view.at(i + 1) == '(' && starts) {
            return true;
        }
    }
    return false;
}

Layout Resolver::read_layout(uint32_t cls) {
    const ni_decl_t &c = ix.decls[cls];
    const ni_file_t &f = ix.files[c.file];
    if (!is_class_kind(c.kind) || c.body_token == NONE || (c.flags & (CBM_SYMF_VIA_MACRO | CBM_SYMF_MIRROR))) {
        Layout none;
        none.unread = is_class_kind(c.kind) && (c.flags & CBM_SYMF_VIA_MACRO);
        return none;
    }
    for (uint32_t s : group(c.inner, c.name)) {
        if (is_function_kind(ix.decls[s].kind) && (ix.decls[s].parent == NONE || ix.decls[s].parent == cls)) {
            return Layout();
        }
    }
    std::vector<uint32_t> fields; // by their place
    for (uint32_t s = cls + 1; s < f.first + f.count && ix.decls[s].decl_token < c.end_token; s++) {
        const ni_decl_t &d = ix.decls[s];
        if (d.parent != cls || d.file != c.file) {
            continue;
        }
        if (is_function_kind(d.kind) && (d.flags & CBM_SYMF_VIRTUAL)) {
            return Layout();
        }
        if (d.kind == CBM_SYM_FIELD && !(d.flags & CBM_SYMF_STATIC) &&
            !is_inactive(c.file, d.name_token, false, c.body_token)) {
            fields.push_back(s);
        }
    }
    std::stable_sort(fields.begin(), fields.end(),
                     [&](uint32_t a, uint32_t b) { return ix.decls[a].name_token < ix.decls[b].name_token; });
    struct Level {
        uint32_t open;
        Layout inner;
    };
    std::vector<Level> levels(1);
    levels[0].open = c.body_token;
    levels[0].inner.plain = true;
    levels[0].inner.one_of = c.kind == CBM_SYM_UNION;
    for (uint32_t i = 0; i < bases(cls).size(); i++) {
        Part base;
        base.base = i;
        levels[0].inner.parts.push_back(base);
    }
    View v = file_view(c.file);
    bool is_private = c.kind == CBM_SYM_CLASS, unclear = false;
    size_t next = 0;
    for (uint32_t i = c.body_token + 1; i < c.end_token && i < v.count; i++) {
        uint16_t t = v.t[i];
        if (t >= TK_DEFINE && t <= TK_LINE_END) {
            while (t != TK_LINE_END && t != TK_ELSE_IF && t != TK_ENDIF && i < c.end_token && v.at(i) != TK_LINE_END) {
                i++;
            }
        } else if (next < fields.size() && i >= ix.decls[fields[next]].name_token) {
            const ni_decl_t &d = ix.decls[fields[next]];
            std::vector<Part> &parts = levels.back().inner.parts;
            if (is_private) {
                return Layout();
            }
            unclear |= is_unclear(c.file, d.name_token, c.body_token) || (d.flags & CBM_SYMF_VIA_MACRO);
            bool of_unnamed = !parts.empty() && parts.back().field == NONE && !parts.back().parts.empty() &&
                              parts.back().open > d.decl_token; // struct { int X; } Name;
            if (!of_unnamed) {
                parts.emplace_back();
            }
            parts.back().field = fields[next++];
            parts.back().unclear = unclear;
            i -= v.t[i] == '('; // MACRO(int, Name)
            continue;
        }
        if ((t == K_PUBLIC || t == K_PRIVATE || t == K_PROTECTED) && levels.size() == 1) {
            is_private = t != K_PUBLIC;
        } else if (t == K_USING && v.is_name(i + 1)) { // using FBase::FBase;
            uint32_t k = i + 1;
            while (v.at(k + 1) == TK_SCOPE && v.is_name(k + 2)) {
                k += 2;
            }
            if (k > i + 1 && v.name(k) == v.name(k - 2)) {
                return Layout();
            }
        } else if (t == '{') {
            uint16_t type = unnamed_type(v, i);
            if (type && !is_inactive(c.file, i, false, c.body_token)) {
                Level inner;
                inner.open = i;
                inner.inner.one_of = type == K_UNION;
                levels.push_back(std::move(inner));
            } else {
                i = skip_group(v, i);
            }
        } else if (t == '}' && levels.size() > 1) {
            Part part;
            part.parts = std::move(levels.back().inner.parts);
            part.one_of = levels.back().inner.one_of;
            part.unclear = unclear;
            part.open = levels.back().open;
            levels.pop_back();
            if (!part.parts.empty()) {
                levels.back().inner.parts.push_back(std::move(part));
            }
        } else if (t == '(') {
            if (levels.size() == 1 && is_annotation(v.name(i - 1)) && makes_constructor(cls, i)) {
                return Layout();
            }
            uint32_t close = skip_group(v, i); // the names of fields can stand in it: void (*Name)(int)
            i = next < fields.size() && ix.decls[fields[next]].name_token < close ? i : close;
        }
    }
    return std::move(levels[0].inner);
}

const Layout &Resolver::layout(uint32_t cls) {
    if (const Layout *known = shared.layouts.find(cls)) {
        return *known;
    }
    static const Layout none;
    if (!begin_fact(FACT_LAYOUT, cls)) {
        return none;
    }
    Layout found = read_layout(cls);
    if (end_fact()) {
        return *shared.layouts.store(cls, std::move(found));
    }
    return none; // a limit was hit, so there is another try
}

// ---- the values of a list ----

// The braces in "Items.Insert({...}, 0)": do elements stand in them, or the values of one?
bool Resolver::are_elements(const View &v, uint32_t open, const Type &element, const Context &c) {
    uint32_t close = skip_group(v, open), next, braces = 0, others = 0;
    for (uint32_t i = open + 1; i < close && !too_much(); i = next_argument(v, i, close)) {
        if (v.t[i] == '{') {
            braces++;
            continue;
        }
        Type t = expression(v, i, close, c, next);
        bool same = is_object(t) && (same_class(t.symbol, element.symbol) || derives_from(t.symbol, element.symbol));
        if (same) {
            return true;
        }
        others += !converts(t, element);
    }
    return !others && (braces || !layout(real_class(element.symbol)).plain);
}

// Of two functions with one name the one takes an element at this place and the other one a list of them.
Type Resolver::one_or_several(const Found &f, const Type &owner, const View &v, uint32_t open, uint32_t index,
                              const Type &chosen, const Context &c) {
    uint32_t at = argument_at(v, open, int(index)), args = count_arguments(v, open);
    if (v.at(at) != '{' || f.group.size() < 2) {
        return chosen;
    }
    Type one, several;
    for (uint32_t s : f.group) {
        Function fn = is_function_kind(ix.decls[s].kind) && !is_repeated(s) ? function(s) : Function();
        if (!fn.known || args < fn.min_args || args > fn.max_args) {
            continue;
        }
        std::vector<Type> own;
        const std::vector<Type> &all = parameters(s, owner, own);
        if (index >= all.size()) {
            continue;
        }
        if (held_by(all[index]) == HOLDS_ELEMENTS) {
            several = several.kind == T_UNKNOWN ? all[index] : several;
        } else if (is_object(all[index])) {
            one = one.kind == T_UNKNOWN ? all[index] : one;
        }
    }
    if (!is_object(one) || held_by(several) != HOLDS_ELEMENTS || !is_object(several.args[0]) ||
        !same_class(one.symbol, several.args[0].symbol)) {
        return chosen;
    }
    return are_elements(v, at, one, c) ? several : one;
}

static bool is_open(const Type &t) { // nobody knows what it is
    return t.kind == T_UNKNOWN || t.kind == T_NAMED || t.kind == T_PARAM;
}

struct Resolver::List {
    const View &v;
    const Context &c;
    uint32_t at, close;                 // the next value, and the bracket behind the last one
    std::vector<Filled> *out = nullptr; // or only the type of the value at `stop` is asked for
    uint32_t stop = NONE;
    Type stopped = Type();
    bool flat = false;   // in parentheses: each value is for one field
    bool unsure = false; // the values may belong to other fields from here on
    bool goes_on() const {
        return at < close;
    }
};

void Resolver::take_value(List &l) {
    l.at = next_argument(l.v, l.at, l.close);
}

// The first dimension of an array, -1 if it is no plain number.
int Resolver::array_size(uint32_t field, uint32_t level) {
    const ni_decl_t &d = ix.decls[field];
    View v = file_view(d.file);
    uint32_t i = d.name_token + 1;
    while (level-- && v.at(i) == '[') {
        i = skip_group(v, i) + 1;
    }
    uint16_t t = v.at(i + 1);
    if (v.at(i) != '[' || v.at(i + 2) != ']' || t < TK_NUMBER || t > TK_ONE) {
        return -1;
    }
    Type n;
    n.kind = T_NUMBER;
    n.symbol = t == TK_NUMBER ? d.file : uint32_t(NONE);
    n.name = t == TK_NUMBER ? i + 1 : t == TK_ONE;
    std::string text(number_text(n));
    return text.empty() ? -1 : atoi(text.c_str());
}

// One value for something of type `t`, or its parts one after the other: braces may be left out. `field`: whose
// declaration has the dimensions, from `level` on.
void Resolver::fill_value(List &l, const Type &t, uint32_t field, uint32_t level) {
    const View &v = l.v;
    if (v.t[l.at] == '{') { // it gets a look of its own
        if (l.at == l.stop) {
            l.stopped = t;
            l.close = 0;
        }
        take_value(l);
        return;
    }
    uint32_t behind = std::min(next_argument(v, l.at, l.close) - 1, l.close), next;
    if (l.flat) {
        take_value(l);
        return;
    }
    if (t.dimensions) {
        Type inner = t;
        inner.pointers--;
        inner.dimensions--;
        if (v.t[l.at] == TK_STRING && inner.kind == T_BUILTIN) {
            take_value(l);
            return;
        }
        int size = field == NONE ? -1 : array_size(field, level);
        l.unsure |= size < 0 && field != NONE;
        for (int i = 0; l.goes_on() && (size < 0 || i < size) && !too_much(); i++) {
            fill_value(l, inner, field, level + 1);
        }
        return;
    }
    static const Layout none;
    const Layout &parts = is_object(t) ? layout(real_class(t.symbol)) : none;
    if (parts.parts.empty() || too_deep(MOST_DEPTH)) {
        take_value(l);
        return;
    }
    Type value = expression(v, l.at, behind, l.c, next);
    bool whole = is_object(value) && (same_class(value.symbol, t.symbol) || derives_from(value.symbol, t.symbol));
    if (whole || is_open(value)) {
        l.unsure |= !whole;
        take_value(l);
        return;
    }
    depth++;
    fill_parts(l, t, parts);
    depth--;
}

void Resolver::fill_parts(List &l, const Type &t, const Layout &all) {
    uint32_t cls = real_class(t.symbol);
    for (const Part &p : all.parts) {
        if (!l.goes_on() || too_much()) {
            return;
        }
        l.unsure |= p.unclear;
        if (p.field != NONE && l.out) {
            l.out->push_back({l.at, p.field, cls, t.likely || t.guessed || l.unsure});
        }
        if (p.base != NONE) {
            std::vector<Type> own;
            const std::vector<Type> *list = &bases(cls);
            if (t.arg_count || t.outer) {
                own = read_bases_in(cls, context_of(cls, &t));
                list = &own;
            }
            fill_value(l, p.base < list->size() ? (*list)[p.base] : Type(), NONE, 0);
        } else if (p.parts.empty()) {
            fill_value(l, value_type(p.field, &t), p.field, 0);
        } else { // a struct or union without a name
            Layout inner;
            inner.parts = p.parts;
            inner.one_of = p.one_of;
            if (l.v.t[l.at] == '{') {
                bool here = l.stop == l.at; // these braces have no type that could be named
                List own = {l.v, l.c, l.at + 1, skip_group(l.v, l.at), l.out, l.stop};
                own.unsure = l.unsure;
                fill_parts(own, t, inner);
                l.stopped = here ? Type() : own.stopped;
                l.stopped.kind = here ? T_BUILTIN : l.stopped.kind;
                l.close = own.close ? l.close : 0;
                take_value(l);
            } else {
                fill_parts(l, t, inner);
            }
        }
        if (all.one_of) {
            return;
        }
    }
}

// A list that is an array: "FType Name[2] = {1, 2, 3, 4}".
void Resolver::fill_array(List &l, const Type &t) {
    Type inner = t;
    inner.pointers--;
    inner.dimensions--;
    while (l.goes_on() && !too_much()) {
        fill_value(l, inner, NONE, 0);
    }
}

Resolver::Holds Resolver::held_by(const Type &t) const {
    uint32_t name = t.pointers || !t.arg_count ? uint32_t(NONE)
                    : t.kind == T_CLASS        ? ix.decls[t.symbol].name
                    : t.kind == T_NAMED        ? t.name // std::vector: its header is not in the index
                                               : uint32_t(NONE);
    if (name == NONE) {
        return HOLDS_OTHER;
    }
    bool pair = t.kind == T_CLASS ? t.symbol == shared.pair_class : shared.standard_pairs.count(name) != 0;
    return shared.array_classes.count(name)                    ? HOLDS_ELEMENTS
           : t.arg_count > 1 && shared.map_classes.count(name) ? HOLDS_PAIRS
           : pair                                              ? IS_PAIR
                                                               : HOLDS_OTHER;
}

// "struct FItems : TArray<FItem> { using TArray::TArray; };"
Type Resolver::held_in_base(const View &v, uint32_t open, const Type &t, uint32_t at, uint32_t index,
                            const Context &c) {
    uint32_t cls = real_class(t.symbol);
    for (Type base : t.arg_count || t.outer ? read_bases_in(cls, context_of(cls, &t)) : bases(cls)) {
        if (held_by(base) == HOLDS_ELEMENTS || held_by(base) == HOLDS_PAIRS) {
            base.likely = true;
            return type_in_list(v, open, base, at, index, c);
        }
    }
    Type none;
    none.why = WHY_NO_RESULT;
    return none;
}

// "std::array<FType, 2> A = {{{1, 2}, {3, 4}}}": the second brace is that of the array in the struct. It can be left
// out, so it is one only if it does not fit an element.
bool Resolver::has_extra_braces(const View &v, uint32_t open, const Type &element, uint32_t at) {
    if (at != open + 1 || v.t[at] != '{' || v.at(at + 1) != '{' ||
        next_argument(v, at, skip_group(v, open)) < skip_group(v, open)) {
        return false;
    }
    if (!is_object(element) || held_by(element) != HOLDS_OTHER) {
        return false;
    }
    const Layout &all = layout(real_class(element.symbol));
    if (!all.plain || all.parts.empty()) {
        return !all.plain;
    }
    const Part &first = all.parts[0];
    if (first.field == NONE) {
        return false;
    }
    Type t = value_type(first.field, &element);
    return t.kind == T_BUILTIN && !t.dimensions;
}

// Of the value at `at` in the braces of a type.
Type Resolver::type_in_list(const View &v, uint32_t open, const Type &t, uint32_t at, uint32_t index,
                            const Context &c) {
    auto nothing = [](Reason why) {
        Type none;
        none.why = why;
        return none;
    };
    if (t.pointers) {
        return t.dimensions ? element(t) : nothing(WHY_EXPRESSION);
    }
    if (Holds held = held_by(t); held == HOLDS_ELEMENTS) {
        Type inner = element(t);
        uint32_t name = t.kind == T_CLASS ? ix.decls[t.symbol].name : t.name;
        inner.likely |= t.likely;
        return shared.fixed_classes.count(name) && has_extra_braces(v, open, inner, at) ? t : inner;
    } else if (held == HOLDS_PAIRS) {
        return range_element(t);
    } else if (held == IS_PAIR) {
        return index < t.arg_count ? t.args[index] : nothing(WHY_NO_MEMBER);
    }
    if (t.kind != T_CLASS) {
        return is_open(t) ? t : nothing(WHY_EXPRESSION);
    }
    uint32_t cls = real_class(t.symbol);
    if (const Layout &all = layout(cls); all.plain) {
        List l = {v, c, open + 1, skip_group(v, open), nullptr, at};
        l.stopped.why = WHY_NO_MEMBER;
        fill_parts(l, t, all);
        l.stopped.likely |= t.likely || l.unsure;
        return l.stopped;
    }
    bool likely = false;
    uint32_t s = choose_constructor(t, argument_types(v, open, c), true, c, likely);
    if (s == NONE || !is_function_kind(ix.decls[s].kind) || !function(s).known) {
        return held_in_base(v, open, t, at, index, c);
    }
    std::vector<Type> own;
    const std::vector<Type> &all = parameters(s, t, own);
    if (all.size() && all[0].kind == T_CLASS && all[0].arg_count == 1 &&
        ix.decls[all[0].symbol].name == n_initializer_list) {
        return all[0].args[0];
    }
    return index < all.size() ? all[index] : nothing(WHY_NO_RESULT);
}

// "FType(1, 2)", "FType Name(1, 2)", ": Field(1, 2)": what is built with the values behind `open`.
Type Resolver::built_type(Body &b, uint32_t open) {
    const View &v = b.view;
    uint32_t name = open ? open - 1 : 0, next;
    if (v.t[name] == '>') {
        uint32_t angles = angles_start(v, name);
        name = angles ? angles - 1 : name;
    }
    uint32_t start = name;
    while (start > 1 && v.t[start - 1] == TK_SCOPE && v.is_name(start - 2)) {
        start -= 2;
    }
    if (!v.is_name(name) || only_names_type(v, start, open)) {
        return Type();
    }
    if (initializes(b.file, b.origin[name], b.symbol)) {
        Found f;
        Type self = own_class(b.context);
        bool field = self.symbol != NONE && find_member(self, v.name(name), WANT_VALUE, b.file, f) && !f.made;
        uint32_t s = field ? choose(f.group, WANT_VALUE, b.file) : uint32_t(NONE);
        return s == NONE ? named_class(v, name, b.context, next) : value_type(s, &f.owner);
    }
    if (declares_object(v, name) && name + 1 == open) {
        Local *l = find_local(v.name(name), name);
        return l && l->at == name ? local_type(*l) : l || b.symbol == NONE ? Type() : value_type(b.symbol, nullptr);
    }
    Type t = find_local(v.name(name), name) ? Type() : named_class(v, name, b.context, next);
    return t;
}

Use Resolver::filled_fields(Body &b, uint32_t token, std::vector<Filled> &out) {
    uint32_t open = b.index_of(token);
    out.clear();
    if (b.symbol != NONE && ix.decls[b.symbol].body_token == token) { // struct FType : FBase {
        return Use();
    }
    if (open == NONE) {
        Use use;
        use.kind = USE_UNKNOWN;
        use.why = WHY_BRANCH;
        return use;
    }
    return resolve_with(b, [&] {
        out.clear();
        return read_list(b, open, out);
    });
}

Use Resolver::read_list(Body &b, uint32_t open, std::vector<Filled> &out) {
    const View &v = b.view;
    Use use;
    List l = {v, b.context, open + 1, skip_group(v, open), &out};
    if (!l.goes_on() || l.close == v.count || v.t[l.at] == '.') {
        return use;
    }
    Type t;
    bool range = open && v.t[open - 1] == ':' && std::any_of(b.locals.begin(), b.locals.end(), [&](const Local &x) {
                     return x.init == open && x.kind != LOCAL_PLAIN; // for (int X : {1, 2})
                 });
    if (range) {
        return use;
    }
    if (v.t[open] == '{') {
        t = braced_type(v, open, b.context);
    } else {
        t = built_type(b, open);
        l.flat = true;
        if (!is_object(t)) {
            return use;
        }
    }
    t = known_here(t, b.file);
    if (held_by(t) != HOLDS_OTHER) { // each value in it is a list of its own
        return use;
    }
    if (is_open(t)) {
        use.kind = USE_UNKNOWN;
        use.why = t.why ? t.why : WHY_TYPE_UNKNOWN;
        use.made = t.kind == T_NAMED ? t.name : uint32_t(NONE);
        return use;
    }
    if (t.dimensions) {
        fill_array(l, t);
    } else if (is_object(t)) {
        const Layout &all = layout(real_class(t.symbol));
        uint32_t next;
        bool one = all.plain && next_argument(v, l.at, l.close) >= l.close && v.t[l.at] != '{';
        Type only = one ? expression(v, l.at, l.close, b.context, next) : Type();
        if (one && is_object(only) &&
            (same_class(only.symbol, t.symbol) || derives_from(only.symbol, t.symbol))) { // a copy
            return use;
        }
        l.unsure = one && is_open(only);
        fill_parts(l, t, all);
    }
    for (Filled &f : out) {
        f.token = b.origin[f.token];
    }
    return use;
}

} // namespace refs
