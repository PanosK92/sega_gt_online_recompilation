"""Expose Vulkan compute commands and D3D12 frame-generation swapchain/prepare hooks."""

import sys
from pathlib import Path

root = Path(sys.argv[1])

# --- Vulkan native compute bridge (kept for Vulkan backend parity) ---
vk_path = root / "src/gpu/vulkan/SDL_gpu_vulkan.c"
source = vk_path.read_text()
marker = "// SGT Vulkan native compute bridge v1"
if marker not in source:
    source = source.replace(
        "    VULKAN_TEXTURE_USAGE_MODE_SAMPLER,",
        "    VULKAN_TEXTURE_USAGE_MODE_SAMPLER,\n    VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER,",
        1,
    )
    for direction, stages, layout in (("source", "src", "old"), ("destination", "dst", "new")):
        anchor = f"    }} else if ({direction}UsageMode == VULKAN_TEXTURE_USAGE_MODE_GRAPHICS_STORAGE_READ) {{"
        replacement = (
            f"""    }} else if ({direction}UsageMode == VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER) {{
        {stages}Stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        memoryBarrier.{stages}AccessMask = VK_ACCESS_SHADER_READ_BIT;
        memoryBarrier.{layout}Layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
"""
            + anchor
        )
        assert source.count(anchor) == 1
        source = source.replace(anchor, replacement, 1)
    anchor = "// Resource Disposal"
    bridge = r"""// SGT Vulkan native compute bridge v1. A dedicated command buffer is required.
typedef bool (SDLCALL *SGTNativeComputeCallback)(void *, void *, void **, Uint32, void *);
SDL_DECLSPEC bool SDLCALL SDL_SGT_GetVulkanDevice_v1(SDL_GPUDevice *device, void **native)
{
    if (!device || !native || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "vulkan") != 0) return false;
    VulkanRenderer *renderer = (VulkanRenderer *)device->driverData;
    native[0] = renderer->logicalDevice;
    native[1] = renderer->physicalDevice;
    native[2] = (void *)renderer->vkGetDeviceProcAddr;
    return true;
}
SDL_DECLSPEC bool SDLCALL SDL_SGT_RunVulkanCompute_v1(SDL_GPUCommandBuffer *command,
    SDL_GPUTexture **textures, Uint32 count, SGTNativeComputeCallback callback, void *userdata)
{
    if (!command || !textures || !callback || !count || count > 8) return SDL_SetError("Invalid native compute call");
    VulkanCommandBuffer *cmd = (VulkanCommandBuffer *)command;
    VulkanRenderer *renderer = cmd->renderer;
    VulkanTexture *tracked[8];
    void *resources[8];
    for (Uint32 i = 0; i < count; ++i) {
        tracked[i] = ((VulkanTextureContainer *)textures[i])->activeTexture;
        resources[i] = (void *)tracked[i]->image;
        VULKAN_INTERNAL_TrackTexture(cmd, tracked[i]);
        VULKAN_INTERNAL_TextureTransitionFromDefaultUsage(renderer, cmd,
            i + 1 == count ? VULKAN_TEXTURE_USAGE_MODE_COMPUTE_STORAGE_READ_WRITE :
                             VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER, tracked[i]);
    }
    bool ok = callback(renderer->logicalDevice, cmd->commandBuffer, resources, count, userdata);
    for (Uint32 i = 0; i < count; ++i) {
        VULKAN_INTERNAL_TextureTransitionToDefaultUsage(renderer, cmd,
            i + 1 == count ? VULKAN_TEXTURE_USAGE_MODE_COMPUTE_STORAGE_READ_WRITE :
                             VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER, tracked[i]);
    }
    return ok;
}

"""
    assert source.count(anchor) == 1
    source = source.replace(anchor, bridge + anchor, 1)
    vk_path.write_text(source)

# SDL 3.4.16 validates custom extensions but omits them from vkCreateDevice.
source = vk_path.read_text()
marker = "// SGT include validated opt-in device extensions"
if marker not in source:
    anchor = "    deviceExtensions = SDL_stack_alloc("
    assert source.count(anchor) == 1
    source = source.replace(
        anchor,
        "    "
        + marker
        + "\n    Uint32 standardExtensionCount = deviceCreateInfo.enabledExtensionCount;\n    deviceCreateInfo.enabledExtensionCount += features->additionalDeviceExtensionCount;\n"
        + anchor,
        1,
    )
    anchor = "    deviceCreateInfo.ppEnabledExtensionNames = deviceExtensions;"
    source = source.replace(
        anchor,
        "    for (Uint32 i = 0; i < features->additionalDeviceExtensionCount; ++i) {\n        deviceExtensions[standardExtensionCount + i] = features->additionalDeviceExtensionNames[i];\n    }\n"
        + anchor,
        1,
    )
    vk_path.write_text(source)

# --- D3D12 FSR 3.1 frame-generation swapchain hooks + read-only prepare bridge ---
d3d_path = root / "src/gpu/d3d12/SDL_gpu_d3d12.c"
d3d = d3d_path.read_text()
d3d_marker = "// SGT D3D12 frame generation bridge v1"
if d3d_marker not in d3d:
    anchor = "static void D3D12_INTERNAL_WriteGPUDescriptors("
    assert d3d.count(anchor) == 1, "Unexpected D3D12 frame generation bridge anchor"
    d3d_bridge = r"""// SGT D3D12 frame generation bridge v1.
typedef void * (SDLCALL *SGTSwapchainCreateHook)(void *device, void *commandQueue, void *factory, void *hwnd, void *desc1, void *fullscreenDesc);
typedef void (SDLCALL *SGTSwapchainResizeHook)(void *swapchain);
typedef bool (SDLCALL *SGTSwapchainDestroyHook)(void *swapchain);

static SGTSwapchainCreateHook g_sgt_swapchain_create = NULL;
static SGTSwapchainResizeHook g_sgt_swapchain_before_resize = NULL;
static SGTSwapchainResizeHook g_sgt_swapchain_after_resize = NULL;
static SGTSwapchainDestroyHook g_sgt_swapchain_destroy = NULL;

__declspec(dllexport) void SDLCALL SDL_SGT_SetD3D12SwapchainHooks_v1(
    SGTSwapchainCreateHook onCreate,
    SGTSwapchainResizeHook onBeforeResize,
    SGTSwapchainResizeHook onAfterResize,
    SGTSwapchainDestroyHook onDestroy)
{
    g_sgt_swapchain_create = onCreate;
    g_sgt_swapchain_before_resize = onBeforeResize;
    g_sgt_swapchain_after_resize = onAfterResize;
    g_sgt_swapchain_destroy = onDestroy;
}

__declspec(dllexport) void * SDLCALL SDL_SGT_GetD3D12TextureResource_v1(SDL_GPUTexture *texture)
{
    if (!texture) {
        return NULL;
    }
    return ((D3D12TextureContainer *)texture)->activeTexture->resource;
}

__declspec(dllexport) bool SDLCALL SDL_SGT_RunD3D12FrameGenPrepare_v1(
    SDL_GPUCommandBuffer *command,
    SDL_GPUTexture **textures,
    Uint32 count,
    SGTNativeComputeCallback callback,
    void *userdata)
{
    D3D12CommandBuffer *cmd = (D3D12CommandBuffer *)command;
    void *resources[8];
    D3D12Texture *tracked[8];
    if (!command || !callback || count > 8) {
        return SDL_SetError("Invalid D3D12 frame-gen prepare call");
    }
    for (Uint32 i = 0; i < count; ++i) {
        tracked[i] = ((D3D12TextureContainer *)textures[i])->activeTexture;
        resources[i] = tracked[i]->resource;
        D3D12_INTERNAL_TrackTexture(cmd, tracked[i]);
        D3D12_INTERNAL_TextureTransitionFromDefaultUsage(
            cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
    }
    bool ok = callback(cmd->renderer->device, cmd->graphicsCommandList, resources, count, userdata);
    for (Uint32 i = 0; i < count; ++i) {
        D3D12_INTERNAL_TextureTransitionToDefaultUsage(
            cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
    }
    if (cmd->gpuDescriptorHeaps[0] && cmd->gpuDescriptorHeaps[1]) {
        ID3D12DescriptorHeap *heaps[2] = {cmd->gpuDescriptorHeaps[0]->handle,
                                          cmd->gpuDescriptorHeaps[1]->handle};
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd->graphicsCommandList, 2, heaps);
    }
    cmd->currentGraphicsPipeline = NULL;
    cmd->currentComputePipeline = NULL;
    cmd->sgtSamplerTableHeap = NULL;
    SDL_zeroa(cmd->sgtViewTables);
    return ok;
}

"""
    d3d = d3d.replace(anchor, d3d_bridge + anchor, 1)

    # Hook D3D12_INTERNAL_ResizeSwapchain
    resize_anchor = """    // Resize the swapchain
    HRESULT res = IDXGISwapChain_ResizeBuffers(
        windowData->swapchain,
        0, // Keep buffer count the same
        0, // use client window width
        0, // use client window height
        DXGI_FORMAT_UNKNOWN, // Keep the old format
        renderer->supportsTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    CHECK_D3D12_ERROR_AND_RETURN("Could not resize swapchain buffers", false);"""
    assert d3d.count(resize_anchor) == 1, "Unexpected D3D12_INTERNAL_ResizeSwapchain anchor"
    resize_replacement = """    // Resize the swapchain
    HRESULT res;
    if (g_sgt_swapchain_before_resize) {
        g_sgt_swapchain_before_resize(windowData->swapchain);
        DXGI_SWAP_CHAIN_DESC1 curDesc;
        res = IDXGISwapChain3_GetDesc1(windowData->swapchain, &curDesc);
        CHECK_D3D12_ERROR_AND_RETURN("Could not query swapchain desc before resize", false);
        HWND resizeHwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(windowData->window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        RECT rc = {0, 0, (LONG)curDesc.Width, (LONG)curDesc.Height};
        if (resizeHwnd && GetClientRect(resizeHwnd, &rc)) {
            if (rc.right <= rc.left) rc.right = rc.left + 1;
            if (rc.bottom <= rc.top) rc.bottom = rc.top + 1;
        }
        res = IDXGISwapChain_ResizeBuffers(
            windowData->swapchain,
            windowData->swapchainTextureCount,
            (UINT)(rc.right - rc.left),
            (UINT)(rc.bottom - rc.top),
            curDesc.Format,
            curDesc.Flags);
    } else {
        res = IDXGISwapChain_ResizeBuffers(
            windowData->swapchain,
            0, // Keep buffer count the same
            0, // use client window width
            0, // use client window height
            DXGI_FORMAT_UNKNOWN, // Keep the old format
            renderer->supportsTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    }
    CHECK_D3D12_ERROR_AND_RETURN("Could not resize swapchain buffers", false);
    if (g_sgt_swapchain_after_resize) {
        if (windowData->swapchainComposition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
            IDXGISwapChain3_SetColorSpace1(
                windowData->swapchain,
                SwapchainCompositionToColorSpace[windowData->swapchainComposition]);
        }
        g_sgt_swapchain_after_resize(windowData->swapchain);
    }"""
    d3d = d3d.replace(resize_anchor, resize_replacement, 1)

    # Hook D3D12_INTERNAL_DestroySwapchain
    destroy_anchor = """    IDXGISwapChain_Release(windowData->swapchain);
    windowData->swapchain = NULL;"""
    assert d3d.count(destroy_anchor) == 1, "Unexpected D3D12_INTERNAL_DestroySwapchain anchor"
    destroy_replacement = """    if (!g_sgt_swapchain_destroy || !g_sgt_swapchain_destroy(windowData->swapchain)) {
        IDXGISwapChain_Release(windowData->swapchain);
    }
    windowData->swapchain = NULL;"""
    d3d = d3d.replace(destroy_anchor, destroy_replacement, 1)

    # Hook D3D12_INTERNAL_CreateSwapchain
    create_anchor = """    // Create the swapchain!
    res = IDXGIFactory4_CreateSwapChainForHwnd(
        renderer->factory,
        (IUnknown *)renderer->commandQueue,
        dxgiHandle,
        &swapchainDesc,
        &fullscreenDesc,
        NULL,
        &swapchain);
    CHECK_D3D12_ERROR_AND_RETURN("Could not create swapchain", false);

    res = IDXGISwapChain1_QueryInterface(
        swapchain,
        D3D_GUID(D3D_IID_IDXGISwapChain3),
        (void **)&swapchain3);
    IDXGISwapChain1_Release(swapchain);
    CHECK_D3D12_ERROR_AND_RETURN("Could not create IDXGISwapChain3", false);

    if (swapchainComposition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
        res = IDXGISwapChain3_SetColorSpace1(
            swapchain3,
            SwapchainCompositionToColorSpace[swapchainComposition]);
        if (FAILED(res)) {
            IDXGISwapChain3_Release(swapchain3);
            CHECK_D3D12_ERROR_AND_RETURN("Could not set swapchain colorspace", false);
        }
    }"""
    assert d3d.count(create_anchor) == 1, "Unexpected D3D12_INTERNAL_CreateSwapchain anchor"
    create_replacement = """    // Create the swapchain!
    swapchain3 = NULL;
    if (g_sgt_swapchain_create) {
        RECT clientRect = {0, 0, 1, 1};
        if (GetClientRect(dxgiHandle, &clientRect)) {
            swapchainDesc.Width = (UINT)((clientRect.right > clientRect.left) ? (clientRect.right - clientRect.left) : 1);
            swapchainDesc.Height = (UINT)((clientRect.bottom > clientRect.top) ? (clientRect.bottom - clientRect.top) : 1);
        }
        swapchain3 = (IDXGISwapChain3 *)g_sgt_swapchain_create(
            renderer->device,
            renderer->commandQueue,
            renderer->factory,
            dxgiHandle,
            &swapchainDesc,
            &fullscreenDesc);
    }
    if (!swapchain3) {
        swapchainDesc.Width = 0;
        swapchainDesc.Height = 0;
        res = IDXGIFactory4_CreateSwapChainForHwnd(
            renderer->factory,
            (IUnknown *)renderer->commandQueue,
            dxgiHandle,
            &swapchainDesc,
            &fullscreenDesc,
            NULL,
            &swapchain);
        CHECK_D3D12_ERROR_AND_RETURN("Could not create swapchain", false);

        res = IDXGISwapChain1_QueryInterface(
            swapchain,
            D3D_GUID(D3D_IID_IDXGISwapChain3),
            (void **)&swapchain3);
        IDXGISwapChain1_Release(swapchain);
        CHECK_D3D12_ERROR_AND_RETURN("Could not create IDXGISwapChain3", false);
    }

    if (swapchainComposition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
        res = IDXGISwapChain3_SetColorSpace1(
            swapchain3,
            SwapchainCompositionToColorSpace[swapchainComposition]);
        if (FAILED(res)) {
            if (!g_sgt_swapchain_destroy || !g_sgt_swapchain_destroy(swapchain3)) {
                IDXGISwapChain3_Release(swapchain3);
            }
            CHECK_D3D12_ERROR_AND_RETURN("Could not set swapchain colorspace", false);
        }
    }"""
    d3d = d3d.replace(create_anchor, create_replacement, 1)

    d3d_path.write_text(d3d)

# SDL has submitted the back buffer here. Keep the optional hook separate
# from v1 so older SDL builds can still use frame generation.
if "SDL_SGT_SetD3D12BeforePresent_v1" not in d3d:
    anchor = "static SGTSwapchainDestroyHook g_sgt_swapchain_destroy = NULL;"
    present = "        res = IDXGISwapChain_Present("
    assert d3d.count(anchor) == 1 and d3d.count(present) == 1, "Unexpected D3D12 present path"
    d3d = d3d.replace(anchor, anchor + """
typedef void (SDLCALL *SGTBeforePresentHook)(void *swapchain);
static SGTBeforePresentHook g_sgt_before_present = NULL;

__declspec(dllexport) void SDLCALL SDL_SGT_SetD3D12BeforePresent_v1(SGTBeforePresentHook hook)
{
    g_sgt_before_present = hook;
}
""")
    d3d = d3d.replace(present, """        if (g_sgt_before_present) {
            g_sgt_before_present(windowData->swapchain);
        }
""" + present)
    d3d_path.write_text(d3d)

print("SDL Vulkan + D3D12 frame generation bridges ready")

# --- After-present marker, and HDR10 output for frame generators that reject scRGB ---
d3d = d3d_path.read_text()
v2_marker = "// SGT frame generation presentation v2"
if v2_marker not in d3d:
    changes = [
        (
            "__declspec(dllexport) void SDLCALL SDL_SGT_SetD3D12SwapchainHooks_v1(",
            v2_marker
            + """.
typedef void (SDLCALL *SGTAfterPresentHook)(void *swapchain, long result);
static SGTAfterPresentHook g_sgt_after_present = NULL;

__declspec(dllexport) void SDLCALL SDL_SGT_SetD3D12AfterPresent_v1(SGTAfterPresentHook hook)
{
    g_sgt_after_present = hook;
}

__declspec(dllexport) void SDLCALL SDL_SGT_SetD3D12SwapchainHooks_v1(""",
        ),
        (
            "    if (swapchainComposition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) {\n        return true;",
            """    // A hooked swapchain is validated when the frame generator creates it.
    if (swapchainComposition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR ||
        (swapchainComposition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084 && g_sgt_swapchain_create)) {
        return true;""",
        ),
        (
            "        renderer->sgtLastPresentHR = (Sint64)(Uint32)res;\n",
            """        renderer->sgtLastPresentHR = (Sint64)(Uint32)res;
        if (g_sgt_after_present) {
            g_sgt_after_present(windowData->swapchain, (long)res);
        }
""",
        ),
    ]
    for old, new in changes:
        assert d3d.count(old) == 1, f"Unexpected presentation v2 anchor: {old[:70]}"
        d3d = d3d.replace(old, new, 1)
    d3d_path.write_text(d3d)

render_path = root / "src/render/gpu/SDL_render_gpu.c"
render = render_path.read_text()
if v2_marker not in render:
    fetch_format = "SDL_GetGPUSwapchainTextureFormat(data->device, renderer->window)"
    fetch_window_format = "SDL_GetGPUSwapchainTextureFormat(data->device, window)"
    changes = [
        (
            "static bool CreateBackbuffer(GPU_RenderData *data, Uint32 w, Uint32 h, SDL_GPUTextureFormat fmt)",
            v2_marker
            + """. The game replaces the last blit to convert
// the linear scRGB back buffer into the HDR10 swapchain.
typedef bool (SDLCALL *SGTPresentConversion)(SDL_GPUCommandBuffer *command_buffer, SDL_GPUTexture *source,
    SDL_GPUTexture *target, Uint32 width, Uint32 height);
static SGTPresentConversion g_sgt_present_conversion = NULL;

#ifdef _WIN32
__declspec(dllexport)
#endif
void SDLCALL SDL_SGT_SetGPUPresentConversion_v1(SGTPresentConversion conversion)
{
    g_sgt_present_conversion = conversion;
}

static bool SGT_ConvertsPresent(GPU_RenderData *data)
{
    return g_sgt_present_conversion && data->swapchain.composition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084;
}

static SDL_GPUTextureFormat SGT_BackbufferFormat(GPU_RenderData *data, SDL_Window *window)
{
    return SGT_ConvertsPresent(data) ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
                                     : SDL_GetGPUSwapchainTextureFormat(data->device, window);
}

static SDL_GPUSwapchainComposition SGT_LinearComposition(void)
{
    return g_sgt_present_conversion ? SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084
                                    : SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR;
}

static bool CreateBackbuffer(GPU_RenderData *data, Uint32 w, Uint32 h, SDL_GPUTextureFormat fmt)""",
        ),
        (
            "            SDL_BlitGPUTexture(data->state.command_buffer, &blit_info);\n\n            SDL_SubmitGPUCommandBuffer",
            """            if (!SGT_ConvertsPresent(data) ||
                !g_sgt_present_conversion(data->state.command_buffer, data->backbuffer.texture, swapchain,
                    swapchain_texture_width, swapchain_texture_height)) {
                SDL_BlitGPUTexture(data->state.command_buffer, &blit_info);
            }

            SDL_SubmitGPUCommandBuffer""",
        ),
        (fetch_format, "SGT_BackbufferFormat(data, renderer->window)"),
        (fetch_window_format, "SGT_BackbufferFormat(data, window)"),
        (
            "        ? SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR : SDL_GPU_SWAPCHAINCOMPOSITION_SDR;",
            "        ? SGT_LinearComposition() : SDL_GPU_SWAPCHAINCOMPOSITION_SDR;",
        ),
        (
            "            data->swapchain.composition = SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR;",
            "            data->swapchain.composition = SGT_LinearComposition();",
        ),
    ]
    # Count the format queries before the helper adds one of its own.
    assert render.count(fetch_format) == 1 and render.count(fetch_window_format) == 1
    for old, new in changes[1:] + changes[:1]:
        assert render.count(old) == 1, f"Unexpected present conversion anchor: {old[:70]}"
        render = render.replace(old, new, 1)
    render_path.write_text(render)
