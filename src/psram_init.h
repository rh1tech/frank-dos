/* FRANK DOS: the PSRAM is frank-sdk's (frank/psram.h), all of it the guest's;
 * on the host, platform.c's mapping */
#pragma once
#include <stddef.h>
size_t psram_usable_size(void);     /* (platform_rp2350.c: frank_psram_size()) */
static inline size_t psram_get_size(void) { return psram_usable_size(); }
