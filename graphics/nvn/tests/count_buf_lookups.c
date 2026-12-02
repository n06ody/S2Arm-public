// Exercise the real resolver. Count only lookups in its pool-to-shadow map.
#include "nvn_hmap.h"

_Thread_local unsigned test_shadow_lookups;
static void *count_lookup(const nvn_hmap *map, const void *key);

#define nvn_hm_get count_lookup
#include "../replay/rp_buf.c"
#undef nvn_hm_get

static void *count_lookup(const nvn_hmap *map, const void *key) {
    if (map == &g_shadow) test_shadow_lookups++;
    return nvn_hm_get(map, key);
}
