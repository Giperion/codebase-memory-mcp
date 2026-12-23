#include "refs/refs_engine.h"

#include "refs/refs_data.h"

extern "C" {
#include "foundation/crash_marker.h"
#include "foundation/platform.h"
#include "names/pool.h"
}

#include <algorithm>
#include <atomic>
#include <exception>
#include <malloc.h>
#include <mutex>
#include <stdexcept>

namespace refs {

// ---- threads ----

namespace {
struct Task {
    const std::function<void(size_t, size_t, int)> *run;
    size_t count, step;
    std::atomic<size_t> next{0};
    std::mutex lock;
    std::exception_ptr failure;
    std::atomic<bool> crashed{false};
};

void take_parts(Task &task, int thread) {
    try {
        for (size_t i; !task.crashed && (i = task.next.fetch_add(task.step)) < task.count;) {
            (*task.run)(i, std::min(task.count, i + task.step), thread);
        }
    } catch (...) {
        std::lock_guard<std::mutex> guard(task.lock);
        task.failure = std::current_exception();
        task.next = task.count;
    }
}
} // namespace

// Source text can have any shape: if one breaks the resolver, the program must live on. Objects of the thread are lost.
static void run_guarded(int thread, void *context) {
    Task *task = static_cast<Task *>(context);
    unsigned long code = 0;
    __try {
        take_parts(*task, thread);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        code = GetExceptionCode();
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        _resetstkoflw();
    }
    if (code) {
        task->crashed = true;
    }
}

void Engine::parallel(size_t count, size_t step, const std::function<void(size_t, size_t, int)> &run) {
    if (!count) {
        return;
    }
    Task task;
    task.run = &run;
    task.count = count;
    task.step = step;
    cbm_pool_for(int(std::min(workers.size(), (count + step - 1) / step)), 0, run_guarded, &task);
    if (task.failure) {
        std::rethrow_exception(task.failure);
    }
    if (task.crashed) {
        throw std::runtime_error("the resolver crashed");
    }
}

Engine::Engine(const RefIndex &ix, int threads) : ix(ix), shared(ix) {
    enum { MOST = 32 };
    int count = threads > 0 ? threads : cbm_default_worker_count(true);
    workers = std::vector<Worker>(size_t(std::clamp<int>(count, 1, MOST)));
    read_operators();
}

// Sorts the free functions for operators by their parameters. Nothing else may be asked before: what follows from them
// would be missing.
void Engine::read_operators() {
    enum { STEP = 64 };
    std::vector<uint32_t> found;
    for (const std::vector<Sign> &same : shared.signs) {
        for (const Sign &sign : same) {
            for (uint32_t s : ix.symbols_named(sign.name)) {
                const ni_decl_t &d = ix.decls[s];
                if (d.kind == CBM_SYM_FUNCTION && !(d.flags & CBM_SYMF_MIRROR) && (ix.file_marks[d.file] & FILE_CPP)) {
                    found.push_back(s);
                }
            }
        }
    }
    struct Keys {
        uint32_t first = NONE, second = NONE;
    };
    std::vector<Keys> keys(found.size());
    parallel(found.size(), STEP, [&](size_t from, size_t to, int thread) {
        for (size_t i = from; i < to; i++) {
            keys[i].first = resolver(thread).operator_key(found[i], 0);
            keys[i].second = resolver(thread).operator_key(found[i], 1);
        }
    });
    std::unordered_map<uint32_t, Shared::Operators> all;
    for (size_t i = 0; i < found.size(); i++) {
        Shared::Operators &same = all[ix.decls[found[i]].name];
        if (keys[i].first != Shared::KEY_NOTHING) {
            same.by_types[uint64_t(keys[i].first) << 32 | keys[i].second].push_back(found[i]);
            same.by_first[keys[i].first].push_back(found[i]);
        }
    }
    shared.operators = std::move(all);
}

Resolver &Engine::resolver(int thread) {
    Worker &w = workers[size_t(thread)];
    if (!w.resolver) {
        w.resolver = std::make_unique<Resolver>(ix, shared);
    }
    return *w.resolver;
}

// ---- uses ----

cbm_ref_use_t use_of(const Use &use) {
    switch (use.kind) {
    case USE_CALL:
        return CBM_REF_CALL;
    case USE_CONSTRUCT:
        return CBM_REF_CONSTRUCT;
    case USE_FUNCTION:
        return CBM_REF_NAMED;
    case USE_VALUE:
        return CBM_REF_VALUE;
    case USE_TYPE:
        return CBM_REF_TYPE;
    case USE_NAMESPACE:
        return CBM_REF_NAMESPACE;
    case USE_MACRO:
        return CBM_REF_MACRO;
    default:
        return CBM_REF_UNKNOWN;
    }
}

struct Engine::Asked {
    const RefIndex &ix;
    const std::vector<Target> &targets;
    std::vector<uint32_t> names; // to look for in the sources; the first is that of the targets
    int macro = -1;
    bool functions = false, destructors = false, operators = false;
    bool objects = false;                          // also constructors that nothing calls by name
    bool foreign = false;                          // some of it is third-party code
    std::unordered_map<uint64_t, int> by_scope;    // sort_key() -> target
    std::unordered_map<uint32_t, int> above, made; // scope -> target; `made`: inner scope of the class
    Asked(const RefIndex &ix, const std::vector<Target> &targets, const Limits &limits, const Resolver &r)
        : ix(ix), targets(targets), names{targets[0].name} {
        bool constructs = limits.uses >> CBM_REF_CONSTRUCT & 1;
        for (int i = 0; i < int(targets.size()); i++) {
            const Target &t = targets[size_t(i)];
            foreign |= (ix.files[ix.decls[t.symbols[0]].file].flags & CBM_FILEF_THIRD_PARTY) != 0;
            functions |= t.is_function;
            destructors |= t.is_destructor;
            operators |= t.is_operator;
            if (t.is_macro) {
                macro = i;
                continue;
            }
            objects |= constructs && t.is_constructor;
            if (!t.generated && is_class_kind(ix.decls[t.symbols[0]].kind)) {
                objects |= constructs && limits.calls_only;
                for (uint32_t s : t.symbols) {
                    made.emplace(ix.decls[r.real_class(s)].inner, i);
                }
            }
            by_scope.emplace(sort_key(t.scope, t.sort), i);
            for (uint32_t scope : t.above) {
                above.emplace(scope, i);
            }
        }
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
        if (use.symbol == NONE || (t.only_near && t.is_virtual)) {
            return true;
        }
        if (t.only_these) {
            return std::find(t.symbols.begin(), t.symbols.end(), use.symbol) != t.symbols.end();
        }
        // Two declarations of one name and scope are the same thing, if one of the files can know the other one.
        uint32_t file = ix.decls[use.symbol].file;
        return !t.only_near || std::any_of(t.symbols.begin(), t.symbols.end(), [&](uint32_t s) {
            uint32_t other = ix.decls[s].file;
            return other == file || (!t.is_macro && (r.sees(file, other) || r.sees(other, file)));
        });
    }
    // Which target is meant, or -1.
    int find(const Use &use, Resolver &r, cbm_ref_certainty_t &certainty) const {
        certainty = CBM_REF_EXACT;
        if (use.kind == USE_MACRO) {
            return macro >= 0 && belongs(targets[size_t(macro)], use, r) ? macro : -1;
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
        if (same != by_scope.end()) {
            return belongs(targets[size_t(same->second)], use, r) ? same->second : -1;
        }
        std::unordered_map<uint32_t, int>::const_iterator it;
        if (use.symbol != NONE &&
            (use.kind == USE_CONSTRUCT || Resolver::is_destructor(ix.name(ix.decls[use.symbol].name)))) {
            // asked for the class
            it = made.find(ix.decls[use.symbol].scope);
            return it == made.end() ? -1 : it->second;
        }
        certainty = CBM_REF_THROUGH_BASE;
        it = use.qualified ? above.end() : above.find(scope); // A::f() is no virtual call
        return it == above.end() ? -1 : it->second;
    }
};

void Engine::look_at_name(uint32_t file, uint32_t token, bool wrapper, const Asked &asked, const Limits &limits,
                          Worker &w, Answer &out) {
    Resolver &r = *w.resolver;
    uint32_t around = r.enclosing(file, token);
    r.load(file, token, around, w.body);
    Use use = r.resolve(w.body, token);
    uint32_t i = w.body.index_of(token);
    bool called = use.kind == USE_UNKNOWN ? i != NONE && w.body.view.at(i + 1) == '(' : use.called;
    bool wanted = (limits.uses >> use_of(use) & 1) && (called || !limits.calls_only);
    cbm_ref_certainty_t certainty = CBM_REF_UNRESOLVED;
    int target = -1;
    if (use.kind == USE_VALUE && use.symbol != NONE && ix.decls[use.symbol].name_token == token &&
        ix.decls[use.symbol].file == file && !(ix.decls[use.symbol].flags & CBM_SYMF_VIA_MACRO)) {
        // "int a, b;": a is looked at as a part of b
        use.kind = USE_NONE;
    }
    if (use.kind == USE_NONE) {
        out.other++;
        return;
    }
    if (use.kind == USE_UNKNOWN) {
        out.limited += use.limited;
        // Execute_Foo(Object, ...) has one more than Foo(...).
        if (called && asked.functions && !asked.takes(int(r.arguments(w.body.view, i + 1)) - wrapper)) {
            out.unlikely++;
            return;
        }
    } else if ((target = asked.find(use, r, certainty)) < 0) {
        out.other++;
        return;
    }
    if (limits.writes_only && certainty != CBM_REF_UNRESOLVED) {
        wanted &= is_written({file, token, around, target, certainty, use});
    }
    if (!wanted) {
        out.left_out++;
        return;
    }
    out.by_certainty[certainty]++;
    if (certainty != CBM_REF_UNRESOLVED || limits.keep_unresolved) {
        use.called = called;
        out.places.push_back({file, token, around, target, certainty, use});
    }
}

bool Engine::is_written(const Place &p) const {
    if (p.use.kind != USE_VALUE) {
        return false;
    }
    const ni_file_t &f = ix.files[p.file];
    const uint16_t *t = ix.tokens + f.tokens;
    uint32_t next = p.token + 1, first = p.token; // the row ends with a zero
    while (t[next] == '[') {
        uint32_t level = 0;
        for (; next < f.token_count; next++) {
            level += t[next] == '[';
            if (t[next] == ']' && --level == 0) {
                break;
            }
        }
        next += next < f.token_count;
    }
    if (t[next] == '=' || t[next] == TK_ASSIGN_OP || t[next] == TK_INCDEC) {
        return true;
    }
    while (first > 1 && (t[first - 1] == '.' || t[first - 1] == TK_ARROW || t[first - 1] == TK_SCOPE) &&
           (t[first - 2] >= CBM_FIRST_NAME || t[first - 2] == K_THIS)) {
        first -= 2;
    }
    if (first && t[first - 1] == TK_INCDEC) { // "++x", but not "y++ x" or "a++ + x"
        return true;
    }
    if (p.around == NONE || (t[next] != '(' && t[next] != '{') || !first ||
        (t[first - 1] != ':' && t[first - 1] != ',')) {
        return false;
    }
    const ni_decl_t &d = ix.decls[p.around]; // A::A() : x(1)
    return is_function_kind(d.kind) && d.body_token != NONE && p.token > d.name_token && p.token < d.body_token;
}

// Does a constructor run here, though nothing calls it? Also remembers members of the class: it is made where the
// constructor names them.
bool Engine::look_at_object(uint32_t file, uint32_t token, const Asked &asked, Worker &w, Answer &out) {
    Resolver &r = *w.resolver;
    uint32_t around = r.enclosing(file, token);
    if (around != NONE) {
        const ni_decl_t &d = ix.decls[around];
        if (d.kind == CBM_SYM_FIELD && d.parent != NONE && token < d.name_token) {
            w.members.push_back({ix.decls[d.parent].inner, d.name});
        } else if (is_class_kind(d.kind) && token > d.name_token && token < d.body_token) {
            w.members.push_back({d.inner, r.super_name()});
        }
    }
    r.load(file, token, around, w.body);
    Use use = r.resolve_object(w.body, token);
    out.limited += use.limited;
    cbm_ref_certainty_t certainty;
    int target = use.kind == USE_CONSTRUCT ? asked.find(use, r, certainty) : -1;
    if (target < 0) {
        return false;
    }
    out.by_certainty[CBM_REF_EXACT]++;
    out.places.push_back({file, token, around, target, CBM_REF_EXACT, use});
    return true;
}

void Engine::look_at_file(uint32_t file, const Asked &asked, const Limits &limits, Worker &w, Answer &out) {
    const ni_file_t &f = ix.files[file];
    const uint32_t *names = ix.local_names + f.names;
    cbm_test_fault("refs", ix.path(file));
    out.files++;
    for (size_t k = 0; k < asked.names.size(); k++) {
        uint32_t local = uint32_t(std::find(names, names + f.name_count, asked.names[k]) - names);
        bool other_name = k && asked.objects; // of the class: only its constructors count
        if (local == f.name_count || (other_name && !asked.foreign && w.resolver->is_stranger(file))) {
            continue; // it has a "value_type", too
        }
        uint16_t wanted = uint16_t(CBM_FIRST_NAME + local);
        w.tokens.clear();
        find_tokens(ix.tokens + f.tokens, f.token_count, wanted, wanted, w.tokens);
        for (uint32_t token : w.tokens) {
            size_t before = out.places.size();
            uint64_t other = out.other;
            if (!other_name) {
                look_at_name(file, token, k > 0, asked, limits, w, out);
            }
            if (asked.objects && out.places.size() == before && look_at_object(file, token, asked, w, out)) {
                out.other = other;
            }
        }
    }
}

// For what is no name to the scanner: "==", "FORCEINLINE". No list says which files have it.
void Engine::look_for_token(const Asked &asked, const Limits &limits, std::vector<Answer> &parts) {
    enum { FILES = 2 };
    uint16_t sign = asked.operators ? shared.sign_token(asked.names[0]) : uint16_t(0);
    uint16_t wanted = sign ? sign : shared.keyword_token(asked.names[0]);
    uint32_t end = std::min(limits.end_file, ix.head->files);
    if (!wanted || end <= limits.first_file) {
        return;
    }
    parallel(end - limits.first_file, FILES, [&](size_t from, size_t to, int thread) {
        Answer &part = parts[size_t(thread)];
        Resolver &r = resolver(thread);
        Worker &w = workers[size_t(thread)];
        for (size_t i = from; i < to; i++) {
            uint32_t file = limits.first_file + uint32_t(i);
            const ni_file_t &f = ix.files[file];
            if (!(ix.file_marks[file] & FILE_CPP) || (part.stopped |= limits.is_over())) {
                continue;
            }
            w.tokens.clear();
            find_tokens(ix.tokens + f.tokens, f.token_count, wanted, wanted, w.tokens);
            if (w.tokens.empty() || (sign && !asked.foreign && w.resolver->is_stranger(file))) {
                continue;
            }
            part.files++;
            for (uint32_t token : w.tokens) {
                uint32_t around = r.enclosing(file, token);
                Use use;
                if (sign) {
                    r.load(file, token, around, w.body);
                    use = r.resolve_sign(w.body, token, asked.names[0]);
                } else {
                    use = r.resolve_keyword(file, token, asked.names[0]);
                }
                if (use.kind == USE_UNKNOWN) {
                    (use.why == WHY_SOURCE ? part.changed : part.signs)++;
                    continue;
                }
                cbm_ref_certainty_t certainty;
                int target = use.kind == USE_NONE ? -1 : asked.find(use, r, certainty);
                if (target < 0) {
                    part.other += use.kind != USE_NONE;
                } else if ((use.called || !limits.calls_only) && (limits.uses >> use_of(use) & 1)) {
                    part.by_certainty[certainty]++;
                    part.places.push_back({file, token, around, target, certainty, use});
                } else {
                    part.left_out++;
                }
            }
        }
    });
}

// "A::A() : Field(1)": the name of the field's class does not stand there, so look_at_object() has collected the
// fields.
void Engine::look_at_members(const Asked &asked, const Limits &limits, std::vector<Answer> &parts) {
    enum { STEP = 16 };
    std::vector<Member> all;
    for (Worker &w : workers) {
        all.insert(all.end(), w.members.begin(), w.members.end());
        w.members.clear();
    }
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    parallel(all.size(), STEP, [&](size_t from, size_t to, int thread) {
        Answer &part = parts[size_t(thread)];
        Resolver &r = resolver(thread);
        Worker &w = workers[size_t(thread)];
        for (size_t i = from; i < to && !(part.stopped |= limits.is_over()); i++) {
            for (uint32_t s : ix.symbols_in(all[i].first, ix.scopes[all[i].first].name)) { // the constructors
                const ni_decl_t &d = ix.decls[s];
                if (!is_function_kind(d.kind) || d.body_token == NONE || d.file < limits.first_file ||
                    d.file >= limits.end_file || !(ix.file_marks[d.file] & FILE_CPP)) {
                    continue;
                }
                Function f = r.function(s);
                const uint16_t *tokens = ix.tokens + ix.files[d.file].tokens;
                const uint32_t *names = ix.local_names + ix.files[d.file].names;
                for (uint32_t k = f.close + 1; f.known && k < d.body_token; k++) {
                    if (tokens[k] >= CBM_FIRST_NAME && names[tokens[k] - CBM_FIRST_NAME] == all[i].second &&
                        (tokens[k + 1] == '(' || tokens[k + 1] == '{')) {
                        look_at_object(d.file, k, asked, w, part);
                    }
                }
            }
        }
    });
    for (Worker &w : workers) {
        w.members.clear();
    }
}

// ServerFoo() is written by the header tool, and in the end it calls ServerFoo_Implementation(): the declaration stands
// for the call.
void Engine::add_generated(const std::vector<Target> &targets, const Limits &limits, Answer &all) const {
    if (!(limits.uses >> CBM_REF_CALL & 1)) {
        return;
    }
    for (size_t i = 0; i < targets.size(); i++) {
        const Target &t = targets[i];
        auto add = [&](uint32_t caller, cbm_ref_certainty_t certainty) {
            if (caller == NONE) {
                return;
            }
            const ni_decl_t &d = ix.decls[caller];
            if (d.file < limits.first_file || d.file >= limits.end_file) {
                return;
            }
            Place p = {d.file, d.name_token, caller, int(i), certainty, {}};
            p.use.kind = USE_CALL;
            p.use.symbol = t.symbols[0];
            p.use.decided = p.use.called = p.use.generated = true;
            all.by_certainty[certainty]++;
            all.places.push_back(p);
        };
        add(t.generated_caller, CBM_REF_EXACT);
        if (std::string_view written = without_tail(ix.name(t.name)); !written.empty()) {
            for (uint32_t scope : t.above) {
                add(reflected(scope, written), CBM_REF_THROUGH_BASE);
            }
        }
    }
}

void Answer::add(const Answer &part) {
    places.insert(places.end(), part.places.begin(), part.places.end());
    for (int i = 0; i < CBM_REF_CERTAINTY_COUNT; i++) {
        by_certainty[i] += part.by_certainty[i];
    }
    left_out += part.left_out;
    unlikely += part.unlikely;
    other += part.other;
    files += part.files;
    limited += part.limited;
    signs += part.signs;
    changed += part.changed;
    stopped |= part.stopped;
}

Answer Engine::uses(const std::vector<Target> &targets, const Limits &limits) {
    enum { FILES = 8, FEW = 16 };
    Answer all;
    if (targets.empty()) {
        return all;
    }
    Asked asked(ix, targets, limits, resolver());
    for (const Target &t : targets) {
        if (t.wrapper != NONE) {
            asked.names.push_back(t.wrapper);
        }
        bool is_class = !t.is_macro && !t.generated && is_class_kind(ix.decls[t.symbols[0]].kind);
        uint32_t cls = !asked.objects     ? uint32_t(NONE)
                       : t.is_constructor ? resolver().class_of_scope(t.scope, NONE)
                       : is_class         ? t.symbols[0]
                                          : uint32_t(NONE);
        if (cls != NONE) {
            const std::vector<uint32_t> &more = aliases_of(cls, targets.size() <= FEW, all.unknown_aliases);
            all.aliases_left |= targets.size() > FEW;
            asked.names.insert(asked.names.end(), more.begin(), more.end());
        }
        if (t.is_constructor && t.as_class != NONE) { // FString, whose text says UE_STRING_CLASS
            asked.names.push_back(ix.decls[t.as_class].name);
        }
    }
    if (asked.destructors) { // p->~FFoo(): '~' is a token of its own
        uint32_t name = ix.find_name(ix.name(asked.names[0]).substr(1));
        asked.names[0] = name == NONE ? asked.names[0] : name;
    }
    std::sort(asked.names.begin() + 1, asked.names.end());
    asked.names.erase(std::unique(asked.names.begin() + 1, asked.names.end()), asked.names.end());
    std::vector<uint32_t> files;
    for (uint32_t name : asked.names) {
        Range with = ix.files_with(name);
        const uint32_t *first = std::lower_bound(with.first, with.last, limits.first_file);
        files.insert(files.end(), first, std::lower_bound(first, with.last, limits.end_file));
    }
    if (asked.names.size() > 1) {
        std::sort(files.begin(), files.end());
    }
    // Two names that differ only behind NI_MAX_NAME are one: then a file is there twice.
    files.erase(std::unique(files.begin(), files.end()), files.end());
    std::vector<Answer> parts(workers.size());
    bool any = std::none_of(targets.begin(), targets.end(), [](const Target &t) { return t.only_these; });
    parallel(files.size(), FILES, [&](size_t from, size_t to, int thread) {
        Answer &part = parts[size_t(thread)];
        if ((part.stopped |= limits.is_over())) {
            return;
        }
        resolver(thread).any_overload = any;
        for (size_t i = from; i < to; i++) {
            if (ix.file_marks[files[i]] & FILE_CPP) {
                look_at_file(files[i], asked, limits, workers[size_t(thread)], part);
            }
        }
    });
    if ((asked.operators && limits.signs) || asked.macro >= 0) {
        look_for_token(asked, limits, parts);
    }
    if (asked.objects) {
        look_at_members(asked, limits, parts);
    }
    for (const Answer &part : parts) {
        all.add(part);
    }
    add_generated(targets, limits, all);
    std::sort(all.places.begin(), all.places.end(), [](const Place &a, const Place &b) {
        return a.certainty != b.certainty ? a.certainty < b.certainty
               : a.file != b.file         ? a.file < b.file
                                          : a.token < b.token;
    });
    if (asked.objects) { // "Super(1)" is found by its name and as a member
        auto end = std::unique(all.places.begin(), all.places.end(), [](const Place &a, const Place &b) {
            return a.file == b.file && a.token == b.token && a.certainty == b.certainty;
        });
        all.by_certainty[CBM_REF_EXACT] -= uint64_t(all.places.end() - end);
        all.places.erase(end, all.places.end());
    }
    return all;
}

// What code of the header tool calls: ServerFoo() runs ServerFoo_Validate() and ServerFoo_Implementation().
void Engine::generated_uses(uint32_t function, std::vector<Place> &out) const {
    const ni_decl_t &s = ix.decls[function];
    if (!is_function_kind(s.kind) || reflected(s.scope, ix.name(s.name)) != function) {
        return;
    }
    each_word(cbm_refs_body_tails, [&](std::string_view tail) {
        uint32_t name = ix.find_name(std::string(ix.name(s.name)) + std::string(tail)), body = NONE;
        if (name == NONE) {
            return;
        }
        for (uint32_t b : ix.symbols_in(s.scope, name)) {
            body = body == NONE || ix.decls[b].body_token != NONE ? b : body;
        }
        if (body != NONE) {
            Place p = {s.file, s.name_token, function, -1, CBM_REF_EXACT, {}};
            p.use.kind = USE_CALL;
            p.use.symbol = body;
            p.use.decided = p.use.called = p.use.generated = true;
            out.push_back(p);
        }
    });
}

std::vector<Place> Engine::uses_in(uint32_t function, const Limits &limits) {
    std::vector<Place> out;
    const ni_decl_t &s = ix.decls[function];
    if (!(ix.file_marks[s.file] & FILE_CPP)) {
        return out;
    }
    if (s.body_token == NONE) {
        if (limits.uses >> CBM_REF_CALL & 1) {
            generated_uses(function, out);
        }
        return out;
    }
    Resolver &r = resolver();
    r.any_overload = false;
    Body &body = workers[0].body;
    r.load(s.file, s.body_token, function, body);
    auto add = [&](uint32_t token, Use use, bool called) {
        if (use.kind == USE_NONE || !(limits.uses >> use_of(use) & 1) || (limits.calls_only && !called)) {
            return;
        }
        use.called = called;
        cbm_ref_certainty_t certainty = use.kind == USE_UNKNOWN ? CBM_REF_UNRESOLVED : CBM_REF_EXACT;
        out.push_back({s.file, token, function, -1, certainty, use});
    };
    for (uint32_t i = 0; i < body.view.count && !limits.is_over(); i++) {
        uint32_t token = body.origin[i];
        if (!body.view.is_name(i)) {
            if (limits.signs && Resolver::is_sign(body.view.t[i])) {
                Use use = r.resolve_sign(body, token);
                use.sign = true;
                add(token, use, true);
            }
            continue;
        }
        if (token == s.name_token) {
            continue;
        }
        Use use = r.resolve(body, token);
        bool constructs = false;
        if (use.kind == USE_TYPE || use.kind == USE_VALUE) {
            Use object = r.resolve_object(body, token);
            constructs = object.kind == USE_CONSTRUCT;
            add(token, object, true);
        }
        if (!constructs || !limits.calls_only) {
            add(token, use, use.kind == USE_UNKNOWN ? body.view.at(i + 1) == '(' : use.called);
        }
    }
    return out;
}

// ---- overrides ----

// Goes up from every class that has a function of this name. Going down would miss bases that are written with another
// name, as in "class A : public TAlias".
bool Engine::overriders(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out, const Limits &limits) {
    enum { FUNCTIONS = 16 };
    Resolver &first = resolver();
    uint32_t cls = first.class_of_scope(t.scope, NONE);
    if (cls == NONE || !t.is_virtual) {
        return true;
    }
    std::atomic<bool> complete{true};
    std::vector<uint32_t> own; // the overloads that are virtual
    for (uint32_t s : t.symbols) {
        bool is_virtual = false;
        if (is_function_kind(ix.decls[s].kind) && !first.is_repeated(s) &&
            !first.try_hard([&] { is_virtual = first.is_virtual(s, cls); }) && !is_virtual) {
            complete = false;
        }
        if (is_virtual) {
            own.push_back(s);
        }
    }
    std::vector<uint32_t> candidates;
    auto add = [&](uint32_t name) {
        for (uint32_t s : ix.symbols_named(name)) {
            const ni_decl_t &d = ix.decls[s];
            if (is_function_kind(d.kind) && d.scope != t.scope && !(d.marks & CBM_PLACE_QUALIFIED) &&
                !(d.flags & (CBM_SYMF_STATIC | CBM_SYMF_TEMPLATE | CBM_SYMF_MIRROR))) {
                candidates.push_back(s);
            }
        }
    };
    if (Resolver::is_destructor(ix.name(t.name))) {
        for (uint32_t name = 0; name < ix.head->names; name++) {
            if (Resolver::is_destructor(ix.name(name))) {
                add(name);
            }
        }
    } else {
        add(t.name);
    }
    std::vector<uint32_t> classes(candidates.size(), NONE); // of those that override it
    parallel(candidates.size(), FUNCTIONS, [&](size_t from, size_t to, int thread) {
        Resolver &r = resolver(thread);
        for (size_t i = from; i < to; i++) {
            if (limits.is_over()) {
                complete = false;
                return;
            }
            const ni_decl_t &d = ix.decls[candidates[i]];
            bool in_class = d.parent != NONE && is_class_kind(ix.decls[d.parent].kind); // several may share the scope
            uint32_t below = in_class ? d.parent : r.class_of_scope(d.scope, d.file);
            bool overrides = false;
            if (below == NONE) {
                continue;
            }
            bool sure = r.try_hard([&] {
                overrides = std::any_of(own.begin(), own.end(),
                                        [&](uint32_t s) { return r.fits_override(candidates[i], s); }) &&
                            r.derives_from(below, cls);
            });
            if (overrides) {
                classes[i] = below;
            } else if (!sure && r.sees(d.file, ix.decls[cls].file)) { // else it cannot know the class
                complete = false;
            }
        }
    });
    for (size_t i = 0; i < candidates.size(); i++) {
        if (classes[i] != NONE) {
            out.push_back({candidates[i], classes[i]});
        }
    }
    return complete;
}

bool Engine::overridden(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out) {
    Resolver &r = resolver();
    uint32_t cls = r.class_of_scope(t.scope, NONE);
    if (cls == NONE || !t.is_virtual) {
        return true;
    }
    bool complete = true;
    for (uint32_t s : t.symbols) {
        if (!is_function_kind(ix.decls[s].kind) || r.is_repeated(s)) {
            continue;
        }
        Resolver::Overridden above;
        complete &= r.try_hard([&] {
            above.clear();
            r.overridden(s, cls, above);
        });
        for (auto &a : above) {
            std::pair<uint32_t, uint32_t> found = {a.second, a.first};
            if (std::find(out.begin(), out.end(), found) == out.end()) {
                out.push_back(found);
            }
        }
    }
    return complete;
}

} // namespace refs
