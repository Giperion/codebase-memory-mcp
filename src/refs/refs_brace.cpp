// What a braced list initializes: "FType Value = {.Size = 1};" names a member of FType. And the members of a type that
// has no name: "struct { int32 X; } Point;".
#include "refs/refs_shared.h"

#include <algorithm>

namespace refs {

static Type nothing(Reason why) {
    Type t;
    t.why = why;
    return t;
}

// The members of "struct { ... } Name;" stand in the scope around it, so the braces tell which ones are meant.
bool Resolver::unnamed_member(const Type &t, uint32_t name, Found &out) {
    const ni_decl_t &d = ix.decls[t.symbol];
    View v = file_view(d.file);
    uint32_t open = d.decl_token;
    while (open < d.name_token && v.t[open] != '{') {
        open++;
    }
    for (const uint32_t *s = group(d.scope, name).begin(); s != group(d.scope, name).end(); s++) {
        const ni_decl_t &member = ix.decls[*s];
        if (member.file == d.file && member.name_token > open && member.name_token < d.name_token) {
            out.group = {s, s + 1};
            out.scope = d.scope;
            out.likely |= t.likely;
            if (d.parent != NONE && is_class_kind(ix.decls[d.parent].kind)) {
                out.owner = Type();
                out.owner.kind = T_CLASS;
                out.owner.symbol = d.parent;
            }
            return true;
        }
    }
    return false;
}

// The bracket around token i, NONE if a statement or the text begins before that. `commas`: between them, at that
// level.
uint32_t Resolver::bracket_around(const View &v, uint32_t i, uint32_t &commas) {
    uint32_t start = i, open = NONE;
    commas = 0;
    while (v.match && i-- > 0) {
        uint16_t t = v.t[i];
        if (t == '(' || t == '[' || t == '{') {
            open = i;
            break;
        }
        if (t == ';') {
            break;
        }
        if (t == ')' || t == ']' || t == '}') {
            if (v.match[i] == NONE) {
                break;
            }
            i = v.match[i];
        }
        commas += t == ',';
        if (v.t == last_bracket.tokens && i == last_bracket.start) { // the next one of a hundred thousand
            open = last_bracket.open;
            commas += last_bracket.commas;
            break;
        }
    }
    if (v.t == body->view.t) {
        last_bracket = {v.t, start, open, commas};
    }
    return open;
}

// "FType Name(1);" and ": Name(1)": the variable or field at i comes into being there.
bool Resolver::is_declared_here(const View &v, uint32_t i) {
    if (v.t != body->view.t) {
        return true; // nobody knows
    }
    Local *l = find_local(v.name(i), i);
    return l ? l->at == i
             : body->symbol != NONE && (ix.decls[body->symbol].name_token == body->origin[i] ||
                                        initializes(body->file, body->origin[i], body->symbol));
}

// Of an object like TFunction<void(FType)>, if it is called.
Type Resolver::function_parameter(const Type &wrapper, uint32_t index) {
    const Type f = wrapper.kind == T_CLASS && wrapper.arg_count ? wrapper.args[0] : wrapper;
    if (f.kind != T_FUNCTION || f.symbol == NONE || f.name == NONE || too_deep(MOST_DEPTH)) {
        return nothing(WHY_NO_RESULT);
    }
    View v = file_view(f.symbol);
    Context c;
    c.file = f.symbol;
    c.scope = enclosing_scope(f.symbol, f.name);
    uint32_t i = argument_at(v, f.name, int(index)), close = skip_group(v, f.name), next;
    depth++;
    Type t = i < close ? parse_type(v, i, close, c, next) : nothing(WHY_NO_RESULT);
    depth--;
    return t;
}

// Of parameter `index` of the function whose call opens at `open`.
Type Resolver::parameter_type(const View &v, uint32_t open, uint32_t index, const Context &c) {
    uint32_t name = open ? open - 1 : 0, next;
    if (v.t[name] == '>') {
        uint32_t angles = angles_start(v, name);
        name = angles ? angles - 1 : name;
    }
    if (!v.is_name(name)) {
        return nothing(WHY_EXPRESSION);
    }
    uint16_t before = name ? v.t[name - 1] : uint16_t(0);
    Found f;
    Candidate chosen = {NONE, Type(), false, 0};
    Type cls;
    if (before == '.' || before == TK_ARROW) {
        Type t = type_before(v, name - 1, c, nullptr);
        t = before == TK_ARROW ? pointee(t) : t;
        t.pointers = 0;
        if (Holds held = t.kind == T_NAMED && shared.adders.count(v.name(name)) ? held_by(t) : HOLDS_OTHER;
            held == HOLDS_ELEMENTS || held == HOLDS_PAIRS) { // std::vector
            Type inner = range_element(t);
            uint32_t at = argument_at(v, open, int(index));
            bool list = index && is_object(inner) && v.at(at) == '{' && are_elements(v, at, inner, c);
            return index + 1 == count_arguments(v, open) ? (list ? t : inner) : nothing(WHY_NO_RESULT);
        }
        if (t.kind != T_CLASS) {
            return nothing(t.kind == T_PARAM ? WHY_DEPENDENT : t.why ? t.why : WHY_TYPE_UNKNOWN);
        }
        if (find_member(t, v.name(name), WANT_FUNCTION, c.file, f)) {
            chosen = f.made ? chosen : choose_overload(f, v, open, c, nullptr);
        } else if (Found field; find_member(t, v.name(name), WANT_VALUE, c.file, field) && !field.made) {
            uint32_t s = choose(field.group, WANT_VALUE, c.file);
            return s == NONE ? nothing(WHY_NO_RESULT) : function_parameter(value_type(s, &field.owner), index);
        }
    } else if (Type value = postfix(v, name, name + 1, c, next);
               body->symbol != NONE && is_object(value) && next == name + 1 && before != TK_SCOPE) {
        if (!is_declared_here(v, name)) {
            return function_parameter(value, index);
        }
        cls = value; // "FType Name({...})", "Field({...})"
    } else if (held_by(value) != HOLDS_OTHER && next == name + 1 && !index && is_declared_here(v, name)) {
        return value; // std::vector<FType> Name({{1, 2}})
    } else {
        Use use = resolve_in(*body, v, name);
        if (use.decided && use.symbol != NONE) {
            chosen.symbol = use.symbol;
            if (use.owner != NONE) {
                chosen.owner.kind = T_CLASS;
                chosen.owner.symbol = use.owner;
            }
        }
        if (use.kind == USE_TYPE || use.kind == USE_CONSTRUCT) { // T<int>({...}): with its arguments
            cls = named_class(v, name, c, next);
        } else if (use.kind == USE_UNKNOWN && v.t[open - 1] == '>' && !index) { // std::vector<FType>({{1, 2}})
            Type held = named_class(v, name, c, next);
            if (held_by(held) == HOLDS_ELEMENTS || held_by(held) == HOLDS_PAIRS) {
                return held;
            }
        }
    }
    if (!index && v.at(open + 1) == '{' && (held_by(cls) == HOLDS_ELEMENTS || held_by(cls) == HOLDS_PAIRS)) {
        return cls;
    }
    if (is_object(cls)) {
        bool likely = false;
        chosen.symbol = choose_constructor(cls, argument_types(v, open, c), false, c, likely);
        chosen.owner = cls;
        if (chosen.symbol != NONE && !is_function_kind(ix.decls[chosen.symbol].kind)) {
            return index ? nothing(WHY_NO_RESULT) : cls; // made by the compiler: a copy
        }
    }
    if (chosen.symbol == NONE || !is_function_kind(ix.decls[chosen.symbol].kind) || !function(chosen.symbol).known) {
        return nothing(WHY_NO_RESULT);
    }
    std::vector<Type> own;
    const std::vector<Type> &all = parameters(chosen.symbol, chosen.owner, own);
    Type t = index < all.size() ? all[index] : nothing(WHY_NO_RESULT);
    return f ? one_or_several(f, chosen.owner, v, open, index, t, c) : t;
}

// The '{' or '(' around a statement.
uint32_t Resolver::brace_around(const View &v, uint32_t i) {
    while (v.match && i-- > 0) {
        uint16_t t = v.t[i];
        if (t == '(' || t == '{') {
            return i;
        }
        if (t == ')' || t == ']' || t == '}') {
            if (v.match[i] == NONE) {
                return NONE;
            }
            i = v.match[i];
        }
    }
    return NONE;
}

// Of what the function returns that has a "return" at token i.
Type Resolver::returned_type(const View &v, uint32_t i, const Context &c) {
    enum { NEAR_BY = 12 };
    uint32_t next;
    for (uint32_t open = brace_around(v, i); open != NONE; open = brace_around(v, open)) {
        uint32_t back = open;
        while (v.t[open] == '{' && back && open - back < NEAR_BY && v.t[back - 1] != ';' && v.t[back - 1] != '}' &&
               v.t[back - 1] != '{') {
            back--;
            if (v.t[back] == TK_ARROW && back && v.t[back - 1] != ']') {
                return parse_type(v, back + 1, open, c, next); // [](int A) -> FType {
            }
            if (v.t[back] == ']') {
                return nothing(WHY_NO_RESULT); // a lambda that does not say it
            }
            if (v.t[back] == ')') {
                if (v.match[back] == NONE) {
                    break;
                }
                back = v.match[back];
                if (back && v.t[back - 1] == ']') {
                    return nothing(WHY_NO_RESULT);
                }
                break;
            }
        }
    }
    if (body->symbol == NONE || !is_function_kind(ix.decls[body->symbol].kind)) {
        return nothing(WHY_EXPRESSION);
    }
    return result_type(body->symbol, c.self.kind == T_CLASS ? &c.self : nullptr);
}

// The type that the braced list at `open` makes.
Type Resolver::braced_type(const View &v, uint32_t open, const Context &c) {
    if (!body || v.t != body->view.t || &c != &body->context) {
        return braced_type_uncached(v, open, c);
    }
    if (auto it = body->lists.find(open); it != body->lists.end()) { // each row of a table asks for the type of it
        return it->second;
    }
    bool before = limited;
    limited = false;
    Type t = braced_type_uncached(v, open, c);
    if (is_kept(v, c)) {
        body->lists[open] = t;
        learnt++;
    }
    limited |= before;
    return t;
}

Type Resolver::braced_type_uncached(const View &v, uint32_t open, const Context &c) {
    if (!open || !v.match || !body || too_deep(MOST_DEPTH)) {
        return nothing(WHY_EXPRESSION);
    }
    struct Deeper {
        int &depth;
        Deeper(int &d) : depth(d) {
            depth++;
        }
        ~Deeper() {
            depth--;
        }
    } deeper(depth);
    uint32_t i = open - 1, commas, next;
    if (v.t[i] == '{' || v.t[i] == '(' || v.t[i] == ',') {
        uint32_t around = bracket_around(v, open, commas);
        if (around == NONE || v.t[around] == '[') {
            return nothing(WHY_EXPRESSION);
        }
        return v.t[around] == '{' ? type_in_list(v, around, braced_type(v, around, c), open, commas, c)
                                  : parameter_type(v, around, commas, c);
    }
    if (v.t[i] == K_RETURN) {
        return returned_type(v, i, c);
    }
    if (v.t[i] == ')' && v.match[i] != NONE) { // (FType){.X = 1}
        Type t = parse_type(v, v.match[i] + 1, i, c, next);
        return next == i ? t : nothing(WHY_EXPRESSION);
    }
    bool assigned = v.t[i] == '=';
    i -= assigned && i;
    uint32_t end = i + 1; // of what is assigned to
    while (i && v.t[i] == ']' && v.match[i] != NONE && v.match[i]) {
        i = v.match[i] - 1;
    }
    if (!assigned && end == open) { // FType{.X = 1}, FType<int>{.X = 1}
        uint32_t angles = v.t[i] == '>' ? angles_start(v, i) : i + 1;
        if (Type t = angles && v.is_name(angles - 1) ? named_class(v, angles - 1, c, next) : Type();
            (t.kind == T_CLASS || held_by(t) != HOLDS_OTHER) && next == open) {
            return t;
        }
    }
    if (!v.is_name(i)) {
        return v.t[i] == '>' || assigned ? type_before(v, end, c, nullptr) : nothing(WHY_EXPRESSION);
    }
    if (!assigned && v.t == body->view.t && initializes(body->file, body->origin[i], body->symbol)) { // : Field{1}
        Found f;
        Type self = own_class(c);
        if (self.symbol != NONE && find_member(self, v.name(i), WANT_VALUE, c.file, f)) {
            uint32_t s = f.made ? uint32_t(NONE) : choose(f.group, WANT_VALUE, c.file);
            return s == NONE ? nothing(WHY_NO_RESULT) : value_type(s, &f.owner);
        }
    }
    if (i > 1 && v.t[i - 1] == '.' && (v.t[i - 2] == '{' || v.t[i - 2] == ',')) { // {.Inner = {.X = 1}}
        Type t = braced_member(v, i, c);
        return t;
    }
    if (body->symbol != NONE && v.t == body->view.t && is_value_kind(ix.decls[body->symbol].kind) &&
        body->origin[i] == ix.decls[body->symbol].name_token) {
        return value_type(body->symbol, c.self.kind == T_CLASS ? &c.self : nullptr);
    }
    uint32_t first = assigned ? expression_start(v, end - 1) : uint32_t(NONE), place = place_in_body(v, i);
    if (first != NONE && first && v.t[first - 1] == '*' && (first < 2 || !ends_operand(v, first - 2))) { // *x = {1}
        return dereferenced(type_before(v, end, c, nullptr));
    }
    for (Local &l : body->locals) {
        if (l.at == place && l.name == v.name(i)) {
            return local_type(l);
        }
    }
    return type_before(v, end, c, nullptr);
}

// Of the member that ".Name" at i names in a braced list.
Type Resolver::braced_member(const View &v, uint32_t i, const Context &c, Found *found) {
    uint32_t commas, open = bracket_around(v, i, commas);
    Type t = open == NONE || v.t[open] != '{' ? nothing(WHY_EXPRESSION) : braced_type(v, open, c);
    Found f;
    if (t.kind == T_LOCAL) {
        Type r;
        return local_member(t, v.name(i), r) ? r : nothing(WHY_NO_MEMBER);
    }
    if (t.pointers || (t.kind != T_CLASS && t.kind != T_UNNAMED)) {
        return nothing(t.kind == T_PARAM ? WHY_DEPENDENT : t.why ? t.why : WHY_TYPE_UNKNOWN);
    }
    bool there =
        t.kind == T_UNNAMED ? unnamed_member(t, v.name(i), f) : find_member(t, v.name(i), WANT_VALUE, c.file, f);
    if (!there) {
        return nothing(f.why == WHY_NOT_FOUND ? WHY_NO_MEMBER : f.why);
    }
    f.likely |= t.likely;
    if (found) {
        *found = f;
    }
    if (f.made) {
        return made_member_type(f.owner, *f.made, v.name(i));
    }
    uint32_t s = choose(f.group, WANT_VALUE, c.file);
    return s == NONE ? nothing(WHY_NO_RESULT) : value_type(s, f.owner.kind == T_CLASS ? &f.owner : nullptr);
}

} // namespace refs
