/* Internal seams shared by platform implementations and focused tests. */
#ifndef CBM_PLATFORM_INTERNAL_H
#define CBM_PLATFORM_INTERNAL_H

#include <stdint.h>

/* Convert a monotonic counter to nanoseconds using its ticks-per-second
 * frequency. */
uint64_t cbm_platform_scale_counter_ns(uint64_t counter, uint64_t frequency);

#endif /* CBM_PLATFORM_INTERNAL_H */
