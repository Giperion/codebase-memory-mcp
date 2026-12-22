#ifndef CBM_SECURE_RANDOM_H
#define CBM_SECURE_RANDOM_H

#include <stdbool.h>
#include <stddef.h>

/* Fill a caller-owned buffer from the operating system CSPRNG. */
bool cbm_secure_random(void *buffer, size_t length);

#endif /* CBM_SECURE_RANDOM_H */
