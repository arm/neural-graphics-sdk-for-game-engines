/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"

#include <FidelityFX/host/ffx_opticalflow.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
    uint8_t pipelineSentinel;

    struct PipelineBarrier
    {
        std::mutex              mutex;
        std::condition_variable condition;
        uint32_t                arrived = 0;
        bool                    aborted = false;
    };

    struct PipelineCapture
    {
        FfxSurfaceFormat                expectedFormat;
        FfxErrorCode                    createResult = FFX_OK;
        PipelineBarrier*                barrier      = nullptr;
        std::array<FfxSurfaceFormat, 3> formats{};
        uint32_t                        formatCount         = 0;
        uint32_t                        createCalls         = 0;
        uint32_t                        destroyBackendCalls = 0;

        static PipelineCapture& From(FfxInterface* backendInterface)
        {
            return *static_cast<PipelineCapture*>(backendInterface->device);
        }

        static FfxErrorCode CreateBackendContext(FfxInterface*, FfxEffect, FfxEffectBindlessConfig*, FfxUInt32* effectContextId)
        {
            *effectContextId = 1;
            return FFX_OK;
        }

        static FfxErrorCode DestroyBackendContext(FfxInterface* backendInterface, FfxUInt32)
        {
            ++From(backendInterface).destroyBackendCalls;
            return FFX_OK;
        }

        static FfxErrorCode GetDeviceCapabilities(FfxInterface* backendInterface, FfxDeviceCapabilities* capabilities)
        {
            *capabilities                          = {};
            capabilities->dataGraphOFSupported     = true;
            capabilities->supportedOutputGridSizes = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
            capabilities->dataGraphOFMinWidth      = 1;
            capabilities->dataGraphOFMinHeight     = 1;
            capabilities->dataGraphOFMaxWidth      = 4096;
            capabilities->dataGraphOFMaxHeight     = 4096;
            backendInterface->deviceCapabilities   = *capabilities;
            backendInterface->devCapInitialized    = true;
            return FFX_OK;
        }

        static FfxErrorCode CreateOpticalFlowPipeline(
            FfxInterface* backendInterface, const char*, const FfxOpticalFlowDescription& description, FfxUInt32, FfxPipelineState* pipeline)
        {
            auto& capture = From(backendInterface);
            ++capture.createCalls;
            capture.formatCount = description.srvTextureCount;
            for (uint32_t index = 0; index < description.srvTextureCount; ++index)
            {
                capture.formats[index] = description.boundSRVTextureFormats[index];
            }
            if (capture.barrier)
            {
                auto&            barrier = *capture.barrier;
                std::unique_lock lock(barrier.mutex);
                ++barrier.arrived;
                barrier.condition.notify_all();
                if (!barrier.condition.wait_for(lock, std::chrono::seconds(5), [&] { return barrier.arrived >= 2 || barrier.aborted; }))
                {
                    barrier.aborted = true;
                    barrier.condition.notify_all();
                    return FFX_ERROR_BACKEND_API_ERROR;
                }
            }
            if (capture.createResult == FFX_OK)
            {
                *pipeline          = {};
                pipeline->pipeline = &pipelineSentinel;
            }
            return capture.createResult;
        }

        static FfxErrorCode DestroyPipeline(FfxInterface*, FfxPipelineState* pipeline, FfxUInt32)
        {
            *pipeline = {};
            return FFX_OK;
        }

        static FfxErrorCode DestroyResource(FfxInterface*, FfxResourceInternal, FfxUInt32)
        {
            return FFX_OK;
        }

        FfxInterface MakeInterface()
        {
            FfxInterface backendInterface{};
            backendInterface.device                      = this;
            backendInterface.fpCreateBackendContext      = &CreateBackendContext;
            backendInterface.fpDestroyBackendContext     = &DestroyBackendContext;
            backendInterface.fpGetDeviceCapabilities     = &GetDeviceCapabilities;
            backendInterface.fpCreateOpticalFlowPipeline = &CreateOpticalFlowPipeline;
            backendInterface.fpDestroyPipeline           = &DestroyPipeline;
            backendInterface.fpDestroyResource           = &DestroyResource;
            return backendInterface;
        }
    };

    FfxOpticalFlowContextDescription MakeDescription(PipelineCapture& capture)
    {
        FfxOpticalFlowContextDescription description{};
        description.backendInterface = capture.MakeInterface();
        description.resolution       = {1920, 1080};
        description.maxRenderSize    = {1920, 1080};
        description.backBufferFormat = capture.expectedFormat;
        description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
        description.performanceLevel = FFX_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM;
        return description;
    }

    FfxErrorCode CreateCapturedContext(PipelineCapture& capture)
    {
        auto                             context     = std::make_unique<FfxOpticalFlowContext>();
        FfxOpticalFlowContextDescription description = MakeDescription(capture);
        const FfxErrorCode               result      = ffxOpticalFlowContextCreate(context.get(), &description);
        if (result == FFX_OK)
        {
            return ffxOpticalFlowContextDestroy(context.get());
        }
        return result;
    }

    bool CapturedExpectedFormats(const PipelineCapture& capture)
    {
        return capture.createCalls == 1 && capture.formatCount == 2 && capture.formats[0] == capture.expectedFormat &&
               capture.formats[1] == capture.expectedFormat;
    }
}  // namespace

UNIT_TEST_CASE(OpticalFlow, PerContextPipelineFormats)
{
    PipelineCapture first{FFX_SURFACE_FORMAT_R8G8B8A8_UNORM};
    UNIT_TEST_CHECK(CreateCapturedContext(first) == FFX_OK);
    UNIT_TEST_CHECK(CapturedExpectedFormats(first));

    PipelineCapture second{FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT};
    UNIT_TEST_CHECK(CreateCapturedContext(second) == FFX_OK);
    UNIT_TEST_CHECK(CapturedExpectedFormats(second));
    return true;
}

UNIT_TEST_CASE(OpticalFlow, ConcurrentPipelineFormats)
{
    PipelineBarrier barrier;
    PipelineCapture first{FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_OK, &barrier};
    PipelineCapture second{FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_OK, &barrier};
    FfxErrorCode    firstResult  = FFX_ERROR_BACKEND_API_ERROR;
    FfxErrorCode    secondResult = FFX_ERROR_BACKEND_API_ERROR;
    std::thread     firstThread([&] { firstResult = CreateCapturedContext(first); });
    std::thread     secondThread([&] { secondResult = CreateCapturedContext(second); });
    firstThread.join();
    secondThread.join();
    UNIT_TEST_CHECK(firstResult == FFX_OK && secondResult == FFX_OK);
    UNIT_TEST_CHECK(CapturedExpectedFormats(first) && CapturedExpectedFormats(second));
    return true;
}

UNIT_TEST_CASE(OpticalFlow, PipelineCreationFailure)
{
    PipelineCapture capture{FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR)};
    UNIT_TEST_CHECK(CreateCapturedContext(capture) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(CapturedExpectedFormats(capture));
    UNIT_TEST_CHECK(capture.destroyBackendCalls == 1);
    return true;
}
