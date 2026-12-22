/* The threads of the first index stage. Listing, reading and writing share one set that lives as long as the process:
 * the stage has dozens of short parallel steps, and starting a thread is slow while other processes are starting. */
#ifndef CBM_POOL_H
#define CBM_POOL_H

#include <stdbool.h>

/* Runs run(0, context) ... run(count - 1, context) and waits for all. The caller takes part, so calls may nest.
 * `threads`: at most this many at once, the caller included; 0 = as many as CBM_WORKERS or the machine allows. */
void cbm_pool_for(int count, int threads, void (*run)(int index, void *context), void *context);

/* Runs run(context) on a thread of the pool and returns at once. It may even never end: other threads take over. */
bool cbm_pool_start(void (*run)(void *context), void *context);

#endif
