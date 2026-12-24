#include "refs/refs_shared.h"

#include "refs/refs_data.h"

#include <algorithm>

namespace refs {

uint16_t Shared::sign_token(uint32_t name) const {
    for (size_t token = 0; name != NONE && token < std::size(signs); token++) {
        for (const Sign &s : signs[token]) {
            if (s.name == name) {
                return uint16_t(token);
            }
        }
    }
    return 0;
}

uint16_t Shared::keyword_token(uint32_t name) const {
    std::vector<uint16_t> tokens = tokens_of(ix.name(name));
    return tokens.size() == 1 && tokens[0] < CBM_FIRST_NAME ? tokens[0] : uint16_t(0);
}

uint16_t Shared::macro_token(uint32_t name) const {
    uint16_t token = keyword_token(name);
    return token == K_FORCEINLINE && !ix.name(name).starts_with("__") ? token : uint16_t(0);
}

std::vector<uint32_t> Shared::classes(const char *names) const {
    std::vector<uint32_t> out;
    each_word(names, [&](std::string_view word) {
        for (uint32_t s : ix.symbols_named(ix.find_name(word))) {
            const ni_decl_t &d = ix.decls[s];
            if (is_class_kind(d.kind) && d.body_token != NONE && d.parent == NONE) {
                out.push_back(s);
            }
        }
    });
    return out;
}

uint32_t Shared::real_class(const char *name) const {
    uint32_t found = NONE;
    for (uint32_t s : classes(name)) {
        found = ix.decls[s].flags & CBM_SYMF_MIRROR ? found : s;
    }
    return found;
}

void Shared::read_delegates() {
    for (const cbm_refs_delegate_t &d : cbm_refs_delegates) {
        std::vector<uint32_t> bases = classes(d.bases);
        for (uint32_t s : classes(d.specialized)) {
            more_bases[s] = bases;
        }
        delegates[d.dynamic][d.several] = std::move(bases);
    }
}

static uint64_t hash_of_file(std::string_view path) {
    uint64_t h = 14695981039346656037ull;
    for (char c : path.substr(path.find_last_of("/\\") + 1)) {
        h = (h ^ uint8_t(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c)) * 1099511628211ull;
    }
    return h;
}

void Shared::read_libraries() {
    for (uint32_t f = 0; f < ix.head->files; f++) {
        if (is_foreign(f) && (ix.file_marks[f] & FILE_HEADER)) {
            library_files.push_back({hash_of_file(ix.path(f)), f});
        }
    }
    std::sort(library_files.begin(), library_files.end());
}

bool Shared::is_guess(uint32_t file, const ni_link_t &link) const {
    if (!is_foreign(link.file)) {
        return false;
    }
    std::string written(ix.name(link.name));
    std::replace(written.begin(), written.end(), '\\', '/');
    if (written.starts_with(".")) {
        return false;
    }
    int nearest = common_folders(ix.path(file), ix.path(link.file));
    uint64_t hash = hash_of_file(written);
    for (auto it = std::lower_bound(library_files.begin(), library_files.end(), std::pair(hash, 0u));
         it != library_files.end() && it->first == hash; ++it) {
        std::string_view path = ix.path(it->second);
        size_t start = path.size() - std::min(path.size(), written.size());
        if (it->second != link.file && path.size() > written.size() && path[start - 1] == '/' &&
            _strnicmp(path.data() + start, written.c_str(), written.size()) == 0 &&
            common_folders(ix.path(file), ix.path(it->second)) >= nearest) {
            return true;
        }
    }
    return false;
}

void Shared::read_includers() {
    first_includer.resize(ix.head->files + 1ull);
    auto each = [&](auto use) {
        for (uint32_t f = 0; f < ix.head->files; f++) {
            for (const ni_link_t &l : ix.links_of(f)) {
                if (l.file != f) {
                    use(f, l);
                }
            }
        }
    };
    each([&](uint32_t from, const ni_link_t &l) {
        if (l.file != NONE) {
            first_includer[l.file + 1]++;
            return;
        }
        std::string_view written = ix.name(l.name);
        if (written.ends_with(cbm_refs_generated_tail)) {
            for (uint32_t to : generated_includes) {
                first_includer[to + 1]++;
            }
            return;
        }
        size_t cut = written.rfind('/');
        if (cut && cut != written.npos && written.find('.', cut) == written.npos && written[0] != '.') {
            std::string folder = "/" + std::string(written.substr(0, cut + 1));
            auto known = std::find_if(outside.begin(), outside.end(), [&](auto &o) { return o.first == folder; });
            known = known == outside.end() ? outside.insert(known, {folder, {}}) : known;
            known->second.push_back(from);
        }
    });
    for (uint32_t f = 0; f < ix.head->files; f++) {
        first_includer[f + 1] += first_includer[f];
    }
    includers.resize(first_includer.back());
    std::vector<uint32_t> next(first_includer.begin(), first_includer.end() - 1);
    each([&](uint32_t from, const ni_link_t &l) {
        if (l.file != NONE) {
            includers[next[l.file]++] = from;
        } else if (is_generated(l.name)) {
            for (uint32_t to : generated_includes) {
                includers[next[to]++] = from;
            }
        }
    });
}

void Shared::read_forced() {
    for (uint32_t f = 0; f < ix.head->files; f++) {
        for (const ni_forced_t *h = ix.forced_in(f); h->file != NONE; h++) {
            forced[h->file].push_back(f);
        }
    }
}

Shared::Shared(const RefIndex &ix)
    : ix(ix), alias_types(ix.head->symbols), value_types(ix.head->symbols), functions(ix.head->symbols),
      class_bases(ix.head->symbols), parameters(ix.head->symbols), special_arguments(ix.head->symbols),
      made_members(ix.head->symbols), layouts(ix.head->symbols), templates_made(ix.head->symbols),
      imported(ix.head->symbols), macro_values(ix.head->names), usings(ix.head->files), needs(ix.head->symbols),
      member_parameters(ix.head->symbols), text_parameters(ix.head->symbols), written_parameters(ix.head->symbols),
      inactive{Facts<std::vector<Span>>(ix.head->files), Facts<std::vector<Span>>(ix.head->files)},
      unclear(ix.head->files), includes(ix.head->files), reaches(ix.head->files), strangers(ix.head->files),
      scope_class(ix.head->scopes), n_defined(ix.find_name("defined")), n_va_args(ix.find_name("__VA_ARGS__")),
      n_va_opt(ix.find_name("__VA_OPT__")), n_pair_first(ix.find_name(cbm_refs_pair_first)),
      n_pair_second(ix.find_name(cbm_refs_pair_second)) {
    auto each_name = [&](const char *names, auto use) {
        each_word(names, [&](std::string_view word) {
            uint32_t name = ix.find_name(word);
            if (name != NONE) {
                use(name);
            }
        });
    };
    each_name(cbm_refs_defined_1, [&](uint32_t n) { values[n] = 1; });
    each_name(cbm_refs_defined_0, [&](uint32_t n) { values[n] = 0; });
    for (const cbm_refs_transform_t *t = cbm_refs_transforms; t->names; t++) {
        each_name(t->names, [&](uint32_t n) { transforms[n] = {uint32_t(t->arg), t->pointers, t->likely}; });
    }
    each_name(cbm_refs_predefined, [&](uint32_t n) { predefined.insert(n); });
    n_standard = ix.find_name(cbm_refs_standard_scope);
    for (const cbm_refs_number_t *n = cbm_refs_numbers; n->names; n++) {
        Type t;
        t.kind = T_BUILTIN;
        t.symbol = n->bytes == 1 ? K_CHAR : n->bytes == 2 ? K_SHORT : n->bytes == 4 ? K_INT : K_LONG;
        t.name = (n->is_signed ? (n->bytes == 1 ? 2u : 0u) : 1u) | (n->bytes == 8 ? 4u : 0u);
        each_name(n->names, [&](uint32_t name) { numbers[name] = t; });
    }
    each_name(cbm_refs_pointer_classes, [&](uint32_t n) { pointer_classes.insert(n); });
    each_name(cbm_refs_array_classes, [&](uint32_t n) { array_classes.insert(n); });
    each_name(cbm_refs_map_classes, [&](uint32_t n) { map_classes.insert(n); });
    each_name(cbm_refs_fixed_classes, [&](uint32_t n) { fixed_classes.insert(n); });
    each_name(cbm_refs_adders, [&](uint32_t n) { adders.insert(n); });
    each_name(cbm_refs_standard_pairs, [&](uint32_t n) { standard_pairs.insert(n); });
    for (const cbm_refs_maker_t *m = cbm_refs_makers; m->names; m++) {
        each_name(m->names, [&](uint32_t n) { makers[n] = m->what; });
    }
    each_name(cbm_refs_text_macros, [&](uint32_t n) { text_macros.insert(n); });
    each_name(cbm_refs_function_specifiers, [&](uint32_t n) { function_specifiers.insert(n); });
    each_name(cbm_refs_specifier_macros, [&](uint32_t n) { specifier_macros.push_back(n); });
    each_word(cbm_refs_signs, [&](std::string_view word) {
        signs[tokens_of(word)[0]].push_back({word, ix.find_name("operator" + std::string(word))});
    });
    read_delegates();
    each_word(cbm_refs_generated_includes, [&](std::string_view path) {
        uint32_t file = ix.find_file(std::string(path).c_str());
        if (file != NONE) {
            generated_includes.push_back(file);
        }
    });
    read_includers();
    read_forced();
    read_libraries();
    auto first = [](const std::vector<uint32_t> &found) { return found.empty() ? uint32_t(NONE) : found[0]; };
    shared_ref_class = first(classes(cbm_refs_names.created));
    for (const cbm_refs_creator_t *c = cbm_refs_creators; c->name; c++) {
        if (uint32_t name = ix.find_name(c->name); name != NONE) {
            creators.push_back({name, ix.find_name(c->calls), c->type, c->assigns});
        }
    }
    pair_class = first(classes(cbm_refs_pair_classes));
    object_argument = first(classes(cbm_refs_object_argument));
    uclass = real_class(cbm_refs_names.class_of);
    uscriptstruct = real_class(cbm_refs_names.struct_of);
}

} // namespace refs
