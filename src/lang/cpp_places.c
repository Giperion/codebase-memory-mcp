/* Joins the two views of a C/C++ source: finds the symbols of the scanner in the tokens. */
#include "lang/cpp_internal.h"
#include "lang/cpp_tokens.h"

#include <stdlib.h>
#include <string.h>

enum { NO_TOKEN = UINT32_MAX };

/* The first token at or behind a position. `near` is a guess that costs nothing if it is right. */
static uint32_t token_at(const cbm_token_sink_t *out, uint32_t position, uint32_t near) {
    uint32_t low = 0, high = out->count, step = 1;
    if (near < high && out->positions[near] < position) {
        for (low = near + 1; low + step < high && out->positions[low + step] < position; step *= 2) {
            low += step + 1;
        }
        high = low + step < high ? low + step : high;
    } else if (near <= high) {
        for (high = near; high > step && out->positions[high - step] >= position; step *= 2) {
            high -= step;
        }
        low = high > step ? high - step : 0;
    }
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        bool before = out->positions[mid] < position;
        low = before ? mid + 1 : low;
        high = before ? high : mid;
    }
    return low;
}

static uint32_t token(const cbm_token_sink_t *out, uint32_t i) {
    return i < out->count ? out->tokens[i] : TK_END;
}

static bool reserve(cbm_token_sink_t *out, void **items, uint32_t *cap, uint32_t count, size_t size) {
    if (count <= *cap) {
        return true;
    }
    uint32_t wanted = count < 256 ? 256 : count + count / 2;
    void *grown = realloc(*items, wanted * size);
    if (!grown) {
        out->failed = true;
        return false;
    }
    *items = grown;
    *cap = wanted;
    return true;
}

/* "enum E {" and not "enum class E {" */
static bool is_plain_enum(const cbm_token_sink_t *out, const cbm_token_place_t *place) {
    uint32_t i = place->decl;
    while (i < place->name && token(out, i) != K_ENUM) {
        i++;
    }
    return i < place->name && token(out, i + 1) != K_CLASS && token(out, i + 1) != K_STRUCT;
}

/* `near`: a token close to it. */
static void place_symbol(const cbm_symbol_t *symbol, cbm_token_sink_t *out, cbm_token_place_t *place, uint32_t near) {
    uint32_t name = token_at(out, symbol->name_offset, near), decl = token_at(out, symbol->decl_offset, name);
    uint32_t body = symbol->body_offset ? token_at(out, symbol->body_offset, name) : NO_TOKEN;
    uint32_t end = token_at(out, symbol->end_offset, body != NO_TOKEN ? body : name);
    *place = (cbm_token_place_t){.name = name,
                                 .decl = decl < name ? decl : name,
                                 .body = token(out, body) == '{' ? body : NO_TOKEN,
                                 .end = end > name ? end : name + 1};
    uint32_t written = token(out, name);
    const cbm_token_name_t *there = written >= CBM_FIRST_NAME ? &out->names[written - CBM_FIRST_NAME] : NULL;
    bool same = there && there->len == symbol->name_len && memcmp(there->text, symbol->name, there->len) == 0;
    bool in_function = symbol->qualifier_len && same && name && token(out, name - 1) != TK_SCOPE; /* see cpp_local.h */
    bool qualified = symbol->qualifier_len && !in_function;
    place->marks = (uint8_t)((qualified ? CBM_PLACE_QUALIFIED : 0) | (same ? 0 : CBM_PLACE_MADE));
    place->marks |= symbol->kind == CBM_SYM_ENUM && is_plain_enum(out, place) ? CBM_PLACE_OPEN : 0;
}

static void find_links(cbm_token_sink_t *out) {
    for (uint32_t i = 0; i + 1 < out->count; i++) {
        if (out->tokens[i] == TK_INCLUDE && out->tokens[i + 1] >= CBM_FIRST_NAME &&
            reserve(out, (void **)&out->links, &out->link_cap, out->link_count + 1, sizeof *out->links)) {
            out->links[out->link_count++] = (uint16_t)(out->tokens[i + 1] - CBM_FIRST_NAME);
        }
    }
}

void cpp_place_symbols(const cbm_sym_sink_t *symbols, cbm_token_sink_t *out) {
    if (!reserve(out, (void **)&out->places, &out->place_cap, symbols->count, sizeof *out->places)) {
        return;
    }
    out->place_count = symbols->count;
    for (uint32_t i = 0; i < symbols->count; i++) {
        place_symbol(&symbols->items[i], out, &out->places[i], i ? out->places[i - 1].name : 0);
    }
    find_links(out);
}
