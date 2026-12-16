/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "../ffx_provider.h"

class ffxProvider_Layer_VK : public ffxProvider
{
public:
    bool            CanProvide(uint64_t type) const override;
    uint64_t        GetId() const override;
    const char*     GetVersionName() const override;
    ffxReturnCode_t CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) const override;
    ffxReturnCode_t DestroyContext(ffxContext*, Allocator&) const override;
    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) const override;
    ffxReturnCode_t Query(ffxContext*, ffxQueryDescHeader*) const override;
    ffxReturnCode_t Dispatch(ffxContext*, const ffxDispatchDescHeader*) const override;

    static ffxProvider_Layer_VK Instance;
};
