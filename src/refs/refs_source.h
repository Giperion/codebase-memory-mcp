// The text behind the tokens. The index does not keep it, so it is read again where the tokens do not say enough: "=="
// and "!=" are one token, and so are "FORCEINLINE" and its sisters.
#pragma once
#include "refs/refs_index.h"

extern "C" {
#include "names/name_source.h"
}

namespace refs {

class SourceText {
  public:
    SourceText();
    SourceText(const SourceText &) = delete;
    ~SourceText();
    // Keeps one file at a time. False if it is not as it was when the index was made.
    bool load(const RefIndex &ix, uint32_t file);
    const char *at(uint32_t token) const {
        return source.text + tokens.positions[token];
    }
    const char *begin() const {
        return source.text;
    }
    const char *end() const {
        return source.text + source.len;
    }

  private:
    uint32_t loaded = NONE;
    bool good = false;
    cbm_source_t source = {};
    cbm_token_sink_t tokens;
    cbm_sym_sink_t no_symbols;
    bool read(const RefIndex &ix, uint32_t file);
};

// Of a text in the language of the index: "==" or "FORCEINLINE".
std::vector<uint16_t> tokens_of(std::string_view text);

} // namespace refs
