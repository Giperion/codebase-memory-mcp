// The C interface: checks the question, asks the engine, and turns numbers into text for the part that is listed.
#include "refs/refs.h"

#include "refs/refs_data.h"
#include "refs/refs_engine.h"
#include "refs/refs_place.h"
#include "refs/refs_source.h"

extern "C" {
#include "names/name_text.h"
}

#include <algorithm>
#include <deque>
#include <malloc.h>
#include <map>
#include <new>

using namespace refs;

struct cbm_refs {
    RefIndex index;
    std::unique_ptr<Engine> engine;
    SRWLOCK lock = SRWLOCK_INIT;
    bool broken = false;
};

namespace {

// Everything that an answer points to.
struct Memory {
    std::deque<std::string> texts;
    std::deque<cbm_ref_symbol_t> symbols;
    std::unordered_map<uint32_t, const cbm_ref_symbol_t *> known;              // by number
    std::map<std::pair<uint32_t, uint32_t>, const cbm_ref_symbol_t *> members; // by number and class
    std::vector<cbm_ref_target_t> targets;
    std::vector<cbm_ref_hit_t> hits;
    std::vector<cbm_ref_reason_t> reasons;
    std::string reason;
};

const char *const reason_texts[WHY_COUNT] = {"",
                                             "depends on a template parameter",
                                             "a type outside of the index",
                                             "an object that was not found",
                                             "the class has no such member",
                                             "the result type of a call is unknown",
                                             "an expression that is not understood",
                                             "several candidates",
                                             "nothing of this name is visible",
                                             "given up: too much work",
                                             "a preprocessor branch with unbalanced brackets",
                                             "the source has changed since it was indexed"};

class Question {
  public:
    Question(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out)
        : ix(refs->index), engine(*refs->engine), query(query), out(out), memory(new Memory) {
        out->memory = memory;
        engine.begin_question();
        find_files(query->path_prefix, limits.first_file, limits.end_file);
        limits.uses = query->uses ? query->uses | 1u << CBM_REF_UNKNOWN : ~0u;
        limits.keep_unresolved = !query->no_unresolved;
        limits.stop_at = query->time_limit_ms > 0 ? Limits::now() + query->time_limit_ms : 0;
        limits.cancelled = query->cancelled;
        if (query->memory_limit_mb) {
            limits.most_memory = size_t(std::max(query->memory_limit_mb, 0)) << 20;
        }
        find_targets();
    }
    void uses(bool calls_only);
    void callees();
    void overrides(bool up);
    void derived();
    void chain(int levels, bool down);
    void finish();

  private:
    const RefIndex &ix;
    Engine &engine;
    const cbm_ref_query_t *query;
    cbm_ref_result_t *out;
    Memory *memory;
    Limits limits;
    std::vector<Target> targets;
    uint64_t limited = 0, signs = 0, changed = 0; // places
    uint64_t unknown_aliases = 0, unknown_created = 0, operators = 0;
    uint64_t handed_classes = 0, of_class = 0;
    uint64_t why[WHY_COUNT] = {};
    bool stopped = false, bases_unsure = false, aliases_left = false;

    void find_targets();
    void find_files(const char *prefix, uint32_t &first, uint32_t &end) const {
        if (!ni_files_below(ix.index, prefix, &first, &end)) {
            throw std::bad_alloc();
        }
    }
    void incomplete(const std::string &why);
    void explain_gaps();
    const char *keep(std::string text);
    const cbm_ref_symbol_t *symbol(uint32_t number);
    const cbm_ref_symbol_t *member(uint32_t number, uint32_t owner);
    const cbm_ref_symbol_t *made_symbol(const Use &use);
    cbm_ref_hit_t to_hit(const Place &place);
    void list(const std::vector<Place> &places);
    void read_sources(const std::vector<Place> &places);
    void count(const Answer &answer);

    struct Node { // of a chain
        Place place;
        uint32_t symbol; // NONE: file level
        int level, next, places;
        bool ends = false; // no function: nobody calls it
    };
    // By level, and the targets themselves in front: scope, name and "is it a macro?" -> number of the node, or -1.
    typedef std::map<std::pair<uint64_t, bool>, int> Seen;
    std::vector<Node> nodes;
    static std::pair<uint64_t, bool> key_of(const ni_decl_t &d) {
        return {uint64_t(d.scope) << 32 | d.name, d.kind == CBM_SYM_MACRO};
    }
    void add_node(Seen &seen, uint32_t symbol, const Place &place, int level, int next, bool ends = false);
    void add_callers(Seen &seen, const std::vector<int> &from, int level);
    void add_callees(Seen &seen, const std::vector<int> &from, int level);
};

const char *Question::keep(std::string text) {
    memory->texts.push_back(std::move(text));
    return memory->texts.back().c_str();
}

const cbm_ref_symbol_t *Question::symbol(uint32_t number) {
    if (number == NONE) {
        return nullptr;
    }
    const cbm_ref_symbol_t *&known = memory->known[number];
    if (!known) {
        const ni_decl_t &d = ix.decls[number];
        memory->symbols.push_back({keep(std::string(ix.name(d.name))), keep(ix.scope_text(d.shown)),
                                   keep(ix.path(d.file)), d.line, d.end_line, d.flags, d.kind});
        known = &memory->symbols.back();
    }
    return known;
}

// FString::Len(), though the source says UE_STRING_CLASS::Len(): several classes share that text.
const cbm_ref_symbol_t *Question::member(uint32_t number, uint32_t owner) {
    if (number == NONE || owner == NONE || engine.resolver().real_class(owner) == owner) {
        return symbol(number);
    }
    const cbm_ref_symbol_t *&known = memory->members[{number, owner}];
    if (!known) {
        cbm_ref_symbol_t s = *symbol(number);
        s.scope = keep(ix.full_name(owner));
        s.name = ix.decls[number].name == ix.decls[engine.resolver().real_class(owner)].name
                     ? keep(std::string(ix.name(ix.decls[owner].name))) // a constructor
                     : s.name;
        memory->symbols.push_back(s);
        known = &memory->symbols.back();
    }
    return known;
}

// StaticClass(), or a member that a macro in the class declares.
const cbm_ref_symbol_t *Question::made_symbol(const Use &use) {
    if (use.made == NONE || use.owner == NONE) {
        return nullptr;
    }
    const ni_decl_t &d = ix.decls[use.owner];
    uint8_t kind = use.kind == USE_CALL || use.kind == USE_FUNCTION ? CBM_SYM_METHOD
                   : use.kind == USE_TYPE                           ? CBM_SYM_ALIAS
                                                                    : CBM_SYM_FIELD;
    memory->symbols.push_back({keep(std::string(ix.name(use.made))), keep(ix.full_name(use.owner)),
                               keep(ix.path(d.file)), d.line, d.line, CBM_SYMF_VIA_MACRO, kind});
    return &memory->symbols.back();
}

void Question::find_targets() {
    uint32_t first, end;
    find_files(query->declared_in, first, end);
    if (query->declared_at) { // Spirv.hpp, not Spirv.hpp11
        first = query->declared_in ? ix.find_file(query->declared_in) : uint32_t(NONE);
        end = first == NONE ? first : first + 1;
    }
    if (query->symbol) {
        targets = engine.targets_of(*query->symbol);
    } else {
        targets = engine.find(query->name ? query->name : "", {query->kinds, first, end, query->declared_at});
    }
    if (engine.classes_without && !targets.empty()) {
        incomplete("another class of this name has no such operator in the sources: a macro may write it");
    }
    if (query->only_target > 0) {
        size_t number = size_t(query->only_target) - 1;
        targets = number < targets.size() ? std::vector<Target>{targets[number]} : std::vector<Target>();
    }
    for (const Target &t : targets) {
        bases_unsure |= !t.sure;
        uint32_t best = t.symbols[0];
        for (uint32_t s : t.symbols) {
            auto rank = [&](uint32_t x) {
                const ni_decl_t &d = ix.decls[x];
                bool aside = (ix.file_marks[d.file] & FILE_ASIDE) || (ix.files[d.file].flags & CBM_FILEF_THIRD_PARTY);
                return ((d.flags & CBM_SYMF_FORWARD) ? 0 : 16) +
                       (d.kind == CBM_SYM_TEST ? 0 : 8) + // a method that has its name from a test of the fixture
                       (aside ? 0 : 4) + ((d.flags & CBM_SYMF_DEFINITION) ? 2 : 0) +
                       ((ix.file_marks[d.file] & FILE_OTHER_PLATFORM) ? 0 : 1);
            };
            best = rank(s) > rank(best) ? s : best;
        }
        Use made; // the class has no such function in the sources
        made.kind = USE_CALL;
        made.made = t.name;
        made.owner = best;
        memory->targets.push_back({*(t.generated ? made_symbol(made) : member(best, t.as_class)), int(t.symbols.size()),
                                   t.is_virtual, t.as_class != NONE || t.generated, 0, 0, -1});
    }
    for (size_t i = 0; i < targets.size(); i++) {
        const Target &t = targets[i];
        if (!t.is_constructor) {
            continue;
        }
        const ni_decl_t &d = ix.decls[t.symbols[0]]; // several classes can have the scope
        uint32_t cls = d.parent != NONE ? d.parent : engine.resolver().class_of_scope(t.scope, d.file);
        for (size_t k = 0; k < targets.size() && cls != NONE; k++) {
            const std::vector<uint32_t> &all = targets[k].symbols;
            if (!targets[k].is_function && std::find(all.begin(), all.end(), cls) != all.end()) {
                memory->targets[i].class_target = int(k);
            }
        }
    }
}

// ---- gaps ----

void Question::incomplete(const std::string &why) {
    memory->reason += (memory->reason.empty() ? "" : "; ") + why;
}

// Of thousands of places some take too much work or not, depending on what was asked before: no digits that would
// change with the next question.
static std::string about(uint64_t n) {
    enum { EXACT = 1000 };
    uint64_t unit = 1;
    while (n / unit >= EXACT / 10) {
        unit *= 10;
    }
    return n < EXACT ? std::to_string(n) : "about " + std::to_string((n + unit / 2) / unit * unit);
}

// What this way of asking cannot find at all.
void Question::explain_gaps() {
    bool operators = false, conversions = false, constructors = false, destructors = false, macros = false;
    for (const Target &t : targets) {
        macros |= t.is_macro;
        operators |= t.is_operator;
        conversions |= t.is_function && !t.is_operator && ix.name(t.name).starts_with("operator ");
        constructors |= t.is_constructor || (limits.calls_only && !t.is_macro && !t.generated &&
                                             is_class_kind(ix.decls[t.symbols[0]].kind));
        destructors |= t.is_destructor;
    }
    if (macros && engine.is_keyword(targets[0].name)) { // all have the same
        incomplete("the language has a word of this name: where the macro is meant instead is not looked for");
    }
    if (operators) {
        incomplete("operator signs in the bodies of macros are not looked at");
    }
    if (conversions) {
        incomplete("implicit conversions are not found");
    }
    if (constructors) {
        incomplete(
            "constructors that run where neither the type nor the member is named (implicit conversions, copies, "
            "members and bases missing in the list of a constructor), or where only an alias within a template names "
            "the type, or where a function template makes one other than by its name, as from T::StaticClass(), are "
            "not "
            "found");
    }
    if (destructors) {
        incomplete("destructors run mostly without being named, such places are not found");
    }
}

void Question::finish() {
    if (ix.truncated_files) {
        incomplete(std::to_string(ix.truncated_files) + " files have too many names and are not fully indexed");
    }
    if (limited) {
        incomplete(about(limited) + " places were given up: too much work");
    }
    if (signs) {
        incomplete(about(signs) + " places with this operator sign have operands of unknown type");
    }
    if (changed) {
        incomplete(std::to_string(changed) + " places are in files that have changed since they were indexed");
    }
    if (aliases_left) {
        incomplete("too many classes to look for the other names that third-party code gives them");
    }
    if (unknown_aliases) {
        incomplete(std::to_string(unknown_aliases) + " aliases may be other names of the class: too much work");
    }
    if (unknown_created) {
        std::string macros;
        for (const cbm_refs_creator_t *c = cbm_refs_creators; c->name; c++) {
            macros += (macros.empty() ? "" : ", ") + std::string(c->name);
        }
        incomplete(about(unknown_created) + " places of " + macros +
                   " may call it, too: their class could not be worked out");
    }
    if (of_class) {
        incomplete(about(of_class) + (of_class == 1 ? " more place makes" : " more places make") +
                   " an object of the class, and which constructor runs there is not known: ask for the class");
    }
    if (handed_classes) {
        incomplete(about(handed_classes) + " places hand the class to a function template that may make an object of "
                                           "it, as x.Add<T>(), and which function that is could not be worked out");
    }
    if (bases_unsure) {
        incomplete("the base classes of some classes could not be worked out: too much work");
    }
    if (stopped) {
        incomplete("stopped before the end: the time is up, or it was cancelled");
    }
    if (engine.was_crowded()) {
        incomplete("stopped before the end: it took too much memory");
    }
    out->targets = memory->targets.data();
    out->target_count = int(memory->targets.size());
    for (int i = 0; i < WHY_COUNT; i++) {
        if (why[i]) {
            memory->reasons.push_back({reason_texts[i], why[i]});
        }
    }
    std::stable_sort(memory->reasons.begin(), memory->reasons.end(),
                     [](const cbm_ref_reason_t &a, const cbm_ref_reason_t &b) { return a.places > b.places; });
    out->reasons = memory->reasons.empty() ? nullptr : memory->reasons.data();
    out->reason_count = int(memory->reasons.size());
    out->hits = memory->hits.data();
    out->count = int(memory->hits.size());
    out->incomplete = !memory->reason.empty();
    out->incomplete_reason = out->incomplete ? memory->reason.c_str() : nullptr;
}

// ---- hits ----

cbm_ref_hit_t Question::to_hit(const Place &p) {
    cbm_ref_hit_t hit = {};
    hit.path = keep(ix.path(p.file));
    hit.line = ix.line_of(p.file, p.token);
    hit.around = symbol(p.around);
    hit.to = p.use.symbol != NONE ? member(p.use.symbol, p.use.owner) : made_symbol(p.use);
    hit.reason = p.certainty == CBM_REF_UNRESOLVED ? reason_texts[p.use.why] : nullptr;
    hit.target = p.target;
    hit.use = uint8_t(use_of(p.use));
    hit.certainty = uint8_t(p.certainty);
    hit.called = p.use.called;
    hit.written = engine.is_written(p);
    hit.likely = p.use.likely;
    hit.next = -1;
    return hit;
}

void Question::list(const std::vector<Place> &places) {
    size_t from = std::min(places.size(), size_t(std::max(query->offset, 0)));
    size_t to = std::min(places.size(), from + size_t(std::max(query->limit, 0)));
    std::vector<Place> listed(places.begin() + ptrdiff_t(from), places.begin() + ptrdiff_t(to));
    for (const Place &p : listed) {
        memory->hits.push_back(to_hit(p));
    }
    if (query->source) {
        read_sources(listed);
    }
}

void Question::read_sources(const std::vector<Place> &places) {
    struct Found {
        uint32_t column = 0, units = 0, length = 0, indent = 0;
        std::string text;
    };
    auto read_place = [](const SourceText &source, uint32_t token) {
        const char *at = source.at(token), *line = at, *end = at;
        while (line > source.begin() && line[-1] != '\n') {
            line--;
        }
        while (end < source.end() && cbm_text_is_word(*end)) {
            end++;
        }
        size_t indent, length;
        const char *text = cbm_text_trimmed_line(source.begin(), size_t(source.end() - source.begin()),
                                                 size_t(at - source.begin()), &indent, &length);
        return Found{uint32_t(at - line) + 1, cbm_text_units(line, size_t(at - line)) + 1,
                     std::max(cbm_text_units(at, size_t(end - at)), 1u), uint32_t(indent), std::string(text, length)};
    };
    std::map<uint32_t, std::vector<size_t>> by_file;
    for (size_t i = 0; i < places.size(); i++) {
        by_file[places[i].file].push_back(i);
    }
    std::vector<std::pair<uint32_t, std::vector<size_t>>> files(by_file.begin(), by_file.end());
    std::vector<Found> found(places.size());
    engine.parallel(files.size(), 4, [&](size_t from, size_t to, int) {
        SourceText source;
        for (size_t i = from; i < to; i++) {
            if (!source.load(ix, files[i].first)) {
                continue;
            }
            for (size_t place : files[i].second) {
                found[place] = read_place(source, places[place].token);
            }
        }
    });
    for (size_t i = 0; i < places.size(); i++) {
        memory->hits[i].column = found[i].column;
        memory->hits[i].column_utf16 = found[i].units;
        memory->hits[i].length_utf16 = found[i].length;
        memory->hits[i].indent = found[i].indent;
        memory->hits[i].text = found[i].column ? keep(std::move(found[i].text)) : nullptr;
    }
}

void Question::count(const Answer &answer) {
    for (int i = 0; i < CBM_REF_CERTAINTY_COUNT; i++) {
        out->by_certainty[i] += answer.by_certainty[i];
    }
    for (int i = 0; i < WHY_COUNT; i++) {
        why[i] += answer.why[i];
    }
    out->likely += answer.likely;
    out->left_out += answer.left_out;
    out->unlikely += answer.unlikely;
    out->other += answer.other.all;
    out->own += answer.other.own;
    out->in_text += answer.other.in_text;
    out->annotation += answer.other.annotation;
    out->local += answer.other.local;
    out->made += answer.other.made;
    out->files += answer.files;
    limited += answer.limited;
    signs += answer.signs;
    changed += answer.changed;
    unknown_aliases = std::max(unknown_aliases, answer.unknown_aliases);
    unknown_created = std::max(unknown_created, answer.unknown_created);
    handed_classes += answer.handed_classes;
    of_class += answer.of_class;
    aliases_left |= answer.aliases_left;
    stopped |= answer.stopped;
}

// ---- the questions ----

void Question::uses(bool calls_only) {
    limits.calls_only = calls_only;
    limits.signs = true;
    limits.writes_only = query->writes && !calls_only;
    limits.likely_last = query->likely_last;
    Answer answer = engine.uses(targets, limits);
    count(answer);
    for (uint64_t n : answer.by_certainty) {
        out->total += n;
    }
    for (const Place &p : answer.places) {
        if (p.target >= 0) {
            memory->targets[size_t(p.target)].places++;
            memory->targets[size_t(p.target)].likely += p.use.likely;
            out->likely_through_base += p.use.likely && p.certainty == CBM_REF_THROUGH_BASE;
        }
    }
    // To tell the targets apart the class of a function was enough; those that are listed get their overload.
    Resolver &r = engine.resolver();
    Body body;
    size_t from = size_t(std::max(query->offset, 0)), to = from + size_t(std::max(query->limit, 0));
    r.any_overload = false;
    for (size_t i = from; i < to && i < answer.places.size(); i++) {
        Place &p = answer.places[i];
        bool is_name = ix.tokens[ix.files[p.file].tokens + p.token] >= CBM_FIRST_NAME && !p.use.generated;
        if (is_name && (p.use.kind == USE_CALL || p.use.kind == USE_FUNCTION || p.use.kind == USE_CONSTRUCT)) {
            r.load(p.file, p.token, p.around, body);
            Use exact = r.resolve(body, p.token);
            exact = exact.kind == USE_TYPE && p.use.kind == USE_CALL ? r.resolve_created(body, p.token) : exact;
            if (exact.decided && exact.kind == p.use.kind && exact.symbol != NONE) {
                p.use.symbol = exact.symbol;
            }
        }
    }
    list(answer.places);
    explain_gaps();
    uint32_t values;
    bool by_position = false, unknown_place = false;
    for (const Target &t : calls_only ? std::vector<Target>() : targets) {
        by_position |= engine.fills_by_position(t, values, &unknown_place);
    }
    if (by_position && !limits.writes_only) {
        incomplete("values that a list gives it by its position, as in T{1, 2}, are only found by relation=writes");
    }
    if (unknown_place) {
        incomplete(
            "a list as {1, 2} may give it its value: its place among the fields of the class could not be worked "
            "out, as it stands in a branch of the preprocessor that is switched off, or a macro makes the class");
    }
    if (limits.writes_only) {
        std::string hidden;
        if (answer.handed) {
            hidden = std::to_string(answer.handed) +
                     " places hand it to a reference, a pointer or a function that may change it";
        }
        if (answer.inside) {
            hidden += (hidden.empty() ? "" : ", ") + std::to_string(answer.inside) +
                      " change a member of it or call a function that may";
        }
        if (answer.unknown_lists) {
            incomplete(std::to_string(answer.unknown_lists) +
                       " lists as {1, 2} may give it a value by its position: their type could not be worked out");
        }
        incomplete((hidden.empty() ? "" : hidden + " (relation=uses lists them among all others); ") +
                   "not found: a copy of the whole object, " +
                   (by_position ? "values that a template hands on, as Emplace(1, 2) does, " : "") +
                   "and what loads or replicates it");
    }
}

void Question::callees() {
    limits.calls_only = !query->uses;
    limits.signs = true;
    std::vector<Place> places;
    for (const Target &t : targets) {
        for (uint32_t s : t.symbols) {
            const ni_decl_t &d = ix.decls[s];
            if (is_function_kind(d.kind) && d.file >= limits.first_file && d.file < limits.end_file) {
                std::vector<Place> own = engine.uses_in(s, limits);
                places.insert(places.end(), own.begin(), own.end());
                out->files++;
            }
        }
    }
    uint64_t unknown_signs = 0;
    std::erase_if(places, [&](const Place &p) {
        bool unknown = p.certainty == CBM_REF_UNRESOLVED;
        unknown_signs += p.use.sign && unknown;
        out->left_out += p.use.sign && !unknown && !query->operators;
        return p.use.sign && (unknown || !query->operators);
    });
    for (const Place &p : places) {
        out->by_certainty[p.certainty]++;
        out->likely += p.certainty != CBM_REF_UNRESOLVED && p.use.likely;
        why[p.use.why] += p.certainty == CBM_REF_UNRESOLVED;
        limited += p.use.limited;
    }
    if (query->no_unresolved) {
        places.erase(std::remove_if(places.begin(), places.end(),
                                    [](const Place &p) { return p.certainty == CBM_REF_UNRESOLVED; }),
                     places.end());
    }
    out->total = out->by_certainty[CBM_REF_EXACT] + out->by_certainty[CBM_REF_UNRESOLVED];
    stopped |= limits.is_over();
    list(places);
    if (unknown_signs) {
        incomplete(std::to_string(unknown_signs) + " operator signs have operands of unknown type");
    }
    if (out->left_out) {
        incomplete(std::to_string(out->left_out) + " calls of operators are left out");
    }
    incomplete("destructors, and constructors that run where neither the type nor the member is named, are not listed");
}

// The classes that name one of the targets in the list of their bases: those are among its uses.
void Question::derived() {
    Limits types = limits;
    types.uses = 1u << CBM_REF_TYPE;
    types.keep_unresolved = false;
    Answer answer = engine.uses(targets, types);
    stopped |= answer.stopped;
    changed += answer.changed;
    limited += answer.limited;
    Resolver &r = engine.resolver();
    std::vector<Place> places;
    std::unordered_set<uint32_t> seen;
    for (const Place &p : answer.places) {
        if (p.around == NONE || p.target < 0 || !ix.is_class(ix.decls[p.around]) || p.around == p.use.symbol) {
            continue;
        }
        const ni_decl_t &d = ix.decls[p.around];
        if (p.token <= d.name_token || (d.body_token != NONE && p.token >= d.body_token)) {
            continue;
        }
        bool is_base = false; // not only an argument, as in "TBase<A>"
        r.try_hard([&] {
            const std::vector<Type> &all = r.bases(p.around);
            is_base = std::any_of(all.begin(), all.end(), [&](const Type &t) {
                return t.kind == T_CLASS && r.same_class(t.symbol, targets[size_t(p.target)].symbols[0]);
            });
        });
        if (is_base && seen.insert(p.around).second) {
            Place found = {d.file, d.name_token, p.around, p.target, CBM_REF_EXACT, {}};
            found.use.symbol = p.around;
            found.use.likely = p.use.likely;
            places.push_back(found);
            out->likely += p.use.likely;
        }
    }
    std::stable_sort(places.begin(), places.end(), [](const Place &a, const Place &b) {
        return a.file != b.file ? a.file < b.file : a.token < b.token;
    });
    out->total = out->by_certainty[CBM_REF_EXACT] = places.size();
    list(places);
    for (cbm_ref_hit_t &hit : memory->hits) {
        hit.use = CBM_REF_OVERRIDE;
    }
    incomplete("classes that name the base class by an alias are not found");
}

void Question::overrides(bool up) {
    if (!up && !targets.empty() && !targets[0].is_function && !targets[0].is_macro && !targets[0].generated &&
        ix.is_class(ix.decls[targets[0].symbols[0]])) {
        derived();
        return;
    }
    std::vector<Place> places;
    bool complete = true;
    std::vector<uint32_t> unknown; // classes
    for (size_t i = 0; i < targets.size(); i++) {
        std::vector<std::pair<uint32_t, uint32_t>> found; // function, class
        complete &= up ? engine.overridden(targets[i], found) : engine.overriders(targets[i], found, limits, unknown);
        for (auto &f : found) {
            const ni_decl_t &d = ix.decls[f.first];
            if (d.file < limits.first_file || d.file >= limits.end_file) {
                continue;
            }
            Place p = {d.file, d.name_token, f.second, int(i), CBM_REF_EXACT, {}};
            p.use.symbol = f.first;
            places.push_back(p);
        }
    }
    if (!up) {
        std::stable_sort(places.begin(), places.end(), [](const Place &a, const Place &b) {
            return a.file != b.file ? a.file < b.file : a.token < b.token;
        });
    }
    out->total = out->by_certainty[CBM_REF_EXACT] = places.size();
    stopped |= limits.is_over();
    list(places);
    for (cbm_ref_hit_t &hit : memory->hits) {
        hit.use = CBM_REF_OVERRIDE;
    }
    bases_unsure |= !complete && !stopped;
    std::sort(unknown.begin(), unknown.end());
    size_t classes = size_t(std::unique(unknown.begin(), unknown.end()) - unknown.begin());
    if (classes) {
        incomplete(std::to_string(classes) +
                   (classes == 1 ? " class with such a function has" : " classes with such a function have") +
                   " a base class that is not in the index, and may override it, too");
    }
}

// ---- chains ----

void Question::add_node(Seen &seen, uint32_t s, const Place &place, int level, int next, bool ends) {
    enum : uint64_t { FILE_LEVEL = 1ull << 63 };
    auto key = s == NONE ? std::pair<uint64_t, bool>(FILE_LEVEL | place.file, false) : key_of(ix.decls[s]);
    auto it = seen.emplace(key, int(nodes.size()));
    if (it.second) {
        nodes.push_back({place, s, level, next, 1, ends});
    } else if (it.first->second >= 0 && nodes[size_t(it.first->second)].level == level) {
        nodes[size_t(it.first->second)].places++;
    } else {
        out->again++;
    }
}

static bool calls(const Use &use) {
    return use.kind == USE_CALL || use.kind == USE_CONSTRUCT || use.kind == USE_FUNCTION ||
           (use.kind == USE_MACRO && use.called);
}

void Question::add_callers(Seen &seen, const std::vector<int> &from, int level) {
    std::map<uint32_t, std::pair<std::vector<Target>, std::vector<int>>> by_name; // targets with one name, their nodes
    for (int node : from) {
        std::vector<Target> asked =
            node < 0 ? targets : std::vector<Target>{engine.near_target(nodes[size_t(node)].symbol, NONE)};
        for (Target &t : asked) {
            bases_unsure |= !t.sure;
            auto &same = by_name[t.name];
            same.first.push_back(std::move(t));
            same.second.push_back(node);
        }
    }
    Limits all = limits;
    all.uses = 1u << CBM_REF_CALL | 1u << CBM_REF_CONSTRUCT | 1u << CBM_REF_NAMED | 1u << CBM_REF_MACRO |
               1u << CBM_REF_UNKNOWN;
    all.keep_unresolved = false;
    all.signs = level == 1; // each operator takes a look at all files
    for (auto &n : by_name) {
        operators += level > 1 && n.second.first[0].is_operator;
    }
    for (auto &n : by_name) {
        Answer answer = engine.uses(n.second.first, all);
        count(answer);
        for (const Place &p : answer.places) {
            if (!calls(p.use)) {
                continue;
            }
            uint8_t kind = p.around == NONE ? 0 : ix.decls[p.around].kind; // who uses a macro calls it, too
            bool goes_on = is_function_kind(kind) || kind == CBM_SYM_MACRO;
            add_node(seen, p.around, p, level, n.second.second[size_t(p.target)], !goes_on);
        }
    }
}

void Question::add_callees(Seen &seen, const std::vector<int> &from, int level) {
    for (int node : from) {
        const Node *n = node < 0 ? nullptr : &nodes[size_t(node)];
        std::vector<Target> asked = n ? std::vector<Target>{engine.near_target(n->symbol, n->place.file)} : targets;
        for (const Target &t : asked) {
            for (uint32_t s : t.symbols) {
                for (const Place &p : engine.uses_in(s, limits)) {
                    out->by_certainty[p.certainty] += p.certainty != CBM_REF_UNRESOLVED || p.use.called;
                    limited += p.use.limited;
                    if (calls(p.use) && p.use.symbol != NONE && is_function_kind(ix.decls[p.use.symbol].kind)) {
                        add_node(seen, p.use.symbol, p, level, node);
                    }
                }
            }
        }
    }
}

void Question::chain(int levels, bool down) {
    enum { MOST = 300 };
    size_t most = query->most_per_level > 0 ? size_t(query->most_per_level) : size_t(MOST);
    Seen seen;
    for (const Target &t : targets) {
        seen.emplace(key_of(ix.decls[t.symbols[0]]), -1);
    }
    std::vector<int> from = {-1};
    for (int level = 1; level <= levels && !from.empty() && !targets.empty(); level++) {
        size_t before = nodes.size();
        down ? add_callees(seen, from, level) : add_callers(seen, from, level);
        from.clear();
        size_t functions = 0;
        for (size_t i = before; i < nodes.size(); i++) {
            functions += !nodes[i].ends;
            if (!nodes[i].ends && from.size() < most) {
                from.push_back(int(i));
            }
        }
        if (functions > most && level < levels) {
            incomplete("only " + std::to_string(most) + " of the " + std::to_string(functions) +
                       " functions of level " + std::to_string(level) + " were followed");
        }
        if ((stopped |= limits.is_over())) {
            break;
        }
    }
    std::vector<Place> places;
    for (const Node &n : nodes) {
        places.push_back(n.place);
    }
    out->total = nodes.size();
    list(places);
    for (size_t i = 0; i < memory->hits.size(); i++) {
        const Node &n = nodes[size_t(std::max(query->offset, 0)) + i];
        memory->hits[i].level = n.level;
        memory->hits[i].next = n.next;
        memory->hits[i].places = n.places;
        memory->hits[i].target = -1;
    }
    explain_gaps();
    if (operators) {
        incomplete("who calls " + std::to_string(operators) + " operators on the way was not looked for");
    }
    if (down) {
        incomplete("calls of operators are not followed");
    }
}

// ---- protection ----

enum What { TARGETS, USES, CALLERS, CALLEES, OVERRIDERS, OVERRIDDEN, CHAIN_UP, CHAIN_DOWN };

struct Call {
    cbm_refs_t *refs;
    const cbm_ref_query_t *query;
    cbm_ref_result_t *out;
    What what;
    int levels;
};

void answer(const Call &c) {
    Question q(c.refs, c.query, c.out);
    switch (c.what) {
    case USES:
    case CALLERS:
        q.uses(c.what == CALLERS);
        break;
    case CALLEES:
        q.callees();
        break;
    case OVERRIDERS:
    case OVERRIDDEN:
        q.overrides(c.what == OVERRIDDEN);
        break;
    case CHAIN_UP:
    case CHAIN_DOWN:
        q.chain(c.levels, c.what == CHAIN_DOWN);
        break;
    default:
        break;
    }
    q.finish();
}

bool run_caught(cbm_refs_t *refs, const std::function<void()> &run) {
    try {
        run();
        return true;
    } catch (const std::bad_alloc &) {
        return false;
    } catch (...) {
        refs->broken = true;
        return false;
    }
}

// Source text can have any shape: if one breaks the resolver, the program must live on.
bool run_guarded(cbm_refs_t *refs, const std::function<void()> &run, void **memory) {
    unsigned long code = 0;
    __try {
        return run_caught(refs, run);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        code = GetExceptionCode();
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        _resetstkoflw();
    }
    refs->broken = true;
    *memory = nullptr; // it may be damaged: leaked on purpose
    return false;
}

bool ask(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out, What what, int levels = 0) {
    *out = cbm_ref_result_t();
    if (!refs || !query) {
        return false;
    }
    Call c = {refs, query, out, what, levels};
    AcquireSRWLockExclusive(&refs->lock);
    bool done = !refs->broken && run_guarded(refs, [&] { answer(c); }, &out->memory);
    ReleaseSRWLockExclusive(&refs->lock);
    if (!done) {
        cbm_ref_result_free(out);
    }
    return done;
}

} // namespace

// ---- public ----

cbm_refs_t *cbm_refs_open(const char *index_path, int threads, const char **why) {
    const char *ignored;
    why = why ? why : &ignored;
    *why = nullptr;
    try {
        auto refs = std::make_unique<cbm_refs>();
        if (!index_path || !refs->index.open(index_path, why)) {
            return nullptr;
        }
        refs->engine = std::make_unique<Engine>(refs->index, threads);
        return refs.release();
    } catch (...) {
        *why = "out of memory";
        return nullptr;
    }
}

void cbm_refs_close(cbm_refs_t *refs) {
    if (refs && refs->broken) {
        (void)refs->engine.release(); // as above
    }
    delete refs;
}

bool cbm_refs_targets(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, TARGETS);
}
bool cbm_refs_uses(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, USES);
}
bool cbm_refs_callers(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, CALLERS);
}
bool cbm_refs_callees(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, CALLEES);
}
bool cbm_refs_overriders(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, OVERRIDERS);
}
bool cbm_refs_overridden(cbm_refs_t *refs, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    return ask(refs, query, out, OVERRIDDEN);
}
bool cbm_refs_chain(cbm_refs_t *refs, const cbm_ref_query_t *query, int levels, bool down, cbm_ref_result_t *out) {
    return ask(refs, query, out, down ? CHAIN_DOWN : CHAIN_UP, levels);
}

bool cbm_refs_meaning(cbm_refs_t *refs, const cbm_ref_place_t *place, cbm_ref_meaning_t *out, const char **why) {
    *out = cbm_ref_meaning_t();
    *why = nullptr;
    if (!refs || !place) {
        return false;
    }
    bool found = false;
    AcquireSRWLockExclusive(&refs->lock);
    bool done = !refs->broken &&
                run_guarded(refs, [&] { found = find_meaning(*refs->engine, *place, *out, why); }, &out->memory);
    ReleaseSRWLockExclusive(&refs->lock);
    if (!done || !found) {
        *out = cbm_ref_meaning_t();
    }
    return done && found;
}

void cbm_ref_meaning_free(cbm_ref_meaning_t *meaning) {
    free_meaning(meaning->memory);
    *meaning = cbm_ref_meaning_t();
}

void cbm_ref_result_free(cbm_ref_result_t *result) {
    delete static_cast<Memory *>(result->memory);
    *result = cbm_ref_result_t();
}

const char *cbm_ref_use_name(cbm_ref_use_t use) {
    static const char *const names[CBM_REF_USE_COUNT] = {"call",      "construct", "named",   "value",   "type",
                                                         "namespace", "macro",     "unknown", "override"};
    return unsigned(use) < CBM_REF_USE_COUNT ? names[use] : "";
}
