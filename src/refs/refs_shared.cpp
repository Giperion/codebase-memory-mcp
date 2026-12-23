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

Shared::Shared(const RefIndex &ix)
    : ix(ix), alias_types(ix.head->symbols), value_types(ix.head->symbols), functions(ix.head->symbols),
      class_bases(ix.head->symbols), parameters(ix.head->symbols), special_arguments(ix.head->symbols),
      made_members(ix.head->symbols), imported(ix.head->symbols), macro_values(ix.head->names),
      member_parameters(ix.head->symbols),
      inactive{Facts<std::vector<Span>>(ix.head->files), Facts<std::vector<Span>>(ix.head->files)},
      includes(ix.head->files), strangers(ix.head->files), scope_class(ix.head->scopes),
      n_defined(ix.find_name("defined")), n_va_args(ix.find_name("__VA_ARGS__")), n_va_opt(ix.find_name("__VA_OPT__")),
      n_pair_first(ix.find_name(cbm_refs_pair_first)), n_pair_second(ix.find_name(cbm_refs_pair_second)) {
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
    each_name(cbm_refs_pointer_classes, [&](uint32_t n) { pointer_classes.insert(n); });
    each_name(cbm_refs_array_classes, [&](uint32_t n) { array_classes.insert(n); });
    each_name(cbm_refs_map_classes, [&](uint32_t n) { map_classes.insert(n); });
    each_name(cbm_refs_makers, [&](uint32_t n) { makers.insert(n); });
    each_name(cbm_refs_text_macros, [&](uint32_t n) { text_macros.insert(n); });
    each_word(cbm_refs_signs, [&](std::string_view word) {
        signs[tokens_of(word)[0]].push_back({word, ix.find_name("operator" + std::string(word))});
    });
    read_delegates();
    auto first = [](const std::vector<uint32_t> &found) { return found.empty() ? uint32_t(NONE) : found[0]; };
    shared_ref_class = first(classes(cbm_refs_names.made));
    pair_class = first(classes(cbm_refs_pair_classes));
    uclass = real_class(cbm_refs_names.class_of);
    uscriptstruct = real_class(cbm_refs_names.struct_of);
}

} // namespace refs
