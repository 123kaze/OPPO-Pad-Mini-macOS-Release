// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stdint.h>

namespace opd2515_aks {

// UniXNU/AppleKeyStoreState#4 (22556aee), selectors 17 and 35 only.
// Both zero- and sign-extended scalars carry a signed 32-bit AKS handle.
static inline bool isPerUserStateHandle(uint64_t scalar) {
    const uint32_t low = static_cast<uint32_t>(scalar);
    int32_t handle;
    __builtin_memcpy(&handle, &low, sizeof(handle));
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    constexpr int32_t kSystemKeychainHandle = -6;
    return handle < -3 && handle != kSystemKeychainHandle;
#else
    return handle < -3;
#endif
}

} // namespace opd2515_aks
