// Constructors that run where only a type or a field is written: "FType Name(1);", "Field(1)" in front of a
// constructor's body, "MakeShared<FType>(1)", "new FType", and those that are called by another name of the class.
#include "refs/refs_shared.h"

#include <algorithm>
#include <climits>

namespace refs {

// Symbol: the constructor, the class if it has none that fits: then the compiler made it. NONE: a type of other kind.
uint32_t Resolver::choose_constructor(const Type &cls, const std::vector<Type> &args, bool braces, const Context &c,
                                      bool &likely) {
    enum { LISTS = 1000 * FIT };
    uint32_t real = real_class(cls.symbol), best = NONE;
    if (!is_class_kind(ix.decls[real].kind)) {
        return NONE;
    }
    if (ix.decls[real].flags & CBM_SYMF_FORWARD) {
        uint32_t better = choose(group(ix.decls[real].scope, ix.decls[real].name), WANT_TYPE, c.file);
        real = better != NONE && is_class_kind(ix.decls[better].kind) ? better : real;
    }
    Type owner = cls;
    owner.ref = NO_REF;
    owner.constant = false;
    int best_score = INT_MIN, second_score = INT_MIN;
    uint32_t second = NONE; // if none seems to fit
    for (uint32_t s : group(ix.decls[real].inner, ix.decls[real].name)) {
        const ni_decl_t &d = ix.decls[s];
        if (!is_function_kind(d.kind) || is_repeated(s) ||
            (d.parent != NONE && d.parent != real && is_class_kind(ix.decls[d.parent].kind))) {
            continue;
        }
        Function f = function(s);
        std::vector<Type> own;
        const std::vector<Type> none, &wanted = f.known ? parameters(s, owner, own) : none;
        bool list =
            braces && !args.empty() && !wanted.empty() && f.min_args <= 1 &&
            (wanted[0].kind == T_NAMED ? wanted[0].name == n_initializer_list
                                       : is_object(wanted[0]) && ix.decls[wanted[0].symbol].name == n_initializer_list);
        if (!list && f.known && (args.size() < f.min_args || args.size() > f.max_args)) {
            continue;
        }
        int score = list ? int(LISTS) : judge_arguments(s, wanted, args.data(), args.size());
        if (score > HOPELESS && score > best_score) {
            best_score = score;
            best = s;
        } else if (score > second_score) {
            second_score = score;
            second = s;
        }
    }
    if (best == NONE && second != NONE &&
        !(args.size() == 1 && is_object(args[0]) && same_class(args[0].symbol, cls.symbol))) {
        likely = true;
        return second;
    }
    return best == NONE ? real : best;
}

// The class that the name at i stands for as a type; its path ends at `behind`.
Type Resolver::named_class(const View &v, uint32_t i, const Context &c, uint32_t &behind) {
    uint32_t first = i;
    while (first > 1 && v.t[first - 1] == TK_SCOPE && v.t[first - 2] >= CBM_FIRST_NAME) {
        first -= 2;
    }
    first -= first && v.t[first - 1] == TK_SCOPE;
    Path p;
    behind = i + 1;
    if (!parse_path(v, first, false, p) || p.parts[p.count - 1].at != i) {
        return Type(); // only a part of the name
    }
    behind = p.next;
    return type_of_path(v, p, p.count, c);
}

// "FType Name(1);" with the type in front of token `name`, which becomes that of the last part of the name.
bool Resolver::declares_object(const View &v, uint32_t &name) const {
    while (v.is_name(name) && v.at(name + 1) == TK_SCOPE && v.is_name(name + 2)) { // const FType A::Name(1);
        name += 2;
    }
    if (!v.is_name(name)) {
        return false;
    }
    if (body->symbol != NONE && is_value_kind(ix.decls[body->symbol].kind) &&
        body->origin[name] == ix.decls[body->symbol].name_token) { // a field waits for the constructor
        const ni_decl_t &s = ix.decls[body->symbol];
        bool field = s.kind == CBM_SYM_FIELD && !(s.marks & CBM_PLACE_QUALIFIED);
        return !field || v.at(name + 1) == '{' || v.at(name + 1) == '=';
    }
    return std::any_of(body->locals.begin(), body->locals.end(), [&](const Local &l) {
        return l.at == name && l.name == v.name(name) && !l.parameter && l.kind == LOCAL_PLAIN;
    });
}

Use Resolver::resolve_object(Body &b, uint32_t token) {
    if (is_specifier(b.file, token)) {
        return Use();
    }
    reload_large(b, token);
    uint32_t i = b.index_of(token);
    return i == NONE ? Use() : resolve_with(b, [&] { return resolve_object_once(b, i); });
}

Use Resolver::resolve_object_once(Body &b, uint32_t i) {
    const View &v = b.view;
    const Context &c = b.context;
    uint16_t before = i ? v.t[i - 1] : uint16_t(0), after = v.at(i + 1);
    Use use;
    auto constructs = [&](const Type &cls, const std::vector<Type> &args, bool braces) {
        if (!is_object(cls)) {
            return use;
        }
        bool likely = cls.likely;
        uint32_t s = choose_constructor(cls, args, braces, c, likely);
        if (s != NONE) {
            use.kind = USE_CONSTRUCT;
            use.symbol = s;
            use.owner = is_function_kind(ix.decls[s].kind) ? cls.symbol : uint32_t(NONE);
            use.decided = use.called = true;
            use.likely = likely;
        }
        return use;
    };
    bool in_macro = b.symbol != NONE && ix.decls[b.symbol].kind == CBM_SYM_MACRO;
    if (!v.is_name(i) || before == '.' || (before == TK_ARROW && !is_trailing(b, v, i - 1)) || before == '~' ||
        before == K_OPERATOR) {
        return use;
    }
    bool is_function = b.symbol != NONE && is_function_kind(ix.decls[b.symbol].kind);
    if (is_function && (before == ':' || before == ',') && (after == '(' || after == '{')) { // A::A() : Field(1)
        Function f = function(b.symbol);
        uint32_t close = f.known ? b.index_of(f.close) : uint32_t(NONE);
        uint32_t start = ix.decls[b.symbol].body_token == NONE ? NONE : b.index_of(ix.decls[b.symbol].body_token);
        if (close != NONE && start != NONE && i > close && i < start) {
            Found field;
            Type self = c.self;
            if (self.kind != T_CLASS) {
                self.kind = T_CLASS;
                self.symbol = class_of_scope(c.scope, c.file);
            }
            if (self.symbol != NONE && find_member(self, v.name(i), WANT_VALUE, c.file, field) && !field.made) {
                uint32_t s = choose(field.group, WANT_VALUE, c.file);
                return s == NONE ? use
                                 : constructs(value_type(s, &field.owner), argument_types(v, i + 1, c), after == '{');
            }
        }
    }
    if (find_local(v.name(i), i) && name_is(v, i) != IS_TYPE) {
        return use;
    }
    uint32_t behind, next;
    Type cls = named_class(v, i, c, behind);
    if (!is_object(cls)) {
        return use;
    }
    uint32_t start = i;
    while (start > 1 && v.t[start - 1] == TK_SCOPE && v.t[start - 2] >= CBM_FIRST_NAME) {
        start -= 2;
    }
    before = start ? v.t[start - 1] : uint16_t(0);
    after = v.at(behind);
    if (after == '(' || after == '{') {                                                // FType(1)
        bool other = b.symbol != NONE && b.origin[i] == ix.decls[b.symbol].name_token; // it is declared here
        bool statement = after == '{' && (before == K_CLASS || before == K_STRUCT || before == ':' ||
                                          before == TK_ARROW || before == K_ENUM);
        return other || statement ? use : constructs(cls, argument_types(v, behind, c), after == '{');
    }
    if (before == K_NEW ||
        (before == ')' && v.match[start - 1] != NONE && v.match[start - 1] && v.t[v.match[start - 1] - 1] == K_NEW)) {
        return after == '[' || after == '*' ? use : constructs(cls, {}, false);
    }
    if (before == '<' && after == '>' && start > 1 && v.at(behind + 1) == '(' &&
        shared.makers.count(v.name(start - 2))) {
        constructs(cls, argument_types(v, behind + 1, c), false);
        use.likely = use.owner == NONE;
        return use;
    }
    if ((before == '(' || before == ',') && (after == ')' || after == ',')) { // SNew(SType), SAssignNew(Field, SType)
        uint32_t open = start - 1;
        for (int count = 0; v.t[open] != '(' && open && count < 40; count++) {
            open = v.t[open] == ')' || v.t[open] == ']' || v.t[open] == '>' ? open : open - 1;
            if (v.t[open] == ')' || v.t[open] == ']' || v.t[open] == '>') {
                return use;
            }
        }
        uint32_t maker = open ? v.name(open - 1) : uint32_t(NONE);
        bool made =
            maker != NONE && ((maker == n_make && before == '(') || (maker == n_make_and_assign && before == ','));
        return made ? constructs(cls, {}, false) : use;
    }
    while (v.at(behind) == K_CONST) {
        behind++;
    }
    if (in_macro) { // only "FType Name(1)" at the start of a statement is clear without the place of the call
        uint32_t first = start;
        while (first && v.t[first - 1] >= K_CONST && v.t[first - 1] <= K_REGISTER) {
            first--;
        }
        before = first ? v.t[first - 1] : uint16_t(0);
        bool starts = before == ';' || before == '{' || before == '}' || before == ')' ||
                      (first && b.origin[first - 1] == ix.decls[b.symbol].name_token);
        uint16_t open = v.is_name(behind) ? v.at(behind + 1) : uint16_t(0);
        bool built = starts && ((open == '(' && v.at(behind + 2) != ')') || open == '{');
        return built ? constructs(cls, argument_types(v, behind + 1, c), open == '{') : use;
    }
    if (!declares_object(v, behind)) {
        return use;
    }
    for (uint32_t k = start; k-- > 0 && (v.t[k] >= K_CONST && v.t[k] <= K_REGISTER);) {
        if (v.t[k] == K_EXTERN) {
            return use;
        }
    }
    after = v.at(behind + 1);
    if (after == '(' || after == '{') {
        bool function = after == '(' && v.at(behind + 2) == ')'; // FType Name();
        return function ? use : constructs(cls, argument_types(v, behind + 1, c), after == '{');
    }
    if (after == '=') {
        Type value = expression(v, behind + 2, v.count, c, next);
        bool same = is_object(value) && same_class(value.symbol, cls.symbol);
        if (value.kind == T_UNKNOWN || (same && value.ref != LVALUE_REF)) {
            return use; // the value is built in place
        }
        return constructs(cls, {value}, false);
    }
    return after == ';' || after == ',' || after == '[' || after == TK_END ? constructs(cls, {}, false) : use;
}

} // namespace refs
