/*
 * Zero-dependency stub for non-Apple targets (KUMO/Linux/Windows) when
 * sage_rt_metal.mm is not linked. Pure C99.
 */
#include "sage/sage_rt_hw.h"

SageResult sage_rt_metal_register(void) {
    return SAGE_ERR_NOT_FOUND;
}

void sage_rt_metal_probe_device(int32_t* out_avail, int32_t* out_hw_rt,
                                char* out_name, size_t name_cap) {
    if (out_avail) *out_avail = 0;
    if (out_hw_rt) *out_hw_rt = 0;
    if (out_name && name_cap > 0u) out_name[0] = '\0';
}
