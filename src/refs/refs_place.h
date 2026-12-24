// What the name at a place of a file means, also if the file has changed since it was indexed.
#pragma once
#include "refs/refs_engine.h"

namespace refs {

// Fills `out`, whose memory belongs to the caller. False: *why says what is wrong with the place.
struct MeaningMemory;
bool find_meaning(Engine &engine, const cbm_ref_place_t &place, cbm_ref_meaning_t &out, const char **why);
void free_meaning(void *memory);

} // namespace refs
