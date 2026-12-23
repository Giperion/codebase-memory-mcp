#include "refs/refs_source.h"

namespace refs {

SourceText::SourceText() {
    cbm_token_sink_init(&tokens);
    cbm_sym_sink_init(&no_symbols);
}

SourceText::~SourceText() {
    cbm_source_free(&source);
    cbm_token_sink_free(&tokens);
    cbm_sym_sink_free(&no_symbols);
}

bool SourceText::load(const RefIndex &ix, uint32_t file) {
    if (loaded != file) {
        loaded = file;
        good = read(ix, file);
    }
    return good;
}

bool SourceText::read(const RefIndex &ix, uint32_t file) {
    const ni_file_t &f = ix.files[file];
    std::string path = std::string(ix.index->root) + "/" + ix.path(file);
    wchar_t *wide = cbm_path_to_wide(path.c_str());
    cbm_source_status_t status = wide ? cbm_source_read(&source, wide, f.size) : CBM_SOURCE_NO_MEMORY;
    free(wide);
    const cbm_lang_module_t *lang = status == CBM_SOURCE_OK ? cbm_source_lang(ix.path(file), &source) : nullptr;
    if (!lang || !lang->tokenize) {
        return false;
    }
    cbm_token_sink_reset(&tokens);
    lang->tokenize(ix.path(file), source.text, source.len, &no_symbols, &tokens);
    return !tokens.failed && tokens.count == f.token_count &&
           (!f.token_count || !memcmp(tokens.tokens, ix.tokens + f.tokens, f.token_count * sizeof(uint16_t)));
}

std::vector<uint16_t> tokens_of(std::string_view text) {
    enum { PADDING = 32 };
    std::string padded(text);
    padded.resize(text.size() + PADDING);
    cbm_token_sink_t tokens;
    cbm_sym_sink_t no_symbols;
    cbm_token_sink_init(&tokens);
    cbm_sym_sink_init(&no_symbols);
    cbm_lang_for_path("a.cpp")->tokenize("a.cpp", padded.data(), text.size(), &no_symbols, &tokens);
    std::vector<uint16_t> out(tokens.tokens, tokens.tokens + tokens.count);
    cbm_token_sink_free(&tokens);
    cbm_sym_sink_free(&no_symbols);
    return out;
}

} // namespace refs
