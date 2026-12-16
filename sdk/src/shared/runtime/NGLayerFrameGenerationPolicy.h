/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

inline bool NGLayerShouldEnableFrameGeneration(bool bNFRUEnabled, bool bSeparatePresentQueue)
{
    return bNFRUEnabled && bSeparatePresentQueue;
}
