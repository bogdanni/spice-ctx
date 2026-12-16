#ifndef SPICE_CTX_NAME_CACHE_H
#define SPICE_CTX_NAME_CACHE_H

#include "f2c_rt.h"

typedef struct SpiceNameCache SpiceNameCache;

SpiceNameCache *spice_name_cache_clone(const SpiceNameCache *src);
void            spice_name_cache_destroy(SpiceNameCache *cache);

#endif /* SPICE_CTX_NAME_CACHE_H */
