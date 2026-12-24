#pragma once
/* Forwarding shim: the P4-hop compile (-include p4_sdkconfig.h) still
 * hits the explicit `#include "sdkconfig.h"` in main headers; resolve
 * it to the same macro set. Relative include works because
 * fake_idf/ is on the -I path and p4_sdkconfig.h sits beside this. */
#include "../p4_sdkconfig.h"
