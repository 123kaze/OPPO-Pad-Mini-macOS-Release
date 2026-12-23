// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stdint.h>

namespace opd2515_aks {

// The caller supplies the IOKit errors so this adapter can also run on a host.
struct ConfigErrors {
    int32_t badArgument;
    int32_t unsupported;
    int32_t noSpace;
    int32_t vmError;
};

// 26C5035r aks_get_configuration. Only the observed macOS device query is
// supported. Keep this independent of the state and key output paths.
template <typename Arguments>
static inline int32_t getConfiguration(Arguments &args, const ConfigErrors &errors) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // MIG can supply an in-band pointer even when the input length is zero.
    if (args.scalarInputCount != 1 || !args.scalarInput || args.scalarOutputCount != 0 ||
        args.structureInputSize != 0 || args.structureInputDescriptor) {
        return errors.badArgument;
    }
    const uint32_t low = static_cast<uint32_t>(args.scalarInput[0]);
    int32_t handle;
    __builtin_memcpy(&handle, &low, sizeof(handle));
    if (handle != -3) return errors.unsupported;

    // DER SET OF SEQUENCE { UTF8String, INTEGER }. gracePeriodSet, zero seconds.
    static constexpr uint8_t config[] = {
        0x31, 0x12,
        0x30, 0x07, 0x0c, 0x02, 'c', 'f', 0x02, 0x01, 0x01,
        0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x00,
    };
    constexpr uint32_t n = sizeof(config);
    if (auto *descriptor = args.structureOutputDescriptor) {
        if (args.structureOutputDescriptorSize < n || descriptor->getLength() < n) return errors.noSpace;
        const auto prepared = descriptor->prepare();
        if (prepared != 0) return prepared;
        const auto written = descriptor->writeBytes(0, config, n);
        const auto completed = descriptor->complete();
        if (written != n) return errors.vmError;
        if (completed != 0) return completed;
        args.structureOutputDescriptorSize = n;
    } else {
        if (!args.structureOutput || args.structureOutputSize < n) return errors.noSpace;
        __builtin_memcpy(args.structureOutput, config, n);
        args.structureOutputSize = n;
    }
    return 0;
#else
    (void)args;
    return errors.unsupported;
#endif
}

} // namespace opd2515_aks
