/* SPDX-License-Identifier: Apache-2.0 */
/* Anchor translation unit for dynamically loadable SAGE SDK shared libraries. */
#include "sage/sage_build_info.h"

uint32_t sage_sdk_shared_abi_check(void) {
    return sage_sdk_abi_version();
}
