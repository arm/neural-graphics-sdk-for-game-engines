/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "../../samples/framework/core/gpu_selection.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>
#include <vulkan/vulkan_core.h>

UNIT_TEST_CASE(sample_framework, gpu_selection_respects_capabilities_and_explicit_index)
{
    using Error = vkb::core::detail::GpuSelectionError;
    struct Features
    {
        VkBool32 fragmentStoresAndAtomics = VK_TRUE;
    };
    struct Candidate
    {
        bool                                 discrete;
        bool                                 compatible;
        std::vector<VkQueueFamilyProperties> families{{VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, 1, 0, {}}};
        Features                             features;
    };
    const struct
    {
        const char*                name;
        std::vector<Candidate>     candidates;
        std::optional<std::size_t> explicitIndex;
        std::size_t                expectedIndex;
        Error                      expectedError;
    } cases[] = {
        {"discrete preference", {{false, true}, {true, true}}, std::nullopt, 1, Error::None},
        {"compatible discrete after rejection", {{true, false}, {false, true}, {true, true}}, std::nullopt, 2, Error::None},
        {"integrated fallback", {{true, false}, {false, true}}, std::nullopt, 1, Error::None},
        {"missing device-creation feature fallback",
         {{true, true, {{VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, 1, 0, {}}}, {VK_FALSE}}, {false, true}},
         std::nullopt,
         1,
         Error::None},
        {"explicit missing device-creation feature",
         {{true, true, {{VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, 1, 0, {}}}, {VK_FALSE}}, {false, true}},
         0,
         0,
         Error::IncompatibleSelection},
        {"separate graphics and compute families",
         {{true, true, {{VK_QUEUE_GRAPHICS_BIT, 1, 0, {}}, {VK_QUEUE_COMPUTE_BIT, 1, 0, {}}}}, {false, true}},
         std::nullopt,
         1,
         Error::None},
        {"empty graphics and compute family",
         {{true, true, {{VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, 0, 0, {}}}}, {false, true}},
         std::nullopt,
         1,
         Error::None},
        {"no compatible candidate", {{true, false}, {false, false}}, std::nullopt, 0, Error::NoCompatibleDevice},
        {"no devices", {}, std::nullopt, 0, Error::NoCompatibleDevice},
        {"explicit integrated", {{false, true}, {true, true}}, 0, 0, Error::None},
        {"explicit incompatible", {{true, false}, {false, true}}, 0, 0, Error::IncompatibleSelection},
        {"explicit out of range", {{true, true}}, 1, 0, Error::IndexOutOfRange},
    };
    std::string failures;
    for (const auto& testCase : cases)
    {
        const auto result = vkb::core::detail::select_gpu_index(
            testCase.candidates,
            testCase.explicitIndex,
            [](const Candidate& candidate) { return candidate.discrete; },
            [](const Candidate& candidate) {
                return candidate.compatible && vkb::core::detail::has_required_device_capabilities(
                                                   candidate.families, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, candidate.features);
            });
        if (result.error != testCase.expectedError || (result.error == Error::None && result.index != testCase.expectedIndex))
        {
            failures += std::string(testCase.name) + ": incorrect selection or failure code; ";
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL(failures);
    }
    return true;
}
