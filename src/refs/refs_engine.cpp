#include "refs/refs_asked.h"

#include "refs/refs_data.h"

extern "C" {
#include "foundation/crash_marker.h"
#include "foundation/platform.h"
#include "names/pool.h"
}

#include <algorithm>
#include <atomic>
#include <exception>
#include <iterator>
#include <malloc.h>
#include <mutex>
#include <psapi.h>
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

static size_t process_memory() {
    PROCESS_MEMORY_COUNTERS_EX now = {};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&now), sizeof now);
    return now.PrivateUsage;
}

Engine::Engine(const RefIndex &ix, int threads) : ix(ix), facts(std::make_unique<Shared>(ix)) {
    enum { MOST = 32 };
    int count = threads > 0 ? threads : cbm_default_worker_count(true);
    workers = std::vector<Worker>(size_t(std::clamp<int>(count, 1, MOST)));
    read_operators();
}

void Engine::forget() {
    for (Worker &w : workers) {
        w = Worker(); // its facts point into its memory
    }
    facts = std::make_unique<Shared>(ix);
    aliases.clear();
    foreign_done.clear();
    foreign_aliases.clear();
    unknown_aliases.clear();
    aliases_known = false;
    read_operators();
}

void Engine::begin_question() {
    if (crowded) {
        forget();
    }
    crowded = false;
    memory_before = process_memory();
}

bool Engine::is_over(const Limits &limits, Worker &w, Answer &part) {
    enum { STEP = 64 }; // some templates multiply without end
    if (++w.places % STEP == 0 && !crowded &&
        (!limits.most_memory || process_memory() > memory_before + limits.most_memory)) {
        crowded = true;
    }
    part.crowded |= crowded;
    part.stopped |= limits.is_over();
    return part.crowded || part.stopped;
}

// Sorts the free functions for operators by their parameters. Nothing else may be asked before: what follows from them
// would be missing.
void Engine::read_operators() {
    enum { STEP = 64 };
    std::vector<uint32_t> found;
    for (const std::vector<Sign> &same : facts->signs) {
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
    facts->operators = std::move(all);
}

Resolver &Engine::resolver(int thread) {
    Worker &w = workers[size_t(thread)];
    if (!w.resolver) {
        w.resolver = std::make_unique<Resolver>(ix, *facts);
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

void Engine::look_at_name(uint32_t file, uint32_t token, NameOf what, const Asked &asked, const Limits &limits,
                          Worker &w, Answer &out) {
    Resolver &r = *w.resolver;
    uint32_t around = r.enclosing(file, token);
    r.load(file, token, around, w.body);
    Use use = r.resolve(w.body, token);
    uint32_t i = w.body.index_of(token);
    bool wanted = (limits.uses >> use_of(use) & 1) && (use.called || !limits.calls_only);
    cbm_ref_certainty_t certainty = CBM_REF_UNRESOLVED;
    int target = -1;
    if (use.kind == USE_VALUE && use.symbol != NONE && ix.decls[use.symbol].name_token == token &&
        ix.decls[use.symbol].file == file && !(ix.decls[use.symbol].flags & CBM_SYMF_VIA_MACRO)) {
        // "int a, b;": a is looked at as a part of b
        use.kind = USE_NONE;
        use.declares = true;
    }
    if (use.kind == USE_NONE) {
        out.limited += use.limited;
        bool own = asked.declared.count(uint64_t(file) << 32 | token) != 0;
        out.other.all++;
        out.other.own += own;
        out.other.in_text += use.in_text && !own;
        out.other.annotation += use.annotation && !own;
        out.other.local += !use.in_text && !use.annotation && !own && !use.declares;
        return;
    }
    if (use.kind == USE_UNKNOWN) {
        out.limited += use.limited;
        if (!use.called && asked.only_functions && i != NONE && r.is_no_function(w.body, i)) {
            out.unlikely++;
            return;
        }
        // Execute_Foo(Object, ...) has one more than Foo(...).
        bool counts = use.called && asked.functions && i != NONE && what != MADE_OF_TARGET;
        uint32_t open = counts ? r.call_open(w.body.view, i) : uint32_t(NONE);
        if (open != NONE && !asked.takes(int(r.arguments(w.body.view, open)) - (what == OF_WRAPPER))) {
            out.unlikely++;
            return;
        }
    } else if ((target = asked.find(use, r, certainty)) < 0) {
        out.other.all++;
        out.of_class += use.kind == USE_CONSTRUCT && asked.classes.count(use.symbol);
        out.other.made += use.symbol == NONE && use.made != NONE;
        return;
    }
    if (limits.writes_only && certainty == CBM_REF_UNRESOLVED && i != NONE) { // whatever it means, does it change it?
        Access access = r.access_of(w.body, token);
        if (access != ACCESS_WRITE && access != ACCESS_HANDED) {
            out.unlikely++;
            return;
        }
    }
    if (limits.writes_only && certainty != CBM_REF_UNRESOLVED && wanted) {
        bool setter = use.kind == USE_CALL && ix.decls[asked.targets[size_t(target)].symbols[0]].kind == CBM_SYM_FIELD;
        Access access = use.kind == USE_VALUE ? r.access_of(w.body, token)
                        : setter              ? ACCESS_INSIDE // SNew(SType).Text(...)
                                              : ACCESS_READ;
        wanted = access == ACCESS_WRITE;
        out.inside += access == ACCESS_INSIDE;
        out.handed += access == ACCESS_HANDED;
    }
    if (!wanted) {
        out.left_out++;
        return;
    }
    const Place place = {file, token, around, target, certainty, use};
    out.count(place);
    if (certainty != CBM_REF_UNRESOLVED || limits.keep_unresolved) {
        out.places.push_back(place);
    }
}

bool Engine::is_written(const Place &p, int thread) {
    if (p.use.kind != USE_VALUE || p.use.by_position) {
        return p.use.by_position;
    }
    Body &body = workers[size_t(thread)].body;
    resolver(thread).load(p.file, p.token, p.around, body);
    return resolver(thread).is_changed(body, p.token);
}

// `token`: the name of a macro that calls the target for an object of the class that its argument names.
void Engine::look_at_created(uint32_t file, uint32_t token, const Asked &asked, const Limits &limits, Worker &w,
                             Answer &out) {
    Resolver &r = *w.resolver;
    uint32_t type = r.created_type(file, token);
    if (type == NONE || !(limits.uses >> CBM_REF_CALL & 1)) {
        return;
    }
    uint32_t around = r.enclosing(file, type);
    r.load(file, type, around, w.body);
    Use use = r.resolve_created(w.body, type);
    if (use.kind != USE_CALL) { // also in a branch that was dropped
        out.unknown_created++;
        return;
    }
    cbm_ref_certainty_t certainty;
    int target = asked.find(use, r, certainty);
    if (target >= 0) {
        out.places.push_back({file, type, around, target, certainty, use});
        out.count(out.places.back());
    }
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
    out.handed_classes += use.handed;
    cbm_ref_certainty_t certainty;
    int target = use.kind == USE_CONSTRUCT ? asked.find(use, r, certainty) : -1;
    if (target < 0) {
        out.of_class += use.kind == USE_CONSTRUCT && asked.classes.count(use.symbol);
        return false;
    }
    out.places.push_back({file, token, around, target, CBM_REF_EXACT, use});
    out.count(out.places.back());
    return true;
}

void Engine::look_at_file(uint32_t file, const Asked &asked, const Limits &limits, Worker &w, Answer &out) {
    const ni_file_t &f = ix.files[file];
    const uint32_t *names = ix.local_names + f.names;
    cbm_test_fault("refs", ix.path(file));
    out.files++;
    for (uint32_t name : asked.creators) {
        uint32_t local = uint32_t(std::find(names, names + f.name_count, name) - names);
        uint16_t wanted = uint16_t(CBM_FIRST_NAME + local);
        w.tokens.clear();
        if (local < f.name_count) {
            find_tokens(ix.tokens + f.tokens, f.token_count, wanted, wanted, w.tokens);
        }
        for (uint32_t token : w.tokens) {
            if (is_over(limits, w, out)) {
                return;
            }
            look_at_created(file, token, asked, limits, w, out);
        }
    }
    for (size_t k = 0; k < asked.names.size() + asked.made_names.size(); k++) {
        bool is_made = k >= asked.names.size();
        uint32_t name = is_made ? asked.made_names[k - asked.names.size()] : asked.names[k];
        uint32_t local = uint32_t(std::find(names, names + f.name_count, name) - names);
        bool other_name = k && asked.objects && !is_made; // of the class: only its constructors count
        if (local == f.name_count || (other_name && !asked.foreign && w.resolver->is_stranger(file))) {
            continue; // it has a "value_type", too
        }
        uint16_t wanted = uint16_t(CBM_FIRST_NAME + local);
        w.tokens.clear();
        find_tokens(ix.tokens + f.tokens, f.token_count, wanted, wanted, w.tokens);
        for (uint32_t token : w.tokens) {
            if (is_over(limits, w, out)) {
                return;
            }
            size_t before = out.places.size();
            Others other = out.other;
            if (!other_name) {
                look_at_name(file, token, is_made ? MADE_OF_TARGET : k ? OF_WRAPPER : OF_TARGET, asked, limits, w, out);
            }
            if (asked.objects && !is_made && out.places.size() == before &&
                look_at_object(file, token, asked, w, out)) {
                out.other = other;
            }
        }
    }
}

void Engine::look_at_token(uint32_t file, uint32_t token, bool sign, const Asked &asked, const Limits &limits,
                           Worker &w, Answer &out) {
    Resolver &r = *w.resolver;
    uint32_t around = r.enclosing(file, token);
    Use use;
    if (sign) {
        r.load(file, token, around, w.body);
        use = r.resolve_sign(w.body, token, asked.names[0]);
    } else {
        use = r.resolve_keyword(file, token, asked.names[0]);
    }
    if (use.limited) {
        w.again.push_back({file, token, use.kind == USE_UNKNOWN});
        return;
    }
    if (use.kind == USE_UNKNOWN) {
        (use.why == WHY_SOURCE ? out.changed : out.signs)++;
        return;
    }
    cbm_ref_certainty_t certainty;
    int target = use.kind == USE_NONE ? -1 : asked.find(use, r, certainty);
    if (target < 0) {
        out.other.all += use.kind != USE_NONE;
    } else if ((use.called || !limits.calls_only) && (limits.uses >> use_of(use) & 1)) {
        out.places.push_back({file, token, around, target, certainty, use});
        out.count(out.places.back());
    } else {
        out.left_out++;
    }
}

bool Engine::knows(uint32_t file, const std::vector<uint32_t> &classes, const std::vector<uint32_t> &names,
                   Resolver &r) {
    return std::any_of(names.begin(), names.end(),
                       [&](uint32_t name) {
                           Range with = ix.files_with(name);
                           return std::binary_search(with.first, with.last, file);
                       }) ||
           std::any_of(classes.begin(), classes.end(), [&](uint32_t cls) { return r.sees(file, ix.decls[cls].file); });
}

// For what is no name to the scanner: "==", "FORCEINLINE". No list says which files have it.
void Engine::look_for_token(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts) {
    enum { FILES = 2 };
    uint16_t sign = asked.operators ? facts->sign_token(asked.names[0]) : uint16_t(0);
    uint16_t wanted = sign ? sign : facts->macro_token(asked.names[0]);
    uint32_t end = std::min(limits.end_file, ix.head->files);
    if (!wanted || end <= limits.first_file) {
        return;
    }
    // Of an operator of a class: first the files that know the class. If the time is up before the end, the others are
    // missing, where hardly anything is to be found.
    std::vector<uint32_t> classes, names;
    for (const Target &t : asked.targets) {
        uint32_t cls = sign ? resolver().class_of_scope(t.scope, NONE) : uint32_t(NONE);
        if (cls == NONE) {
            classes.clear();
            break;
        }
        uint64_t ignored = 0;
        const std::vector<uint32_t> &more = aliases_of(cls, false, ignored);
        classes.push_back(cls);
        names.push_back(ix.decls[cls].name);
        names.insert(names.end(), more.begin(), more.end());
    }
    enum { MANY = 128, PIECE = 32 }; // so many places of one file are for several threads
    struct Part {
        uint32_t file;
        std::vector<uint32_t> tokens;
    };
    std::vector<std::vector<uint32_t>> later(workers.size());
    std::vector<std::vector<Part>> large(workers.size());
    auto look_at = [&](uint32_t file, const std::vector<uint32_t> &tokens, int thread) {
        resolver(thread).any_overload = any_overload; // a thread may only come in when looking again
        for (uint32_t token : tokens) {
            if (is_over(limits, workers[size_t(thread)], parts[size_t(thread)])) {
                return;
            }
            look_at_token(file, token, sign, asked, limits, workers[size_t(thread)], parts[size_t(thread)]);
        }
    };
    auto look = [&](uint32_t file, bool first, int thread) {
        Answer &part = parts[size_t(thread)];
        Resolver &r = resolver(thread);
        Worker &w = workers[size_t(thread)];
        r.any_overload = any_overload;
        const ni_file_t &f = ix.files[file];
        if (!(ix.file_marks[file] & FILE_CPP) || is_over(limits, w, part)) {
            return;
        }
        w.tokens.clear();
        find_tokens(ix.tokens + f.tokens, f.token_count, wanted, wanted, w.tokens);
        if (w.tokens.empty() || (sign && !asked.foreign && r.is_stranger(file))) {
            return;
        }
        if (first && !classes.empty() && !knows(file, classes, names, r)) {
            later[size_t(thread)].push_back(file);
            return;
        }
        part.files++;
        if (w.tokens.size() <= MANY) {
            look_at(file, w.tokens, thread);
            return;
        }
        for (size_t i = 0; i < w.tokens.size(); i += PIECE) {
            auto from = w.tokens.begin() + ptrdiff_t(i);
            size_t count = std::min<size_t>(PIECE, w.tokens.size() - i);
            large[size_t(thread)].push_back({file, {from, from + ptrdiff_t(count)}});
        }
    };
    parallel(end - limits.first_file, FILES, [&](size_t from, size_t to, int thread) {
        for (size_t i = from; i < to; i++) {
            look(limits.first_file + uint32_t(i), true, thread);
        }
    });
    std::vector<uint32_t> rest;
    for (const std::vector<uint32_t> &some : later) {
        rest.insert(rest.end(), some.begin(), some.end());
    }
    parallel(rest.size(), FILES, [&](size_t from, size_t to, int thread) {
        for (size_t i = from; i < to; i++) {
            look(rest[i], false, thread);
        }
    });
    std::vector<Part> pieces;
    for (std::vector<Part> &some : large) {
        std::move(some.begin(), some.end(), std::back_inserter(pieces));
    }
    parallel(pieces.size(), 1, [&](size_t from, size_t to, int thread) {
        for (size_t i = from; i < to; i++) {
            look_at(pieces[i].file, pieces[i].tokens, thread);
        }
    });
    look_again(look_at, parts);
}

// Whether a place takes too much work depends on what is known already, and so on the order of the places. Now all of
// them have been looked at: what is still too much for one is so in any order.
void Engine::look_again(const std::function<void(uint32_t, const std::vector<uint32_t> &, int)> &look_at,
                        std::vector<Answer> &parts) {
    std::vector<Worker::Again> left;
    for (size_t before = SIZE_MAX;; before = left.size()) {
        left.clear();
        for (Worker &w : workers) {
            left.insert(left.end(), w.again.begin(), w.again.end());
            w.again.clear();
        }
        bool stopped = std::any_of(parts.begin(), parts.end(), [](const Answer &a) { return a.stopped; });
        if (left.size() >= before || left.empty() || stopped) {
            break;
        }
        std::sort(left.begin(), left.end());
        parallel(left.size(), 1, [&](size_t from, size_t to, int thread) {
            for (size_t i = from; i < to; i++) {
                look_at(left[i].file, {left[i].token}, thread);
            }
        });
    }
    for (const Worker::Again &place : left) {
        (place.unknown ? parts[0].signs : parts[0].limited)++;
    }
}

// "A::A() : Field(1)": the name of the field's class does not stand there, so look_at_object() has collected the
// fields.
void Engine::look_at_members(const Asked &asked, const Limits &limits, bool any_overload, std::vector<Answer> &parts) {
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
        r.any_overload = any_overload;
        for (size_t i = from; i < to && !is_over(limits, w, part); i++) {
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
                        (tokens[k + 1] == '(' || tokens[k + 1] == '{') && !is_over(limits, w, part)) {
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
            all.count(p);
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

void Answer::count(const Place &p) {
    by_certainty[p.certainty]++;
    likely += p.certainty != CBM_REF_UNRESOLVED && p.use.likely;
    why[p.use.why] += p.certainty == CBM_REF_UNRESOLVED;
}

void Answer::add(const Answer &part) {
    places.insert(places.end(), part.places.begin(), part.places.end());
    for (int i = 0; i < CBM_REF_CERTAINTY_COUNT; i++) {
        by_certainty[i] += part.by_certainty[i];
    }
    for (int i = 0; i < WHY_COUNT; i++) {
        why[i] += part.why[i];
    }
    likely += part.likely;
    left_out += part.left_out;
    unlikely += part.unlikely;
    other.add(part.other);
    files += part.files;
    limited += part.limited;
    signs += part.signs;
    changed += part.changed;
    unknown_created += part.unknown_created;
    unknown_lists += part.unknown_lists;
    handed_classes += part.handed_classes;
    of_class += part.of_class;
    inside += part.inside;
    handed += part.handed;
    stopped |= part.stopped;
    crowded |= part.crowded;
}

Answer Engine::uses(const std::vector<Target> &targets, const Limits &limits) {
    enum { FILES = 8, FEW = 16 };
    Answer all;
    if (targets.empty()) {
        return all;
    }
    Asked asked(ix, targets, limits, resolver(), *this);
    for (const Target &t : targets) {
        if (t.wrapper != NONE) {
            asked.names.push_back(t.wrapper);
        }
        if (t.name != targets[0].name) {
            asked.made_names.push_back(t.name);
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
        for (const Creator &c : facts->creators) {
            if (t.is_function && c.calls == t.name && resolver().class_of_scope(t.scope, NONE) != NONE &&
                std::find(asked.creators.begin(), asked.creators.end(), c.name) == asked.creators.end()) {
                asked.creators.push_back(c.name);
            }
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
    std::sort(asked.made_names.begin(), asked.made_names.end());
    asked.made_names.erase(std::unique(asked.made_names.begin(), asked.made_names.end()), asked.made_names.end());
    std::erase(asked.made_names, targets[0].name);
    std::vector<uint32_t> files;
    for (const std::vector<uint32_t> *names : {&asked.names, &asked.made_names, &asked.creators}) {
        for (uint32_t name : *names) {
            Range with = ix.files_with(name);
            const uint32_t *first = std::lower_bound(with.first, with.last, limits.first_file);
            files.insert(files.end(), first, std::lower_bound(first, with.last, limits.end_file));
        }
    }
    if (asked.names.size() + asked.made_names.size() + asked.creators.size() > 1) {
        std::sort(files.begin(), files.end());
    }
    // Two names that differ only behind NI_MAX_NAME are one: then a file is there twice.
    files.erase(std::unique(files.begin(), files.end()), files.end());
    std::vector<Answer> parts(workers.size());
    bool any = std::none_of(targets.begin(), targets.end(), [](const Target &t) { return t.only_these; });
    parallel(files.size(), FILES, [&](size_t from, size_t to, int thread) {
        Answer &part = parts[size_t(thread)];
        resolver(thread).any_overload = any;
        for (size_t i = from; i < to; i++) {
            if ((ix.file_marks[files[i]] & FILE_CPP) && !is_over(limits, workers[size_t(thread)], part)) {
                look_at_file(files[i], asked, limits, workers[size_t(thread)], part);
            }
        }
    });
    if ((asked.operators && limits.signs) || asked.macros) {
        look_for_token(asked, limits, any, parts);
    }
    if (asked.objects) {
        look_at_members(asked, limits, any, parts);
    }
    if (limits.writes_only && (limits.uses >> CBM_REF_VALUE & 1)) {
        look_at_lists(asked, limits, any, parts);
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
        all.likely -= uint64_t(std::count_if(end, all.places.end(), [](const Place &p) { return p.use.likely; }));
        all.places.erase(end, all.places.end());
    }
    if (limits.likely_last) {
        std::stable_partition(all.places.begin(), all.places.end(),
                              [](const Place &p) { return !p.use.likely && p.certainty != CBM_REF_UNRESOLVED; });
        std::stable_partition(all.places.begin(), all.places.end(),
                              [](const Place &p) { return p.certainty != CBM_REF_UNRESOLVED; });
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
    Answer part;
    for (uint32_t i = 0; i < body.view.count && !is_over(limits, workers[0], part); i++) {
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
            add(token, use, use.called);
        }
        if (use.kind == USE_TYPE) {
            add(token, r.resolve_created(body, token), true);
        }
    }
    return out;
}

// ---- overrides ----

// Goes up from every class that has a function of this name. Going down would miss bases that are written with another
// name, as in "class A : public TAlias".
bool Engine::overriders(const Target &t, std::vector<std::pair<uint32_t, uint32_t>> &out, const Limits &limits,
                        std::vector<uint32_t> &unknown) {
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
    std::vector<uint32_t> unclear(candidates.size(), NONE); // of those that may
    parallel(candidates.size(), FUNCTIONS, [&](size_t from, size_t to, int thread) {
        Resolver &r = resolver(thread);
        Answer ignored;
        r.any_overload = false;
        for (size_t i = from; i < to; i++) {
            if (is_over(limits, workers[size_t(thread)], ignored)) {
                complete = false;
                return;
            }
            const ni_decl_t &d = ix.decls[candidates[i]];
            bool in_class = d.parent != NONE && ix.is_class(ix.decls[d.parent]); // several may share the scope
            uint32_t below = in_class ? d.parent : r.class_of_scope(d.scope, d.file);
            bool fits = false, overrides = false, open = false;
            if (below == NONE) {
                continue;
            }
            bool sure = r.try_hard([&] {
                fits =
                    std::any_of(own.begin(), own.end(), [&](uint32_t s) { return r.fits_override(candidates[i], s); });
                overrides = fits && r.derives_from(below, cls);
                open = fits && !overrides && r.has_unknown_base(below);
            });
            if (overrides) {
                classes[i] = below;
            } else if (open) {
                unclear[i] = below;
            } else if (!sure && r.sees(d.file, ix.decls[cls].file)) { // else it cannot know the class
                complete = false;
            }
        }
    });
    for (size_t i = 0; i < candidates.size(); i++) {
        if (classes[i] != NONE) {
            out.push_back({candidates[i], classes[i]});
        }
        if (unclear[i] != NONE) {
            unknown.push_back(unclear[i]);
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
