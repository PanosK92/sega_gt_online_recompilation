"""Bounded command-buffer-local resource lookup for the pinned SDL D3D12 backend.

The original owning arrays and reference counts remain authoritative. Hash collisions
and a full probe window fall back to the original linear scan. No shared resource
object is modified; parallel command recording keeps independent lookup tables.
"""
import sys
from pathlib import Path

p = Path(sys.argv[1]) / "src/gpu/d3d12/SDL_gpu_d3d12.c"
s = p.read_text()
marker = "// SGT command-local resource tracking cache"
if marker not in s:
    anchors = [
        ("    // Presentation data\n", "    void *sgtTrackedResources[4096];\n    bool sgtTrackResources;\n\n    // Presentation data\n"),
        ("    // Set the bind state\n", "    commandBuffer->sgtTrackResources = !SDL_GetHintBoolean(\"sgt.disable_resource_tracking_cache\", false);\n    SDL_zeroa(commandBuffer->sgtTrackedResources);\n\n    // Set the bind state\n"),
    ]
    helper = r"""// 0: collision fallback, 1: already retained, 2: newly inserted.
static int SGT_D3D12_TrackResource(D3D12CommandBuffer *commandBuffer, void *resource)
{
    if (!commandBuffer->sgtTrackResources) return 0;
    const uintptr_t key = (uintptr_t)resource;
    const Uint32 hash = (Uint32)((key >> 4) ^ (key >> 17));
    for (Uint32 probe = 0; probe < 16; ++probe) {
        void **slot = &commandBuffer->sgtTrackedResources[(hash + probe) & 4095];
        if (*slot == resource) return 1;
        if (*slot == NULL) {
            *slot = resource;
            return 2;
        }
    }
    return 0;
}

"""
    anchor = "#define TRACK_RESOURCE(resource, type, array, count, capacity)"
    if s.count(anchor) != 1:
        raise RuntimeError("Unexpected resource tracking macro")
    start = s.index(anchor)
    end = s.index("static void D3D12_INTERNAL_TrackTexture", start)
    macro = s[start:end]
    lines = macro.splitlines()
    loop = next(i for i, line in enumerate(lines) if "for (i = 0;" in line)
    lines[loop:loop] = [
        "    const int sgtTracked = SGT_D3D12_TrackResource(commandBuffer, resource); " + chr(92),
        "    if (sgtTracked == 1) return; " + chr(92),
        "    if (sgtTracked == 0) " + chr(92),
    ]
    s = s[:start] + helper + "\n".join(lines) + "\n\n" + s[end:]
    for old, new in anchors:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected patch anchor: {old!r}")
        s = s.replace(old, new, 1)
    p.write_text(marker + "\n" + s)
print("SDL command-local resource tracking cache applied")

# D3D12 stores the vertex stride in the buffer view. The same buffer and
# offset may be reused across pipelines with different vertex layouts.
s = p.read_text()
anchor = "    d3d12CommandBuffer->currentGraphicsPipeline = pipeline;"
fix = """    if (d3d12CommandBuffer->vertexBufferCount &&
        (!d3d12CommandBuffer->currentGraphicsPipeline ||
         SDL_memcmp(d3d12CommandBuffer->currentGraphicsPipeline->vertexStrides,
                    pipeline->vertexStrides, d3d12CommandBuffer->vertexBufferCount * sizeof(Uint32)) != 0)) {
        d3d12CommandBuffer->needVertexBufferBind = true;
    }
"""
if fix not in s:
    if s.count(anchor) != 1:
        raise RuntimeError("Unexpected D3D12 graphics pipeline binding")
    p.write_text(s.replace(anchor, fix + anchor))

# Pipeline changes with the same D3D12 root signature retain all root arguments.
# Descriptor heap rollover and explicit resource updates set their own dirty flags.
s = p.read_text()
if "sgtRootSignatureReuses" not in s:
    start = s.index("static void D3D12_BindGraphicsPipeline(")
    end = s.index("static void D3D12_BindVertexBuffers(", start)
    bind = s[start:end]
    assignment = "    d3d12CommandBuffer->currentGraphicsPipeline = pipeline;"
    root = "    ID3D12GraphicsCommandList_SetGraphicsRootSignature("
    topology = "    ID3D12GraphicsCommandList_IASetPrimitiveTopology("
    first = bind.index(root)
    last = bind.index("    for (i = 0; i < pipeline->header.num_vertex_uniform_buffers", first)
    state = bind[first:last]
    signature, primitive, dirty = state.split("\n", 2)
    if not primitive.startswith(topology) or bind.count(assignment) != 1:
        raise RuntimeError("Unexpected SDL root signature binding")
    indented = "\n".join("    " + line if line else "" for line in dirty.strip("\n").splitlines())
    state = ("    if (!previous || previous->rootSignature->handle != pipeline->rootSignature->handle) {\n"
             "    " + signature + "\n" + indented + "\n"
             "    } else {\n        d3d12CommandBuffer->sgtRootSignatureReuses++;\n    }\n"
             "    if (!previous || previous->primitiveType != pipeline->primitiveType) {\n"
             "    " + primitive + "\n    }\n\n")
    bind = bind[:first] + state + bind[last:]
    bind = bind.replace(assignment, "    D3D12GraphicsPipeline *previous = d3d12CommandBuffer->currentGraphicsPipeline;\n" + assignment)
    s = s[:start] + bind + s[end:]
    for anchor, replacement in [
        ("    bool needVertexBufferBind;", "    Uint32 sgtRootSignatureReuses;\n    bool needVertexBufferBind;"),
        ("    Uint64 sgtFrequency, sgtNanoseconds, sgtPresents;",
         "    Uint64 sgtFrequency, sgtNanoseconds, sgtPresents, sgtRootSignatureReuses;"),
        ("    // Perform deferred texture data copies",
         """    if (!cancel) {
        renderer->sgtRootSignatureReuses += commandBuffer->sgtRootSignatureReuses;
        if (commandBuffer->common.sgt_frame_end) {
            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.root_signature_reuses", renderer->sgtRootSignatureReuses);
        }
    }
    commandBuffer->sgtRootSignatureReuses = 0;
    // Perform deferred texture data copies"""),
    ]:
        if s.count(anchor) != 1:
            raise RuntimeError(f"Unexpected SDL graphics binding anchor: {anchor!r}")
        s = s.replace(anchor, replacement)
    p.write_text(s)
# D3D12 draw-only upload buffers. SDL retains each backing through its normal
# command-buffer resource tracking. The port appends disjoint byte ranges.
if "SGT_CreateMappedDrawBuffer" not in s:
    bridge = r"""static SDL_GPUBuffer * SDLCALL SGT_CreateMappedDrawBuffer(
    SDL_GPUDevice *device, SDL_GPUBufferUsageFlags usage, Uint32 size)
{
    if (usage != SDL_GPU_BUFFERUSAGE_VERTEX && usage != SDL_GPU_BUFFERUSAGE_INDEX &&
        usage != SDL_GPU_BUFFERUSAGE_INDIRECT && usage != SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ) {
        SDL_SetError("Invalid mapped draw buffer usage");
        return NULL;
    }
    return (SDL_GPUBuffer *)D3D12_INTERNAL_CreateBufferContainer(
        (D3D12Renderer *)device->driverData, usage, size, D3D12_BUFFER_TYPE_UPLOAD, NULL);
}

static void * SDLCALL SGT_MapDrawBuffer(SDL_GPUDevice *device, SDL_GPUBuffer *buffer, bool cycle)
{
    D3D12BufferContainer *container = (D3D12BufferContainer *)buffer;
    if (cycle && SDL_GetAtomicInt(&container->activeBuffer->referenceCount) > 0) {
        D3D12_INTERNAL_CycleActiveBuffer((D3D12Renderer *)device->driverData, container);
        if (SDL_GetAtomicInt(&container->activeBuffer->referenceCount) > 0) {
            SDL_SetError("Unable to cycle mapped draw buffer");
            return NULL;
        }
    }
    return container->activeBuffer->mapPointer;
}

"""
    for anchor, replacement in [
        ("static void *D3D12_MapTransferBuffer(", bridge + "static void *D3D12_MapTransferBuffer("),
        ("heapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;\n        heapProperties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;\n        heapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;\n        heapFlags = D3D12_HEAP_FLAG_NONE;\n        initialState = D3D12_RESOURCE_STATE_GENERIC_READ;",
         "const bool gpuUpload = (usageFlags && renderer->GPUUploadHeapSupported);\n        heapProperties.Type = gpuUpload ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_UPLOAD;\n        heapProperties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;\n        heapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;\n        heapFlags = D3D12_HEAP_FLAG_NONE;\n        if (!gpuUpload) {\n            initialState = D3D12_RESOURCE_STATE_GENERIC_READ;\n        }"),
        ("if (type == D3D12_BUFFER_TYPE_GPU || type == D3D12_BUFFER_TYPE_UNIFORM) {",
         "if (type == D3D12_BUFFER_TYPE_GPU || type == D3D12_BUFFER_TYPE_UNIFORM || (type == D3D12_BUFFER_TYPE_UPLOAD && usageFlags)) {"),
        ("    // Create the SDL_GPU Device\n",
         '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.create_draw_buffer", (void *)SGT_CreateMappedDrawBuffer);\n'
         '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.map_draw_buffer", (void *)SGT_MapDrawBuffer);\n'
         "    // Create the SDL_GPU Device\n"),
    ]:
        if s.count(anchor) != 1:
            raise RuntimeError(f"Unexpected SDL mapped buffer anchor: {anchor!r}")
        s = s.replace(anchor, replacement)
    p.write_text(s)

# Fragment texture views are immutable while the recording command holds their textures.
if "sgtViewTables[64]" not in s:
    member = "    D3D12_GPU_DESCRIPTOR_HANDLE sgtSamplerTableGPU;"
    cleanup = "    commandBuffer->sgtSamplerTableHeap = NULL;\n\n    // Uniform buffers are now available"
    copy_views = """            D3D12_INTERNAL_WriteGPUDescriptors(
                commandBuffer,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                cpuHandles,
                graphicsPipeline->header.num_fragment_samplers,
                &gpuDescriptorHandle);"""
    view_members = """
    struct {
        void *heap;
        Uint32 count;
        D3D12_CPU_DESCRIPTOR_HANDLE views[4];
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    } sgtViewTables[64];"""
    lookup = """            const size_t first = cpuHandles[0].ptr;
            const size_t last = cpuHandles[count - 1].ptr;
            const Uint32 slot = (Uint32)((first >> 5) ^ (first >> 13) ^ (last >> 8) ^ count) & 63;
            void *viewHeap = commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
            if (count <= 4 && commandBuffer->sgtViewTables[slot].heap == viewHeap &&
                commandBuffer->sgtViewTables[slot].count == count &&
                SDL_memcmp(commandBuffer->sgtViewTables[slot].views, cpuHandles, count * sizeof(*cpuHandles)) == 0) {
                gpuDescriptorHandle = commandBuffer->sgtViewTables[slot].gpu;
            } else {
                D3D12_INTERNAL_WriteGPUDescriptors(commandBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                                    cpuHandles, count, &gpuDescriptorHandle);
                if (count <= 4) {
                    commandBuffer->sgtViewTables[slot].heap = viewHeap;
                    commandBuffer->sgtViewTables[slot].count = count;
                    SDL_memcpy(commandBuffer->sgtViewTables[slot].views, cpuHandles, count * sizeof(*cpuHandles));
                    commandBuffer->sgtViewTables[slot].gpu = gpuDescriptorHandle;
                }
            }"""
    for anchor, replacement in [(member, member + view_members), (copy_views, lookup),
                                (cleanup, "    SDL_zeroa(commandBuffer->sgtViewTables);\n" + cleanup)]:
        if s.count(anchor) != 1:
            raise RuntimeError(f"Unexpected SDL view table anchor: {anchor!r}")
        s = s.replace(anchor, replacement)
    p.write_text(s)

# A track-lighting draw reads the same constants in both shader stages. The
# command buffer owns each uniform allocation until GPU execution completes.
if "SGT_ShareVertexUniform" not in s:
    bridge = """static bool SDLCALL SGT_ShareVertexUniform(SDL_GPUCommandBuffer *cmd, Uint32 vertexSlot, Uint32 fragmentSlot)
{
    D3D12CommandBuffer *commandBuffer = (D3D12CommandBuffer *)cmd;
    if (vertexSlot >= MAX_UNIFORM_BUFFERS_PER_STAGE || fragmentSlot >= MAX_UNIFORM_BUFFERS_PER_STAGE) {
        return false;
    }
    D3D12UniformBuffer *source = commandBuffer->vertexUniformBuffers[vertexSlot];
    if (!source) {
        return false;
    }
    commandBuffer->sgtFragmentUniformAddress[fragmentSlot] = source->buffer->virtualAddress + source->drawOffset;
    commandBuffer->needFragmentUniformBufferBind[fragmentSlot] = true;
    return true;
}

"""
    member = "    D3D12UniformBuffer *vertexUniformBuffers[MAX_UNIFORM_BUFFERS_PER_STAGE];"
    push = """    } else if (shaderStage == SDL_GPU_SHADERSTAGE_FRAGMENT) {
        if (commandBuffer->fragmentUniformBuffers[slotIndex] == NULL) {"""
    address = "commandBuffer->fragmentUniformBuffers[i]->buffer->virtualAddress + commandBuffer->fragmentUniformBuffers[i]->drawOffset);"
    cleanup = "    SDL_zeroa(commandBuffer->sgtViewTables);"
    for anchor, replacement in [
        (member, member + "\n    D3D12_GPU_VIRTUAL_ADDRESS sgtFragmentUniformAddress[MAX_UNIFORM_BUFFERS_PER_STAGE];"),
        ("static void D3D12_PushVertexUniformData(", bridge + "static void D3D12_PushVertexUniformData("),
        (push, push.replace("        if (", "        commandBuffer->sgtFragmentUniformAddress[slotIndex] = 0;\n        if (")),
        (address, "commandBuffer->sgtFragmentUniformAddress[i] ? commandBuffer->sgtFragmentUniformAddress[i] :\n                    " + address),
        (cleanup, cleanup + "\n    SDL_zeroa(commandBuffer->sgtFragmentUniformAddress);"),
        ("    // Create the SDL_GPU Device\n", '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.share_vertex_uniform", (void *)SGT_ShareVertexUniform);\n    // Create the SDL_GPU Device\n'),
    ]:
        if s.count(anchor) != 1:
            raise RuntimeError(f"Unexpected SDL shared uniform anchor: {anchor!r}")
        s = s.replace(anchor, replacement)
    p.write_text(s)

# Empty Xbox semaphore releases need an ordered D3D12 queue signal.
if "SGT_SignalQueue" not in s:
    release = """static void SGT_CollectQueueSignals(D3D12Renderer *renderer, bool destroying)
{
    while (renderer->sgtFirstSignal) {
        D3D12Fence *fence = renderer->sgtFirstSignal;
        if (!destroying && !D3D12_QueryFence((SDL_GPURenderer *)renderer, (SDL_GPUFence *)fence)) {
            break;
        }
        renderer->sgtFirstSignal = fence->sgtNextSignal;
        D3D12_ReleaseFence((SDL_GPURenderer *)renderer, (SDL_GPUFence *)fence);
    }
    if (!renderer->sgtFirstSignal) {
        renderer->sgtLastSignal = NULL;
    }
}

"""
    signal = """static SDL_GPUFence * SDLCALL SGT_SignalQueue(SDL_GPUDevice *device)
{
    D3D12Renderer *renderer = (D3D12Renderer *)device->driverData;
    SDL_LockMutex(renderer->submitLock);
    SGT_CollectQueueSignals(renderer, false);
    D3D12Fence *fence = D3D12_INTERNAL_AcquireFence(renderer);
    if (fence) {
        HRESULT result = ID3D12CommandQueue_Signal(renderer->commandQueue, fence->handle, D3D12_FENCE_SIGNAL_VALUE);
        if (FAILED(result)) {
            D3D12_INTERNAL_SetError(renderer, "Failed to signal the graphics queue", result);
            D3D12_ReleaseFence((SDL_GPURenderer *)renderer, (SDL_GPUFence *)fence);
            fence = NULL;
        } else {
            // Hold the pooled fence until the signal completes, even if the
            // caller releases its handle immediately.
            (void)SDL_AtomicIncRef(&fence->referenceCount);
            fence->sgtNextSignal = NULL;
            if (renderer->sgtLastSignal) {
                renderer->sgtLastSignal->sgtNextSignal = fence;
            } else {
                renderer->sgtFirstSignal = fence;
            }
            renderer->sgtLastSignal = fence;
        }
    }
    SDL_UnlockMutex(renderer->submitLock);
    return (SDL_GPUFence *)fence;
}

"""
    for anchor, replacement in [
        ("    HANDLE event; // used for blocking", "    struct D3D12Fence *sgtNextSignal;\n    HANDLE event; // used for blocking"),
        ("    Uint32 availableFenceCount;", "    D3D12Fence *sgtFirstSignal, *sgtLastSignal;\n    Uint32 availableFenceCount;"),
        ("static void D3D12_INTERNAL_DestroyDescriptorHeap(", release + "static void D3D12_INTERNAL_DestroyDescriptorHeap("),
        ("    // Flush any remaining GPU work...\n    D3D12_Wait((SDL_GPURenderer *)renderer);",
         "    // Flush any remaining GPU work...\n    D3D12_Wait((SDL_GPURenderer *)renderer);\n    SGT_CollectQueueSignals(renderer, true);"),
        ("static bool D3D12_INTERNAL_AllocateCommandBuffer(", signal + "static bool D3D12_INTERNAL_AllocateCommandBuffer("),
        ("    // Create the SDL_GPU Device\n", '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.signal_queue", (void *)SGT_SignalQueue);\n    // Create the SDL_GPU Device\n'),
    ]:
        if s.count(anchor) != 1:
            raise RuntimeError(f"Unexpected SDL queue signal anchor: {anchor!r}")
        s = s.replace(anchor, replacement)
    p.write_text(s)

if "SGT_RetireSubmittedCommands" not in s:
    # Submit appends in graphics-queue order under submitLock. Every signal
    # follows the preceding command list, so an incomplete head bounds the
    # completed prefix. Wait-for-idle can retire the entire queue.
    removal_start = s.index("    // Remove this command buffer from the submitted list")
    removal_end = s.index("    return true;", removal_start)
    s = s[:removal_start] + s[removal_end:]
    helper = """static bool SGT_RetireSubmittedCommands(D3D12Renderer *renderer, bool idle)
{
    Uint32 inspected = 0;
    Uint32 retained = 0;
    const Uint32 count = renderer->submittedCommandBufferCount;
    while (inspected < count) {
        D3D12CommandBuffer *command = renderer->submittedCommandBuffers[inspected];
        if (!idle && ID3D12Fence_GetCompletedValue(command->inFlightFence->handle) != D3D12_FENCE_SIGNAL_VALUE) {
            renderer->sgtSkippedFencePolls += count - inspected - 1;
            break;
        }
        inspected++;
        if (!D3D12_INTERNAL_CleanCommandBuffer(renderer, command, false)) {
            renderer->submittedCommandBuffers[retained++] = command;
        }
    }
    if (inspected > retained) {
        SDL_memmove(renderer->submittedCommandBuffers + retained,
                    renderer->submittedCommandBuffers + inspected,
                    (count - inspected) * sizeof(*renderer->submittedCommandBuffers));
        renderer->submittedCommandBufferCount -= inspected - retained;
    }
    return retained == 0;
}

"""
    poll = """    // Check for cleanups
    for (Sint32 i = renderer->submittedCommandBufferCount - 1; i >= 0; i -= 1) {
        Uint64 fenceValue = ID3D12Fence_GetCompletedValue(
            renderer->submittedCommandBuffers[i]->inFlightFence->handle);

        if (fenceValue == D3D12_FENCE_SIGNAL_VALUE) {
            result &= D3D12_INTERNAL_CleanCommandBuffer(
                renderer,
                renderer->submittedCommandBuffers[i],
                false);
        }
    }"""
    drain = """    // Clean up
    for (Sint32 i = renderer->submittedCommandBufferCount - 1; i >= 0; i -= 1) {
        result &= D3D12_INTERNAL_CleanCommandBuffer(renderer, renderer->submittedCommandBuffers[i], false);
    }"""
    for before, after, expected in [
        ("static bool D3D12_Submit(\n", helper + "static bool D3D12_Submit(\n", 1),
        (poll, "    result &= SGT_RetireSubmittedCommands(renderer, false);", 2),
        (drain, "    result &= SGT_RetireSubmittedCommands(renderer, true);", 1),
        ("    Uint32 submittedCommandBufferCount;", "    Uint64 sgtSkippedFencePolls;\n    Uint32 submittedCommandBufferCount;", 1),
        ('            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.root_signature_reuses"',
         '            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.skipped_fence_polls", renderer->sgtSkippedFencePolls);\n            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.root_signature_reuses"', 1),
    ]:
        if s.count(before) != expected:
            raise RuntimeError(f"Unexpected SDL command retirement anchor: {before!r}")
        s = s.replace(before, after)
    p.write_text(s)

if "SGT_SubmitCommandBuffer" not in s:
    # The queue and the caller each retain the fence. A caller may release a
    # signaled fence before the command buffer reaches the cleanup sweep.
    signature = "static bool D3D12_Submit(\n    SDL_GPUCommandBuffer *commandBuffer)\n{"
    start = s.index(signature)
    end = s.index("static bool D3D12_Cancel(", start)
    submit = s[start:s.index("static SDL_GPUFence *D3D12_SubmitAndAcquireFence(", start)]
    retire = "    result &= SGT_RetireSubmittedCommands(renderer, false);"
    if submit.count(retire) != 1:
        raise RuntimeError("Unexpected SDL submission cleanup")
    submit = submit.replace(signature, """static bool SGT_SubmitCommandBuffer(
    SDL_GPUCommandBuffer *commandBuffer,
    SDL_GPUFence **callerFence)
{""")
    submit = submit.replace(retire, """    if (callerFence && result) {
        *callerFence = (SDL_GPUFence *)d3d12CommandBuffer->inFlightFence;
        (void)SDL_AtomicIncRef(&d3d12CommandBuffer->inFlightFence->referenceCount);
    }
""" + retire + """
    if (callerFence && *callerFence && !result) {
        D3D12_ReleaseFence((SDL_GPURenderer *)renderer, *callerFence);
        *callerFence = NULL;
    }""")
    wrappers = """static bool D3D12_Submit(SDL_GPUCommandBuffer *commandBuffer)
{
    return SGT_SubmitCommandBuffer(commandBuffer, NULL);
}

static SDL_GPUFence *D3D12_SubmitAndAcquireFence(SDL_GPUCommandBuffer *commandBuffer)
{
    SDL_GPUFence *fence = NULL;
    SGT_SubmitCommandBuffer(commandBuffer, &fence);
    return fence;
}

"""
    s = s[:start] + submit + wrappers + s[end:]
    p.write_text(s)

if "sgtRetireValue" not in s:
    # One native graphics queue establishes a total order. SDL handles retain
    # immutable completion values even when later work advances the timeline.
    def section(start, end, body, offset=0):
        global s
        a = s.index(start, offset)
        s = s[:a] + body + s[s.index(end, a):]

    section("    struct D3D12Fence *sgtNextSignal;", "    SDL_AtomicInt referenceCount;", "    Uint64 value;\n")
    s = s.replace("    D3D12Fence *sgtFirstSignal, *sgtLastSignal;",
                  "    ID3D12Fence *sgtQueueTimeline;\n    Uint64 sgtLastQueueValue, sgtSharedListSignals;\n    Uint32 sgtUnsignaledLists;")
    section("    return ID3D12Fence_GetCompletedValue(d3d12Fence->handle)", "static void D3D12_INTERNAL_DestroyDescriptorHeap", """    Uint64 completed = ID3D12Fence_GetCompletedValue(d3d12Fence->handle);
    return completed != SDL_MAX_UINT64 && completed >= d3d12Fence->value;
}

""")
    destroy = s.index("static void D3D12_INTERNAL_DestroyFence(")
    section("    if (fence->handle)", "    SDL_free(fence);", "", destroy)
    s = s.replace("    SDL_free(renderer->availableFences);", """    SDL_free(renderer->availableFences);
    if (renderer->sgtQueueTimeline) {
        ID3D12Fence_Release(renderer->sgtQueueTimeline);
    }""")
    s = s.replace("    SGT_CollectQueueSignals(renderer, true);\n", "")
    acquire = s.index("static D3D12Fence *D3D12_INTERNAL_AcquireFence(")
    section("    ID3D12Fence *handle;", "    SDL_UnlockMutex(renderer->fenceLock);\n\n    (void)SDL_AtomicIncRef", """    SDL_LockMutex(renderer->fenceLock);
    if (renderer->availableFenceCount) {
        fence = renderer->availableFences[--renderer->availableFenceCount];
    } else {
        fence = (D3D12Fence *)SDL_calloc(1, sizeof(*fence));
        if (!fence) {
            SDL_UnlockMutex(renderer->fenceLock);
            return NULL;
        }
        fence->handle = renderer->sgtQueueTimeline;
    }
""", acquire)
    signal = s.index("static SDL_GPUFence * SDLCALL SGT_SignalQueue")
    s = s[:signal]+"""// Called with submitLock held, in ExecuteCommandLists order.
static HRESULT SGT_SignalFence(D3D12Renderer *renderer, D3D12Fence *fence)
{
    renderer->sgtUnsignaledLists = 0;
    fence->value = ++renderer->sgtLastQueueValue;
    return ID3D12CommandQueue_Signal(renderer->commandQueue, fence->handle, fence->value);
}

static bool SGT_WaitForValue(D3D12Renderer *renderer, ID3D12Fence *timeline, Uint64 value)
{
    Uint64 completed = ID3D12Fence_GetCompletedValue(timeline);
    if (completed == SDL_MAX_UINT64) {
        return SDL_SetError("D3D12 queue timeline device removed");
    }
    if (completed >= value) {
        return true;
    }
    // A null event makes DirectX block for this exact completion value.
    HRESULT res = ID3D12Fence_SetEventOnCompletion(timeline, value, NULL);
    if (FAILED(res)) {
        D3D12_INTERNAL_SetError(renderer, "Waiting for queue timeline failed", res);
        return false;
    }
    if (ID3D12Fence_GetCompletedValue(timeline) == SDL_MAX_UINT64) {
        return SDL_SetError("D3D12 queue timeline device removed");
    }
    return true;
}

"""+s[signal:]
    s = s.replace("    SGT_CollectQueueSignals(renderer, false);\n", "")
    s = s.replace("ID3D12CommandQueue_Signal(renderer->commandQueue, fence->handle, D3D12_FENCE_SIGNAL_VALUE)",
                  "SGT_SignalFence(renderer, fence)")
    section("        } else {\n            // Hold the pooled fence", "    SDL_UnlockMutex(renderer->submitLock);",
            "        }\n    }\n")
    s = s.replace("    while (inspected < count) {", """    Uint64 completed = !idle && count ? ID3D12Fence_GetCompletedValue(renderer->sgtQueueTimeline) : 0;
    while (inspected < count) {""")
    s = s.replace("ID3D12Fence_GetCompletedValue(command->inFlightFence->handle) != D3D12_FENCE_SIGNAL_VALUE",
                  "(completed == SDL_MAX_UINT64 || completed < command->sgtRetireValue)")
    idle = s.index("    // Insert a signal into the end of the command queue...")
    section("    // Insert a signal", "    D3D12_ReleaseFence(", """    res = SGT_SignalFence(renderer, fence);
        if (FAILED(res) || !SGT_WaitForValue(renderer, fence->handle, fence->value)) {
            if (FAILED(res)) D3D12_INTERNAL_SetError(renderer, "Failed to signal idle fence", res);
            D3D12_ReleaseFence(driverData, (SDL_GPUFence *)fence);
            SDL_UnlockMutex(renderer->submitLock);
            return false;
        }
    }

""", idle)
    wait = s.index("    HANDLE *events = SDL_stack_alloc(HANDLE, numFences);")
    section("    D3D12Fence *fence;\n", "    bool result = true;", """    if (!numFences) return SDL_SetError("Expected at least one queue fence");
    SDL_LockMutex(renderer->submitLock);
    // All handles belong to this queue. The earliest value satisfies wait-any,
    // and the latest value satisfies wait-all, including duplicate handles.
    D3D12Fence *first = (D3D12Fence *)fences[0];
    Uint64 value = first->value;
    for (Uint32 i = 1; i < numFences; ++i) {
        Uint64 next = ((D3D12Fence *)fences[i])->value;
        value = waitAll ? SDL_max(value, next) : SDL_min(value, next);
    }
    if (!SGT_WaitForValue(renderer, first->handle, value)) {
        SDL_UnlockMutex(renderer->submitLock);
        return false;
    }
""", s.rindex("static bool D3D12_WaitForFences(", 0, wait))
    s = s.replace("    SDL_stack_free(events);\n", "")
    if any(x in s for x in ("SGT_CollectQueueSignals", "sgtNextSignal", "fence->event", "sgtLastSignal")):
        raise RuntimeError("Unexpected SDL queue fence lifetime")
    s = s.replace("    D3D12Fence *inFlightFence;", "    D3D12Fence *inFlightFence;\n    Uint64 sgtRetireValue;")
    s = s.replace("    // Create indirect command signatures", """    res = ID3D12Device_CreateFence(renderer->device, 0, D3D12_FENCE_FLAG_NONE,
        D3D_GUID(D3D_IID_ID3D12Fence), (void **)&renderer->sgtQueueTimeline);
    if (FAILED(res)) {
        D3D12_INTERNAL_DestroyRenderer(renderer);
        CHECK_D3D12_ERROR_AND_RETURN("Could not create queue timeline", NULL);
    }

    // Create indirect command signatures""")
    s = s.replace("    if (commandBuffer->autoReleaseFence) {", "    if (commandBuffer->autoReleaseFence && commandBuffer->inFlightFence) {")
    prop = '            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.skipped_fence_polls"'
    s = s.replace(prop, '            SDL_SetNumberProperty(renderer->props, "sgt.d3d12.shared_list_signals", renderer->sgtSharedListSignals);\n' + prop)
    start = s.index("    res = ID3D12GraphicsCommandList_QueryInterface(", s.index("static bool SGT_SubmitCommandBuffer("))
    end = s.index("    // Mark the command buffer as submitted", start)
    s = s[:start]+"""    const bool needsHandle = callerFence || d3d12CommandBuffer->presentDataCount;
    if (needsHandle) {
        d3d12CommandBuffer->inFlightFence = D3D12_INTERNAL_AcquireFence(renderer);
        if (!d3d12CommandBuffer->inFlightFence) {
            SDL_UnlockMutex(renderer->submitLock);
            return false;
        }
    }

    // The graphics list owns its base interface for the entire submission.
    commandLists[0] = (ID3D12CommandList *)d3d12CommandBuffer->graphicsCommandList;
    ID3D12CommandQueue_ExecuteCommandLists(renderer->commandQueue, 1, commandLists);

    d3d12CommandBuffer->sgtRetireValue = renderer->sgtLastQueueValue + 1;
    if (needsHandle) {
        res = SGT_SignalFence(renderer, d3d12CommandBuffer->inFlightFence);
    } else if (++renderer->sgtUnsignaledLists >= 4) {
        renderer->sgtUnsignaledLists = 0;
        res = ID3D12CommandQueue_Signal(renderer->commandQueue, renderer->sgtQueueTimeline, ++renderer->sgtLastQueueValue);
    } else {
        ++renderer->sgtSharedListSignals;
        res = S_OK;
    }
    if (FAILED(res)) {
        SDL_UnlockMutex(renderer->submitLock);
        CHECK_D3D12_ERROR_AND_RETURN("Failed to enqueue fence signal!", false);
    }

"""+s[end:]
    p.write_text(s)

# Uniform buffers are CPU-writeable upload memory. The command buffer owns
# them until its queue value retires, including after a uniform slot rolls over.
s = p.read_text()
if "// SGT persistently mapped uniform pool" not in s:
    edits = [
        ("    // Persistently map upload buffers\n    if (type == D3D12_BUFFER_TYPE_UPLOAD) {",
         "    // SGT persistently mapped uniform pool\n"
         "    if (type == D3D12_BUFFER_TYPE_UPLOAD || type == D3D12_BUFFER_TYPE_UNIFORM) {"),
        ("""    HRESULT res = ID3D12Resource_Map(
        uniformBuffer->buffer->handle,
        0,
        NULL,
        (void **)&uniformBuffer->buffer->mapPointer);
    CHECK_D3D12_ERROR_AND_RETURN("Failed to map buffer pool!", NULL);

""", ""),
        ("""        ID3D12Resource_Unmap(
            uniformBuffer->buffer->handle,
            0,
            NULL);
        uniformBuffer->buffer->mapPointer = NULL;

""", ""),
    ]
    for old, new in edits:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected uniform pool patch anchor: {old!r}")
        s = s.replace(old, new)
    start = s.index("    // Unmap uniform buffers", s.index("static bool SGT_SubmitCommandBuffer("))
    end = s.index("    // Transition present textures", start)
    if s[start:end].count("ID3D12Resource_Unmap(") != 2:
        raise RuntimeError("Unexpected uniform unmap loop")
    p.write_text(s[:start] + s[end:])

# A sampled texture and its sampler occupy different D3D12 root tables.
# A root signature change or descriptor heap rollover invalidates both.
s = p.read_text()
if "bool needFragmentSampledViewBind;" not in s:
    edits = [
        ("    bool needFragmentSamplerBind;", "    bool needFragmentSamplerBind;\n    bool needFragmentSampledViewBind;"),
        ("        d3d12CommandBuffer->needFragmentSamplerBind = true;\n        d3d12CommandBuffer->needFragmentStorageTextureBind",
         "        d3d12CommandBuffer->needFragmentSamplerBind = true;\n        d3d12CommandBuffer->needFragmentSampledViewBind = true;\n        d3d12CommandBuffer->needFragmentStorageTextureBind"),
        ("            commandBuffer->needFragmentSamplerBind = true;\n            commandBuffer->needFragmentStorageTextureBind",
         "            commandBuffer->needFragmentSamplerBind = true;\n            commandBuffer->needFragmentSampledViewBind = true;\n            commandBuffer->needFragmentStorageTextureBind"),
        ("= container->activeTexture->srvHandle.cpuHandle;\n            d3d12CommandBuffer->needFragmentSamplerBind = true;",
         "= container->activeTexture->srvHandle.cpuHandle;\n            d3d12CommandBuffer->needFragmentSampledViewBind = true;"),
        ("                graphicsPipeline->rootSignature->fragmentSamplerRootIndex,\n                gpuDescriptorHandle);\n",
         """                graphicsPipeline->rootSignature->fragmentSamplerRootIndex,
                gpuDescriptorHandle);
        }
        commandBuffer->needFragmentSamplerBind = false;
    }

    if (commandBuffer->needFragmentSampledViewBind) {
        if (graphicsPipeline->header.num_fragment_samplers > 0) {
            const Uint32 count = graphicsPipeline->header.num_fragment_samplers;
"""),
        ("                graphicsPipeline->rootSignature->fragmentSamplerTextureRootIndex,\n                gpuDescriptorHandle);\n        }\n        commandBuffer->needFragmentSamplerBind = false;",
         "                graphicsPipeline->rootSignature->fragmentSamplerTextureRootIndex,\n                gpuDescriptorHandle);\n        }\n        commandBuffer->needFragmentSampledViewBind = false;"),
    ]
    for old, new in edits:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected fragment descriptor binding anchor: {old!r}")
        s = s.replace(old, new)
    p.write_text(s)


# Count elapsed time inside fenced submissions from the profiled game thread.
s = p.read_text()
if "SGT_ProfileSubmission" not in s:
    start = s.index("static bool SGT_SubmitCommandBuffer(")
    end = s.index("static bool D3D12_Submit(", start)
    submit = s[start:end]
    edits = [
        ("    // Transition present textures", '''    Uint64 stamp = callerFence && renderer->sgtProfileThread &&
        SDL_GetCurrentThreadID() == renderer->sgtProfileThread ? SDL_GetTicksNS() : 0;
    // Transition present textures'''),
        ("    // Notify the command buffer", "    SGT_ProfileStage(renderer, &stamp, 0);\n    // Notify the command buffer"),
        ("    const bool needsHandle", "    SGT_ProfileStage(renderer, &stamp, 1);\n    const bool needsHandle"),
        ("    // The graphics list owns", "    SGT_ProfileStage(renderer, &stamp, 2);\n    // The graphics list owns"),
        ("    d3d12CommandBuffer->sgtRetireValue =", "    SGT_ProfileStage(renderer, &stamp, 3);\n    d3d12CommandBuffer->sgtRetireValue ="),
        ("    // Mark the command buffer", "    SGT_ProfileStage(renderer, &stamp, 4);\n    // Mark the command buffer"),
        ("    result &= SGT_RetireSubmittedCommands", "    SGT_ProfileStage(renderer, &stamp, 5);\n    result &= SGT_RetireSubmittedCommands"),
        ("    D3D12_INTERNAL_PerformPendingDestroys(renderer);", "    SGT_ProfileStage(renderer, &stamp, 6);\n    D3D12_INTERNAL_PerformPendingDestroys(renderer);\n    SGT_ProfileStage(renderer, &stamp, 7);"),
    ]
    for old, new in edits:
        if submit.count(old) != 1:
            raise RuntimeError(f"Unexpected fenced submission profiling anchor: {old!r}")
        submit = submit.replace(old, new)
    helpers = '''static void SDLCALL SGT_ProfileSubmission(SDL_GPUDevice *device, Uint64 *result)
{
    D3D12Renderer *renderer = (D3D12Renderer *)device->driverData;
    SDL_LockMutex(renderer->submitLock);
    if (result) {
        SDL_memcpy(result, renderer->sgtProfileNs, sizeof(renderer->sgtProfileNs));
        renderer->sgtProfileThread = 0;
    } else {
        SDL_zeroa(renderer->sgtProfileNs);
        renderer->sgtProfileThread = SDL_GetCurrentThreadID();
    }
    SDL_UnlockMutex(renderer->submitLock);
}

static SDL_INLINE void SGT_ProfileStage(D3D12Renderer *renderer, Uint64 *stamp, Uint32 stage)
{
    if (*stamp) {
        const Uint64 now = SDL_GetTicksNS();
        renderer->sgtProfileNs[stage] += now - *stamp;
        *stamp = now;
    }
}

'''
    s = s[:start] + helpers + submit + s[end:]
    field = "    ID3D12Fence *sgtQueueTimeline;"
    prop = '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.signal_queue"'
    if s.count(field) != 1 or s.count(prop) != 1:
        raise RuntimeError("Missing queue profile registration")
    s = s.replace(field, field + "\n    SDL_ThreadID sgtProfileThread;\n    Uint64 sgtProfileNs[8];")
    s = s.replace(prop, '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.profile_submission", (void *)SGT_ProfileSubmission);\n' + prop)
    p.write_text(s)

# Attribute existing hardware timestamp pairs to the list that finished each
# operation. Retirement can occur on another thread or in a later capture.
s = p.read_text()
if "SGT_MarkSubmission" not in s:
    changes = [
        ("    Uint64 sgtProfileNs[8];", "    Uint64 sgtProfileNs[14], sgtCaptureId;"),
        ("    ID3D12QueryHeap *sgtQueries;", "    Uint32 sgtSubmitPurpose;\n    Uint64 sgtCaptureId;\n    ID3D12QueryHeap *sgtQueries;"),
        ("        SDL_zeroa(renderer->sgtProfileNs);", "        ++renderer->sgtCaptureId;\n        SDL_zeroa(renderer->sgtProfileNs);"),
        ("    Uint64 stamp = callerFence", "    d3d12CommandBuffer->sgtCaptureId = renderer->sgtProfileThread ? renderer->sgtCaptureId : 0;\n    Uint64 stamp = callerFence"),
        ("        renderer->sgtNanoseconds += (Uint64)((double)(timestamps[1]-timestamps[0])*1.0e9/(double)renderer->sgtFrequency);",
         """        const Uint64 elapsed = (Uint64)((double)(timestamps[1]-timestamps[0])*1.0e9/(double)renderer->sgtFrequency);
        renderer->sgtNanoseconds += elapsed;
        if (renderer->sgtProfileThread && commandBuffer->sgtCaptureId == renderer->sgtCaptureId) {
            const Uint32 purpose = commandBuffer->common.sgt_frame_end ? 5 : commandBuffer->sgtSubmitPurpose;
            renderer->sgtProfileNs[8 + purpose] += elapsed;
        }"""),
        ("    commandBuffer->sgtRootSignatureReuses = 0;", "    commandBuffer->sgtSubmitPurpose = 0;\n    commandBuffer->sgtRootSignatureReuses = 0;"),
        ("static void SDLCALL SGT_ProfileSubmission(", """static void SDLCALL SGT_MarkSubmission(SDL_GPUCommandBuffer *command, Uint32 purpose)
{
    D3D12CommandBuffer *buffer = (D3D12CommandBuffer *)command;
    buffer->sgtSubmitPurpose = purpose < 5 ? purpose : 0;
}

static void SDLCALL SGT_ProfileSubmission("""),
        ('    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.profile_submission"',
         '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.mark_submission", (void *)SGT_MarkSubmission);\n    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.profile_submission"'),
    ]
    for old, new in changes:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected submission timestamp anchor: {old!r}")
        s = s.replace(old, new)
    p.write_text(s)

# Keep one query slot with each pooled direct command list. Resolve every
# interval into its own retained SDL download buffer before reusing the slot.
s = p.read_text()
if "SGT_BeginOcclusion" not in s:
    field = "    ID3D12QueryHeap *sgtQueries;"
    release = "    if (commandBuffer->sgtQueries) ID3D12QueryHeap_Release(commandBuffer->sgtQueries);"
    anchor = "static void SDLCALL SGT_MarkSubmission("
    prop = '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.mark_submission"'
    for item in (field, release, anchor, prop):
        if s.count(item) != 1:
            raise RuntimeError("Missing DirectX occlusion query anchor")
    s = s.replace(field, field + "\n    ID3D12QueryHeap *sgtOcclusion;")
    s = s.replace(release, release + "\n    if (commandBuffer->sgtOcclusion) ID3D12QueryHeap_Release(commandBuffer->sgtOcclusion);")
    s = s.replace(anchor, """static bool SDLCALL SGT_BeginOcclusion(SDL_GPUCommandBuffer *cmd)
{
    D3D12CommandBuffer *command = (D3D12CommandBuffer *)cmd;
    if (!command->sgtOcclusion) {
        static const IID queryIID = {0x0d9658ae,0xed45,0x469e,{0xa6,0x1d,0x97,0x0e,0xc5,0x83,0xca,0xb4}};
        D3D12_QUERY_HEAP_DESC heap = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0};
        HRESULT res = ID3D12Device_CreateQueryHeap(command->renderer->device, &heap, &queryIID, (void **)&command->sgtOcclusion);
        if (FAILED(res)) {
            D3D12_INTERNAL_SetError(command->renderer, "Creating occlusion query heap failed", res);
            return false;
        }
    }
    ID3D12GraphicsCommandList_BeginQuery(command->graphicsCommandList, command->sgtOcclusion, D3D12_QUERY_TYPE_OCCLUSION, 0);
    return true;
}

static void SDLCALL SGT_ResolveOcclusion(SDL_GPUCommandBuffer *cmd, SDL_GPUTransferBuffer *destination)
{
    D3D12CommandBuffer *command = (D3D12CommandBuffer *)cmd;
    D3D12Buffer *buffer = ((D3D12BufferContainer *)destination)->activeBuffer;
    ID3D12GraphicsCommandList_EndQuery(command->graphicsCommandList, command->sgtOcclusion, D3D12_QUERY_TYPE_OCCLUSION, 0);
    ID3D12GraphicsCommandList_ResolveQueryData(command->graphicsCommandList, command->sgtOcclusion,
        D3D12_QUERY_TYPE_OCCLUSION, 0, 1, buffer->handle, 0);
    D3D12_INTERNAL_TrackBuffer(command, buffer);
}

""" + anchor)
    s = s.replace(prop, '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.begin_occlusion", (void *)SGT_BeginOcclusion);\n'
                       '    SDL_SetPointerProperty(renderer->props, "sgt.d3d12.resolve_occlusion", (void *)SGT_ResolveOcclusion);\n' + prop)
    p.write_text(s)

# Harden D3D12 error paths: unlock submitLock on Close failure, report Present
# HRESULTs, fix 3D/compressed realignment slice offsets, include CreateTexture
# descriptor details on failure, and allow opt-in Win11-22621 feature toggles.
s = p.read_text()
if "// SGT D3D12 hardening v1" not in s:
    # 1. Unlock submitLock if Close() fails inside SGT_SubmitCommandBuffer.
    sub_start = s.index("static bool SGT_SubmitCommandBuffer(")
    sub_end = s.index("static bool D3D12_Submit(", sub_start)
    sub = s[sub_start:sub_end]
    close_old = """    res = ID3D12GraphicsCommandList_Close(d3d12CommandBuffer->graphicsCommandList);
    CHECK_D3D12_ERROR_AND_RETURN("Failed to close command list!", false);"""
    close_new = """    res = ID3D12GraphicsCommandList_Close(d3d12CommandBuffer->graphicsCommandList);
    if (FAILED(res)) {
        SDL_UnlockMutex(renderer->submitLock);
        D3D12_INTERNAL_SetError(renderer, "Failed to close command list!", res);
        return false;
    }"""
    if sub.count(close_old) != 1:
        raise RuntimeError("Unexpected SGT_SubmitCommandBuffer Close anchor")
    sub = sub.replace(close_old, close_new, 1)

    present_old = """        res = IDXGISwapChain_Present(
            windowData->swapchain,
            syncInterval,
            presentFlags);
        if (FAILED(res)) {
            result = false;
        }"""
    present_new = """        res = IDXGISwapChain_Present(
            windowData->swapchain,
            syncInterval,
            presentFlags);
        if (FAILED(res)) {
            D3D12_INTERNAL_SetError(renderer, "IDXGISwapChain::Present failed!", res);
            result = false;
        }"""
    if sub.count(present_old) != 1:
        raise RuntimeError("Unexpected SGT_SubmitCommandBuffer Present anchor")
    sub = sub.replace(present_old, present_new, 1)
    s = s[:sub_start] + sub + s[sub_end:]

    # 2. Include raw HRESULT and resource descriptor details when CreateTexture fails.
    tex_old = """    if (FAILED(res)) {
        D3D12_INTERNAL_SetError(renderer, "Failed to create texture!", res);
        D3D12_INTERNAL_DestroyTexture(texture);
        return NULL;
    }"""
    tex_new = """    if (FAILED(res)) {
        char texMsg[256];
        SDL_snprintf(
            texMsg,
            sizeof(texMsg),
            "Failed to create texture! [raw=0x%08X dim=%u %ux%ux%u mips=%u fmt=%u sdlFmt=%u flags=0x%X state=0x%X sc=%d]",
            (unsigned)res,
            (unsigned)desc.Dimension,
            (unsigned)desc.Width,
            (unsigned)desc.Height,
            (unsigned)desc.DepthOrArraySize,
            (unsigned)desc.MipLevels,
            (unsigned)desc.Format,
            (unsigned)createinfo->format,
            (unsigned)desc.Flags,
            (unsigned)initialState,
            isSwapchainTexture ? 1 : 0);
        D3D12_INTERNAL_SetError(renderer, texMsg, res);
        D3D12_INTERNAL_DestroyTexture(texture);
        return NULL;
    }"""
    if s.count(tex_old) != 1:
        raise RuntimeError("Unexpected D3D12_INTERNAL_CreateTexture error anchor")
    s = s.replace(tex_old, tex_new, 1)

    # 3. Fix D3D12_UploadToTexture realignment slice pitch, BC 3D slice stride, and row copy length.
    realign_old = """    blockWidth = Texture_GetBlockWidth(textureContainer->header.info.format);
    blockSize = SDL_GPUTextureFormatTexelBlockSize(textureContainer->header.info.format);
    rowPitch = (pixelsPerRow + (blockWidth - 1)) / blockWidth * blockSize;
    blockHeight = (rowsPerSlice + (blockWidth - 1)) / blockWidth;

    bytesPerSlice = rowsPerSlice * rowPitch;

    if (renderer->UnrestrictedBufferTextureCopyPitchSupported) {
        alignedRowPitch = rowPitch;
        needsRealignment = false;
        needsPlacementCopy = false;
    } else {
        alignedRowPitch = (destination->w + (blockWidth - 1)) / blockWidth * blockSize;
        alignedRowPitch = D3D12_INTERNAL_Align(alignedRowPitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        needsRealignment = rowsPerSlice != destination->h || rowPitch != alignedRowPitch;
        needsPlacementCopy = source->offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0;
    }

    alignedBytesPerSlice = alignedRowPitch * destination->h;

    sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sourceLocation.PlacedFootprint.Footprint.Format = SDLToD3D12_TextureFormat[textureContainer->header.info.format];
    sourceLocation.PlacedFootprint.Footprint.RowPitch = alignedRowPitch;

    destinationLocation.pResource = textureContainer->activeTexture->resource;
    destinationLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destinationLocation.SubresourceIndex = textureSubresource->index;

    if (needsRealignment) {
        temporaryBuffer = D3D12_INTERNAL_CreateBuffer(
            d3d12CommandBuffer->renderer,
            0,
            alignedRowPitch * blockHeight * destination->d,
            D3D12_BUFFER_TYPE_UPLOAD,
            NULL);

        if (!temporaryBuffer) {
            return;
        }

        sourceLocation.pResource = temporaryBuffer->handle;

        for (Uint32 sliceIndex = 0; sliceIndex < destination->d; sliceIndex += 1) {
            for (Uint32 rowIndex = 0; rowIndex < blockHeight; rowIndex += 1) {
                SDL_memcpy(
                    temporaryBuffer->mapPointer + (sliceIndex * alignedBytesPerSlice) + (rowIndex * alignedRowPitch),
                    transferBufferContainer->activeBuffer->mapPointer + source->offset + (sliceIndex * bytesPerSlice) + (rowIndex * rowPitch),
                    rowPitch);

            }"""
    realign_new = """    blockWidth = Texture_GetBlockWidth(textureContainer->header.info.format);
    blockSize = SDL_GPUTextureFormatTexelBlockSize(textureContainer->header.info.format);
    rowPitch = (pixelsPerRow + (blockWidth - 1)) / blockWidth * blockSize;
    blockHeight = (rowsPerSlice + (blockWidth - 1)) / blockWidth;

    bytesPerSlice = blockHeight * rowPitch;
    Uint32 destRowBytes = (destination->w + (blockWidth - 1)) / blockWidth * blockSize;
    Uint32 destBlockHeight = (destination->h + (blockWidth - 1)) / blockWidth;

    if (renderer->UnrestrictedBufferTextureCopyPitchSupported) {
        alignedRowPitch = rowPitch;
        needsRealignment = false;
        needsPlacementCopy = false;
    } else {
        alignedRowPitch = D3D12_INTERNAL_Align(destRowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        needsRealignment = rowsPerSlice != destination->h || rowPitch != alignedRowPitch;
        needsPlacementCopy = source->offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0;
    }

    alignedBytesPerSlice = D3D12_INTERNAL_Align(alignedRowPitch * destBlockHeight, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

    sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sourceLocation.PlacedFootprint.Footprint.Format = SDLToD3D12_TextureFormat[textureContainer->header.info.format];
    sourceLocation.PlacedFootprint.Footprint.RowPitch = alignedRowPitch;

    destinationLocation.pResource = textureContainer->activeTexture->resource;
    destinationLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destinationLocation.SubresourceIndex = textureSubresource->index;

    if (needsRealignment) {
        temporaryBuffer = D3D12_INTERNAL_CreateBuffer(
            d3d12CommandBuffer->renderer,
            0,
            alignedBytesPerSlice * destination->d,
            D3D12_BUFFER_TYPE_UPLOAD,
            NULL);

        if (!temporaryBuffer) {
            return;
        }

        sourceLocation.pResource = temporaryBuffer->handle;

        for (Uint32 sliceIndex = 0; sliceIndex < destination->d; sliceIndex += 1) {
            for (Uint32 rowIndex = 0; rowIndex < destBlockHeight; rowIndex += 1) {
                SDL_memcpy(
                    temporaryBuffer->mapPointer + (sliceIndex * alignedBytesPerSlice) + (rowIndex * alignedRowPitch),
                    transferBufferContainer->activeBuffer->mapPointer + source->offset + (sliceIndex * bytesPerSlice) + (rowIndex * rowPitch),
                    destRowBytes);

            }"""
    if s.count(realign_old) != 1:
        raise RuntimeError("Unexpected D3D12_UploadToTexture realignment anchor")
    s = s.replace(realign_old, realign_new, 1)

    # 4. Allow opt-in env overrides to test older D3D12Core.dll capability paths locally.
    opt16_old = """    if (SUCCEEDED(res)) {
        renderer->GPUUploadHeapSupported = options16.GPUUploadHeapSupported;
    }"""
    opt16_new = """    if (SUCCEEDED(res)) {
        renderer->GPUUploadHeapSupported = options16.GPUUploadHeapSupported;
    }
    if (SDL_getenv("SGT_D3D12_NO_GPU_UPLOAD_HEAP") != NULL) {
        renderer->GPUUploadHeapSupported = false;
    }"""
    if s.count(opt16_old) != 1:
        raise RuntimeError("Unexpected GPUUploadHeapSupported anchor")
    s = s.replace(opt16_old, opt16_new, 1)

    opt13_old = """    if (SUCCEEDED(res)) {
        renderer->UnrestrictedBufferTextureCopyPitchSupported = options13.UnrestrictedBufferTextureCopyPitchSupported;
    }
    else
    {
        SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "CheckFeatureSupport for UnrestrictedBufferTextureCopyPitchSupported failed. You may need to provide a vendored D3D12Core.dll through the Agility SDK on older platforms.");
    }"""
    opt13_new = """    if (SUCCEEDED(res)) {
        renderer->UnrestrictedBufferTextureCopyPitchSupported = options13.UnrestrictedBufferTextureCopyPitchSupported;
    }
    else
    {
        SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "CheckFeatureSupport for UnrestrictedBufferTextureCopyPitchSupported failed. You may need to provide a vendored D3D12Core.dll through the Agility SDK on older platforms.");
    }
    if (SDL_getenv("SGT_D3D12_STRICT_COPY_PITCH") != NULL) {
        renderer->UnrestrictedBufferTextureCopyPitchSupported = false;
    }"""
    if s.count(opt13_old) != 1:
        raise RuntimeError("Unexpected UnrestrictedBufferTextureCopyPitchSupported anchor")
    s = s.replace(opt13_old, opt13_new, 1)

    # 5. Pass a valid DWORD cookie pointer to RegisterMessageCallback (NULL fails with E_INVALIDARG).
    cb_old = """    ID3D12InfoQueue1_RegisterMessageCallback(
        infoQueue,
        D3D12_INTERNAL_OnD3D12DebugInfoMsg,
        D3D12_MESSAGE_CALLBACK_FLAG_NONE,
        NULL,
        NULL);"""
    cb_new = """    DWORD callbackCookie = 0;
    ID3D12InfoQueue1_RegisterMessageCallback(
        infoQueue,
        D3D12_INTERNAL_OnD3D12DebugInfoMsg,
        D3D12_MESSAGE_CALLBACK_FLAG_NONE,
        NULL,
        &callbackCookie);"""
    if s.count(cb_old) != 1:
        raise RuntimeError("Unexpected ID3D12InfoQueue1_RegisterMessageCallback anchor")
    s = s.replace(cb_old, cb_new, 1)

    # 6. Invalidate cached pipeline and descriptor table state after native NGX compute bridge calls.
    ngx_old = """    // NGX changes descriptor heaps/root signatures. Restore SDL heaps; subsequent
    // SDL passes bind their pipelines and descriptors normally. Never cycle them.
    if (cmd->gpuDescriptorHeaps[0] && cmd->gpuDescriptorHeaps[1]) {
        ID3D12DescriptorHeap *heaps[2] = {cmd->gpuDescriptorHeaps[0]->handle,
                                        cmd->gpuDescriptorHeaps[1]->handle};
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd->graphicsCommandList, 2, heaps);
    }
    return ok;"""
    ngx_new = """    // NGX changes descriptor heaps/root signatures. Restore SDL heaps and invalidate
    // cached pipeline/descriptor table state so subsequent SDL passes rebind cleanly.
    if (cmd->gpuDescriptorHeaps[0] && cmd->gpuDescriptorHeaps[1]) {
        ID3D12DescriptorHeap *heaps[2] = {cmd->gpuDescriptorHeaps[0]->handle,
                                        cmd->gpuDescriptorHeaps[1]->handle};
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd->graphicsCommandList, 2, heaps);
    }
    cmd->currentGraphicsPipeline = NULL;
    cmd->currentComputePipeline = NULL;
    cmd->sgtSamplerTableHeap = NULL;
    SDL_zeroa(cmd->sgtViewTables);
    return ok;"""
    if s.count(ngx_old) != 1:
        raise RuntimeError("Unexpected SDL_SGT_RunD3D12Compute_v1 restore anchor")
    s = s.replace(ngx_old, ngx_new, 1)

    p.write_text("// SGT D3D12 hardening v1\n" + s)

# Expose D3D12 capability flags and log silent pipeline/blit/swapchain drops so
# black-screen diagnostics appear in sega_gt_online.log via SDL_SetLogOutputFunction.
s = p.read_text()
if "// SGT D3D12 diagnostics v1" not in s:
    cap_old = '    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.descriptor_rollover", true);'
    cap_new = (
        '    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.descriptor_rollover", true);\n'
        '    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.gpu_upload_heap", renderer->GPUUploadHeapSupported);\n'
        '    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.unrestricted_copy_pitch", renderer->UnrestrictedBufferTextureCopyPitchSupported);'
    )
    if s.count(cap_old) != 1:
        raise RuntimeError("Unexpected D3D12 capability property anchor")
    s = s.replace(cap_old, cap_new, 1)
    p.write_text("// SGT D3D12 diagnostics v1\n" + s)

# Expose swapchain descriptor, blit shader status, Present counts, and upload realignment counts.
s = p.read_text()
if "// SGT D3D12 diagnostics v2" not in s:
    fields_old = "    Uint64 sgtFrequency, sgtNanoseconds, sgtPresents, sgtRootSignatureReuses;"
    fields_new = "    Uint64 sgtFrequency, sgtNanoseconds, sgtPresents, sgtRootSignatureReuses;\n    Uint64 sgtPresentOk, sgtPresentFail, sgtUploadRealigns, sgtUploadDirects;\n    Sint64 sgtLastPresentHR;"
    sc_desc_old = "    windowData->frameCounter = 0;\n    windowData->width = swapchainDesc.Width;\n    windowData->height = swapchainDesc.Height;"
    sc_desc_new = """    windowData->frameCounter = 0;
    windowData->width = swapchainDesc.Width;
    windowData->height = swapchainDesc.Height;
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_width", (Sint64)swapchainDesc.Width);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_height", (Sint64)swapchainDesc.Height);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_dxgi_fmt", (Sint64)swapchainDesc.Format);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_buffers", (Sint64)swapchainDesc.BufferCount);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_effect", (Sint64)swapchainDesc.SwapEffect);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_flags", (Sint64)swapchainDesc.Flags);
    SDL_SetNumberProperty(renderer->props, "sgt.d3d12.sc_present_mode", (Sint64)presentMode);
    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.supports_tearing", renderer->supportsTearing);
    SDL_SetBooleanProperty(renderer->props, "sgt.d3d12.blit_shaders_ok", renderer->blitVertexShader != NULL && renderer->blitFrom2DShader != NULL);"""
    present_track_old = """        res = IDXGISwapChain_Present(
            windowData->swapchain,
            syncInterval,
            presentFlags);
        if (FAILED(res)) {
            D3D12_INTERNAL_SetError(renderer, "IDXGISwapChain::Present failed!", res);
            result = false;
        }"""
    present_track_new = """        res = IDXGISwapChain_Present(
            windowData->swapchain,
            syncInterval,
            presentFlags);
        renderer->sgtLastPresentHR = (Sint64)(Uint32)res;
        if (FAILED(res)) {
            ++renderer->sgtPresentFail;
            D3D12_INTERNAL_SetError(renderer, "IDXGISwapChain::Present failed!", res);
            result = false;
        } else {
            ++renderer->sgtPresentOk;
        }
        SDL_SetNumberProperty(renderer->props, "sgt.d3d12.present_ok", (Sint64)renderer->sgtPresentOk);
        SDL_SetNumberProperty(renderer->props, "sgt.d3d12.present_fail", (Sint64)renderer->sgtPresentFail);
        SDL_SetNumberProperty(renderer->props, "sgt.d3d12.last_present_hr", renderer->sgtLastPresentHR);"""
    up_realign_old = "    if (needsRealignment) {\n        temporaryBuffer = D3D12_INTERNAL_CreateBuffer("
    up_realign_new = "    if (needsRealignment) {\n        ++renderer->sgtUploadRealigns;\n        SDL_SetNumberProperty(renderer->props, \"sgt.d3d12.upload_realigns\", (Sint64)renderer->sgtUploadRealigns);\n        temporaryBuffer = D3D12_INTERNAL_CreateBuffer("
    up_direct_old = "    } else {\n        sourceLocation.pResource = transferBufferContainer->activeBuffer->handle;"
    up_direct_new = "    } else {\n        ++renderer->sgtUploadDirects;\n        SDL_SetNumberProperty(renderer->props, \"sgt.d3d12.upload_directs\", (Sint64)renderer->sgtUploadDirects);\n        sourceLocation.pResource = transferBufferContainer->activeBuffer->handle;"
    for old, new in [
        (fields_old, fields_new),
        (sc_desc_old, sc_desc_new),
        (present_track_old, present_track_new),
        (up_realign_old, up_realign_new),
        (up_direct_old, up_direct_new),
    ]:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected D3D12 diagnostics v2 anchor: {old[:70]!r}")
        s = s.replace(old, new, 1)
    p.write_text("// SGT D3D12 diagnostics v2\n" + s)

render_gpu_path = Path(sys.argv[1]) / "src/render/gpu/SDL_render_gpu.c"
rg = render_gpu_path.read_text()
if "// SGT render_gpu diagnostics v1" not in rg:
    pipe_old = """    SDL_GPUGraphicsPipeline *pipe = GPU_GetPipeline(&data->pipeline_cache, &data->shaders, data->device, &pipe_params);
    if (!pipe) {
        return;
    }"""
    pipe_new = """    SDL_GPUGraphicsPipeline *pipe = GPU_GetPipeline(&data->pipeline_cache, &data->shaders, data->device, &pipe_params);
    if (!pipe) {
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_render_gpu Draw: GPU_GetPipeline failed (vs=%d fs=%d fmt=%d blend=0x%X): %s",
                     (int)pipe_params.vert_shader, (int)pipe_params.frag_shader,
                     (int)pipe_params.attachment_format, (unsigned)pipe_params.blend_mode, SDL_GetError());
        return;
    }"""
    sc_old = """        } else {
            SDL_SubmitGPUCommandBuffer(data->state.command_buffer);
        }"""
    sc_new = """        } else {
            if (result) {
                SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "GPU_RenderPresent: acquired NULL swapchain texture");
            }
            SDL_SubmitGPUCommandBuffer(data->state.command_buffer);
        }"""
    if rg.count(pipe_old) != 1:
        raise RuntimeError("Unexpected SDL_render_gpu GPU_GetPipeline anchor")
    if rg.count(sc_old) != 1:
        raise RuntimeError("Unexpected SDL_render_gpu NULL swapchain anchor")
    rg = rg.replace(pipe_old, pipe_new, 1).replace(sc_old, sc_new, 1)
    render_gpu_path.write_text("// SGT render_gpu diagnostics v1\n" + rg)

gpu_common_path = Path(sys.argv[1]) / "src/gpu/SDL_gpu.c"
gc = gpu_common_path.read_text()
if "// SGT gpu blit diagnostics v1" not in gc:
    blit_old = "    SDL_assert(blit_pipeline != NULL);"
    blit_new = """    if (blit_pipeline == NULL) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "SDL_GPU_BlitCommon: blit pipeline is NULL (src_type=%d dst_fmt=%d): %s",
                     (int)src_header->info.type, (int)dst_header->info.format, SDL_GetError());
        return;
    }"""
    if gc.count(blit_old) != 1:
        raise RuntimeError("Unexpected SDL_GPU_BlitCommon anchor")
    gc = gc.replace(blit_old, blit_new, 1)
    gpu_common_path.write_text("// SGT gpu blit diagnostics v1\n" + gc)

# Harden D3D12 v2:
# 1. Respect 3D slice pitch and block-aligned offsets under UnrestrictedBufferTextureCopyPitchSupported.
# 2. Never emit resource transition barriers on D3D12_HEAP_TYPE_UPLOAD buffers.
# 3. Check GetDeviceRemovedReason immediately after ExecuteCommandLists with per-command-buffer op counters,
#    and include raw HRESULT + target formats on CreateGraphicsPipelineState failures.
s = p.read_text()
if "// SGT D3D12 hardening v2" not in s:
    replacements = [
        (
            """    Uint32 destRowBytes = (destination->w + (blockWidth - 1)) / blockWidth * blockSize;
    Uint32 destBlockHeight = (destination->h + (blockWidth - 1)) / blockWidth;

    if (renderer->UnrestrictedBufferTextureCopyPitchSupported) {
        alignedRowPitch = rowPitch;
        needsRealignment = false;
        needsPlacementCopy = false;
    } else {""",
            """    Uint32 destRowBytes = (destination->w + (blockWidth - 1)) / blockWidth * blockSize;
    Uint32 destBlockHeight = (destination->h + (blockWidth - 1)) / blockWidth;

    if (renderer->UnrestrictedBufferTextureCopyPitchSupported) {
        alignedRowPitch = rowPitch;
        needsRealignment = (destination->d > 1 && rowsPerSlice != destination->h);
        needsPlacementCopy = (source->offset % blockSize != 0);
    } else {""",
        ),
        (
            "    bool transitioned; // used for initial resource barrier",
            "    bool transitioned; // used for initial resource barrier\n    bool sgtUploadHeap;",
        ),
        (
            """    buffer->handle = handle;
    SDL_SetAtomicInt(&buffer->referenceCount, 0);""",
            """    buffer->handle = handle;
    buffer->sgtUploadHeap = (heapProperties.Type == D3D12_HEAP_TYPE_UPLOAD);
    SDL_SetAtomicInt(&buffer->referenceCount, 0);""",
        ),
        (
            """static void D3D12_INTERNAL_BufferBarrier(
    D3D12CommandBuffer *commandBuffer,
    D3D12_RESOURCE_STATES sourceState,
    D3D12_RESOURCE_STATES destinationState,
    D3D12Buffer *buffer)
{
    D3D12_INTERNAL_ResourceBarrier(""",
            """static void D3D12_INTERNAL_BufferBarrier(
    D3D12CommandBuffer *commandBuffer,
    D3D12_RESOURCE_STATES sourceState,
    D3D12_RESOURCE_STATES destinationState,
    D3D12Buffer *buffer)
{
    if (buffer->sgtUploadHeap) {
        return;
    }
    D3D12_INTERNAL_ResourceBarrier(""",
        ),
        (
            "    Uint32 sgtSubmitPurpose;",
            """    Uint32 sgtSubmitPurpose;
    Uint32 sgtRenderPasses, sgtComputePasses, sgtCopyPasses;
    Uint32 sgtDrawCalls, sgtUploadTexCalls, sgtCopyTexCalls, sgtDispatchCalls, sgtNativeComputeCalls;""",
        ),
        (
            "    commandBuffer->sgtTrackResources = !SDL_GetHintBoolean(\"sgt.disable_resource_tracking_cache\", false);",
            """    commandBuffer->sgtTrackResources = !SDL_GetHintBoolean("sgt.disable_resource_tracking_cache", false);
    commandBuffer->sgtRenderPasses = 0;
    commandBuffer->sgtComputePasses = 0;
    commandBuffer->sgtCopyPasses = 0;
    commandBuffer->sgtDrawCalls = 0;
    commandBuffer->sgtUploadTexCalls = 0;
    commandBuffer->sgtCopyTexCalls = 0;
    commandBuffer->sgtDispatchCalls = 0;
    commandBuffer->sgtNativeComputeCalls = 0;""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;

    Uint32 framebufferWidth = SDL_MAX_UINT32;""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtRenderPasses++;

    Uint32 framebufferWidth = SDL_MAX_UINT32;""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;

    d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount = numStorageTextureBindings;""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtComputePasses++;

    d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount = numStorageTextureBindings;""",
        ),
        (
            """static void D3D12_BeginCopyPass(
    SDL_GPUCommandBuffer *commandBuffer)
{
    // no-op
    (void)commandBuffer;
}""",
            """static void D3D12_BeginCopyPass(
    SDL_GPUCommandBuffer *commandBuffer)
{
    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtCopyPasses++;
}""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_DrawIndexedInstanced(""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtDrawCalls++;
    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_DrawIndexedInstanced(""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_DrawInstanced(""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtDrawCalls++;
    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_DrawInstanced(""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    D3D12Buffer *d3d12Buffer = ((D3D12BufferContainer *)buffer)->activeBuffer;

    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_ExecuteIndirect(
        d3d12CommandBuffer->graphicsCommandList,
        d3d12CommandBuffer->renderer->indirectDrawCommandSignature,""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtDrawCalls += drawCount;
    D3D12Buffer *d3d12Buffer = ((D3D12BufferContainer *)buffer)->activeBuffer;

    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_ExecuteIndirect(
        d3d12CommandBuffer->graphicsCommandList,
        d3d12CommandBuffer->renderer->indirectDrawCommandSignature,""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    D3D12Buffer *d3d12Buffer = ((D3D12BufferContainer *)buffer)->activeBuffer;

    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_ExecuteIndirect(
        d3d12CommandBuffer->graphicsCommandList,
        d3d12CommandBuffer->renderer->indirectIndexedDrawCommandSignature,""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtDrawCalls += drawCount;
    D3D12Buffer *d3d12Buffer = ((D3D12BufferContainer *)buffer)->activeBuffer;

    D3D12_INTERNAL_BindGraphicsResources(d3d12CommandBuffer);

    ID3D12GraphicsCommandList_ExecuteIndirect(
        d3d12CommandBuffer->graphicsCommandList,
        d3d12CommandBuffer->renderer->indirectIndexedDrawCommandSignature,""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;

    D3D12_INTERNAL_BindComputeResources(d3d12CommandBuffer);
    ID3D12GraphicsCommandList_Dispatch(""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtDispatchCalls++;

    D3D12_INTERNAL_BindComputeResources(d3d12CommandBuffer);
    ID3D12GraphicsCommandList_Dispatch(""",
        ),
        (
            """    D3D12TextureContainer *textureContainer = (D3D12TextureContainer *)destination->texture;
    D3D12TextureSubresource *textureSubresource = D3D12_INTERNAL_PrepareTextureSubresourceForWrite(""",
            """    d3d12CommandBuffer->sgtUploadTexCalls++;
    D3D12TextureContainer *textureContainer = (D3D12TextureContainer *)destination->texture;
    D3D12TextureSubresource *textureSubresource = D3D12_INTERNAL_PrepareTextureSubresourceForWrite(""",
        ),
        (
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    D3D12_TEXTURE_COPY_LOCATION sourceLocation;
    D3D12_TEXTURE_COPY_LOCATION destinationLocation;

    D3D12TextureSubresource *sourceSubresource = D3D12_INTERNAL_FetchTextureSubresource(""",
            """    D3D12CommandBuffer *d3d12CommandBuffer = (D3D12CommandBuffer *)commandBuffer;
    d3d12CommandBuffer->sgtCopyTexCalls++;
    D3D12_TEXTURE_COPY_LOCATION sourceLocation;
    D3D12_TEXTURE_COPY_LOCATION destinationLocation;

    D3D12TextureSubresource *sourceSubresource = D3D12_INTERNAL_FetchTextureSubresource(""",
        ),
        (
            "    bool ok = callback(cmd->renderer->device, cmd->graphicsCommandList, resources, count, userdata);",
            "    cmd->sgtNativeComputeCalls++;\n    bool ok = callback(cmd->renderer->device, cmd->graphicsCommandList, resources, count, userdata);",
            True,
        ),
        (
            """    // The graphics list owns its base interface for the entire submission.
    commandLists[0] = (ID3D12CommandList *)d3d12CommandBuffer->graphicsCommandList;
    ID3D12CommandQueue_ExecuteCommandLists(renderer->commandQueue, 1, commandLists);""",
            """    // The graphics list owns its base interface for the entire submission.
    commandLists[0] = (ID3D12CommandList *)d3d12CommandBuffer->graphicsCommandList;
    ID3D12CommandQueue_ExecuteCommandLists(renderer->commandQueue, 1, commandLists);
    {
        const HRESULT removed = ID3D12Device_GetDeviceRemovedReason(renderer->device);
        if (FAILED(removed)) {
            char subMsg[256];
            SDL_snprintf(
                subMsg,
                sizeof(subMsg),
                "ExecuteCommandLists removed D3D12 device! [rp=%u cp=%u copy=%u draws=%u upTex=%u cpTex=%u disp=%u ngxc=%u pres=%u purpose=%u]",
                (unsigned)d3d12CommandBuffer->sgtRenderPasses,
                (unsigned)d3d12CommandBuffer->sgtComputePasses,
                (unsigned)d3d12CommandBuffer->sgtCopyPasses,
                (unsigned)d3d12CommandBuffer->sgtDrawCalls,
                (unsigned)d3d12CommandBuffer->sgtUploadTexCalls,
                (unsigned)d3d12CommandBuffer->sgtCopyTexCalls,
                (unsigned)d3d12CommandBuffer->sgtDispatchCalls,
                (unsigned)d3d12CommandBuffer->sgtNativeComputeCalls,
                (unsigned)d3d12CommandBuffer->presentDataCount,
                (unsigned)d3d12CommandBuffer->sgtSubmitPurpose);
            SDL_UnlockMutex(renderer->submitLock);
            D3D12_INTERNAL_SetError(renderer, subMsg, removed);
            return false;
        }
    }""",
        ),
        (
            """    if (FAILED(res)) {
        D3D12_INTERNAL_SetError(renderer, "Could not create graphics pipeline state", res);
        D3D12_INTERNAL_DestroyGraphicsPipeline(pipeline);
        return NULL;
    }""",
            """    if (FAILED(res)) {
        char psoMsg[256];
        SDL_snprintf(
            psoMsg,
            sizeof(psoMsg),
            "Could not create graphics pipeline state! [raw=0x%08X numRT=%u rtv0=%u dsv=%u hasDS=%d]",
            (unsigned)res,
            (unsigned)psoDesc.NumRenderTargets,
            (unsigned)(psoDesc.NumRenderTargets > 0 ? psoDesc.RTVFormats[0] : 0),
            (unsigned)psoDesc.DSVFormat,
            createinfo->target_info.has_depth_stencil_target ? 1 : 0);
        D3D12_INTERNAL_SetError(renderer, psoMsg, res);
        D3D12_INTERNAL_DestroyGraphicsPipeline(pipeline);
        return NULL;
    }""",
        ),
    ]
    for entry in replacements:
        old, new = entry[0], entry[1]
        allow_multi = len(entry) > 2 and entry[2]
        cnt = s.count(old)
        if (cnt < 1) if allow_multi else (cnt != 1):
            raise RuntimeError(f"Unexpected D3D12 hardening v2 anchor (count={cnt}): {old[:70]!r}")
        s = s.replace(old, new) if allow_multi else s.replace(old, new, 1)
    p.write_text("// SGT D3D12 hardening v2\n" + s)

# Harden D3D12 v3:
# Deduplicate identical subresource/buffer UAV transition barriers in
# D3D12_BeginComputePass and D3D12_EndComputePass so repeated bindings never
# emit invalid duplicate ResourceBarrier transitions (D3D12 ERROR #527).
s = p.read_text()
if "// SGT D3D12 hardening v3" not in s:
    begin_tex_old = """    if (numStorageTextureBindings > 0) {
        for (Uint32 i = 0; i < numStorageTextureBindings; i += 1) {
            D3D12TextureContainer *container = (D3D12TextureContainer *)storageTextureBindings[i].texture;

            D3D12TextureSubresource *subresource = D3D12_INTERNAL_PrepareTextureSubresourceForWrite(
                d3d12CommandBuffer,
                container,
                storageTextureBindings[i].layer,
                storageTextureBindings[i].mip_level,
                storageTextureBindings[i].cycle,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i] = subresource;
            d3d12CommandBuffer->computeReadWriteStorageTextureDescriptorHandles[i] = subresource->uavHandle.cpuHandle;

            D3D12_INTERNAL_TrackTexture(
                d3d12CommandBuffer,
                subresource->parent);
        }
    }"""
    begin_tex_new = """    if (numStorageTextureBindings > 0) {
        for (Uint32 i = 0; i < numStorageTextureBindings; i += 1) {
            D3D12TextureContainer *container = (D3D12TextureContainer *)storageTextureBindings[i].texture;
            D3D12TextureSubresource *subresource = NULL;
            for (Uint32 j = 0; j < i; j += 1) {
                if (storageTextureBindings[j].texture == storageTextureBindings[i].texture &&
                    storageTextureBindings[j].mip_level == storageTextureBindings[i].mip_level &&
                    (container->header.info.type == SDL_GPU_TEXTURETYPE_3D ||
                     storageTextureBindings[j].layer == storageTextureBindings[i].layer)) {
                    subresource = d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[j];
                    break;
                }
            }
            if (!subresource) {
                subresource = D3D12_INTERNAL_PrepareTextureSubresourceForWrite(
                    d3d12CommandBuffer,
                    container,
                    storageTextureBindings[i].layer,
                    storageTextureBindings[i].mip_level,
                    storageTextureBindings[i].cycle,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }

            d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i] = subresource;
            d3d12CommandBuffer->computeReadWriteStorageTextureDescriptorHandles[i] = subresource->uavHandle.cpuHandle;

            D3D12_INTERNAL_TrackTexture(
                d3d12CommandBuffer,
                subresource->parent);
        }
    }"""
    begin_buf_old = """    if (numStorageBufferBindings > 0) {
        for (Uint32 i = 0; i < numStorageBufferBindings; i += 1) {
            D3D12BufferContainer *container = (D3D12BufferContainer *)storageBufferBindings[i].buffer;

            D3D12Buffer *buffer = D3D12_INTERNAL_PrepareBufferForWrite(
                d3d12CommandBuffer,
                container,
                storageBufferBindings[i].cycle,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            d3d12CommandBuffer->computeReadWriteStorageBuffers[i] = buffer;
            d3d12CommandBuffer->computeReadWriteStorageBufferDescriptorHandles[i] = buffer->uavDescriptor.cpuHandle;

            D3D12_INTERNAL_TrackBuffer(
                d3d12CommandBuffer,
                buffer);
        }
    }"""
    begin_buf_new = """    if (numStorageBufferBindings > 0) {
        for (Uint32 i = 0; i < numStorageBufferBindings; i += 1) {
            D3D12BufferContainer *container = (D3D12BufferContainer *)storageBufferBindings[i].buffer;
            D3D12Buffer *buffer = NULL;
            for (Uint32 j = 0; j < i; j += 1) {
                if (storageBufferBindings[j].buffer == storageBufferBindings[i].buffer) {
                    buffer = d3d12CommandBuffer->computeReadWriteStorageBuffers[j];
                    break;
                }
            }
            if (!buffer) {
                buffer = D3D12_INTERNAL_PrepareBufferForWrite(
                    d3d12CommandBuffer,
                    container,
                    storageBufferBindings[i].cycle,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }

            d3d12CommandBuffer->computeReadWriteStorageBuffers[i] = buffer;
            d3d12CommandBuffer->computeReadWriteStorageBufferDescriptorHandles[i] = buffer->uavDescriptor.cpuHandle;

            D3D12_INTERNAL_TrackBuffer(
                d3d12CommandBuffer,
                buffer);
        }
    }"""
    end_uav_old = """    for (Uint32 i = 0; i < d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount; i += 1) {
        if (d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i]) {
            D3D12_INTERNAL_TextureSubresourceTransitionToDefaultUsage(
                d3d12CommandBuffer,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i]);

            d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i] = NULL;
        }
    }
    d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount = 0;

    for (Uint32 i = 0; i < d3d12CommandBuffer->computeReadWriteStorageBufferCount; i += 1) {
        if (d3d12CommandBuffer->computeReadWriteStorageBuffers[i]) {
            D3D12_INTERNAL_BufferTransitionToDefaultUsage(
                d3d12CommandBuffer,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                d3d12CommandBuffer->computeReadWriteStorageBuffers[i]);

            d3d12CommandBuffer->computeReadWriteStorageBuffers[i] = NULL;
        }
    }"""
    end_uav_new = """    for (Uint32 i = 0; i < d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount; i += 1) {
        D3D12TextureSubresource *sub = d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[i];
        if (sub) {
            D3D12_INTERNAL_TextureSubresourceTransitionToDefaultUsage(
                d3d12CommandBuffer,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                sub);

            for (Uint32 j = i; j < d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount; j += 1) {
                if (d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[j] == sub) {
                    d3d12CommandBuffer->computeReadWriteStorageTextureSubresources[j] = NULL;
                }
            }
        }
    }
    d3d12CommandBuffer->computeReadWriteStorageTextureSubresourceCount = 0;

    for (Uint32 i = 0; i < d3d12CommandBuffer->computeReadWriteStorageBufferCount; i += 1) {
        D3D12Buffer *buf = d3d12CommandBuffer->computeReadWriteStorageBuffers[i];
        if (buf) {
            D3D12_INTERNAL_BufferTransitionToDefaultUsage(
                d3d12CommandBuffer,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                buf);

            for (Uint32 j = i; j < d3d12CommandBuffer->computeReadWriteStorageBufferCount; j += 1) {
                if (d3d12CommandBuffer->computeReadWriteStorageBuffers[j] == buf) {
                    d3d12CommandBuffer->computeReadWriteStorageBuffers[j] = NULL;
                }
            }
        }
    }"""
    for old, new in [
        (begin_tex_old, begin_tex_new),
        (begin_buf_old, begin_buf_new),
        (end_uav_old, end_uav_new),
    ]:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected D3D12 hardening v3 anchor (count={s.count(old)}): {old[:70]!r}")
        s = s.replace(old, new, 1)
    p.write_text("// SGT D3D12 hardening v3\n" + s)

# Harden D3D12 v4:
# Fix upstream SDL 3.4.16 SDLToD3D12_Filter anisotropic bit-OR bug.
# OR-ing D3D12_ANISOTROPIC_FILTERING_BIT onto D3D12_ENCODE_BASIC_FILTER emits
# 0x54 (D3D12_FILTER_MIN_MAG_ANISOTROPIC_MIP_POINT, invalid without D3D12
# OPTIONS19::AnisoFilterWithPointMipSupported on Win11 23H2 / older runtimes /
# Radeon) or non-existent enum values (0x50/0x51/0x40/0x41/0x44/0x45), causing
# void-returning ID3D12Device::CreateSampler to remove the device with
# DXGI_ERROR_INVALID_CALL (0x887A0001). Always encode standard anisotropic
# filters, clamp MaxAnisotropy/MipLODBias/LOD bounds, and check for immediate
# device removal after CreateSampler.
s = p.read_text()
if "// SGT D3D12 hardening v4" not in s:
    filter_old = """static D3D12_FILTER SDLToD3D12_Filter(
    SDL_GPUFilter minFilter,
    SDL_GPUFilter magFilter,
    SDL_GPUSamplerMipmapMode mipmapMode,
    bool comparisonEnabled,
    bool anisotropyEnabled)
{
    D3D12_FILTER result = D3D12_ENCODE_BASIC_FILTER(
        (minFilter == SDL_GPU_FILTER_LINEAR) ? 1 : 0,
        (magFilter == SDL_GPU_FILTER_LINEAR) ? 1 : 0,
        (mipmapMode == SDL_GPU_SAMPLERMIPMAPMODE_LINEAR) ? 1 : 0,
        comparisonEnabled ? 1 : 0);

    if (anisotropyEnabled) {
        result = (D3D12_FILTER)(result | D3D12_ANISOTROPIC_FILTERING_BIT);
    }

    return result;
}"""
    filter_new = """static D3D12_FILTER SDLToD3D12_Filter(
    SDL_GPUFilter minFilter,
    SDL_GPUFilter magFilter,
    SDL_GPUSamplerMipmapMode mipmapMode,
    bool comparisonEnabled,
    bool anisotropyEnabled)
{
    if (anisotropyEnabled) {
        return D3D12_ENCODE_ANISOTROPIC_FILTER(
            comparisonEnabled ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    }

    return D3D12_ENCODE_BASIC_FILTER(
        (minFilter == SDL_GPU_FILTER_LINEAR) ? 1 : 0,
        (magFilter == SDL_GPU_FILTER_LINEAR) ? 1 : 0,
        (mipmapMode == SDL_GPU_SAMPLERMIPMAPMODE_LINEAR) ? 1 : 0,
        comparisonEnabled ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD);
}"""
    sampler_old = """    samplerDesc.MaxAnisotropy = (Uint32)createinfo->max_anisotropy;
    samplerDesc.ComparisonFunc = SDLToD3D12_CompareOp[createinfo->compare_op];
    samplerDesc.MinLOD = createinfo->min_lod;
    samplerDesc.MaxLOD = createinfo->max_lod;
    samplerDesc.MipLODBias = createinfo->mip_lod_bias;
    samplerDesc.BorderColor[0] = 0;
    samplerDesc.BorderColor[1] = 0;
    samplerDesc.BorderColor[2] = 0;
    samplerDesc.BorderColor[3] = 0;

    D3D12_INTERNAL_AssignStagingDescriptorHandle(
        renderer,
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
        &sampler->handle);

    ID3D12Device_CreateSampler(
        renderer->device,
        &samplerDesc,
        sampler->handle.cpuHandle);"""
    sampler_new = """    {
        Uint32 maxAniso = (Uint32)createinfo->max_anisotropy;
        if (maxAniso < 1) {
            maxAniso = 1;
        } else if (maxAniso > 16) {
            maxAniso = 16;
        }
        samplerDesc.MaxAnisotropy = maxAniso;
    }
    samplerDesc.ComparisonFunc = SDLToD3D12_CompareOp[createinfo->compare_op];
    samplerDesc.MinLOD = createinfo->min_lod;
    samplerDesc.MaxLOD = (createinfo->max_lod < createinfo->min_lod) ? createinfo->min_lod : createinfo->max_lod;
    samplerDesc.MipLODBias = SDL_clamp(createinfo->mip_lod_bias, -16.0f, 15.99f);
    samplerDesc.BorderColor[0] = 0;
    samplerDesc.BorderColor[1] = 0;
    samplerDesc.BorderColor[2] = 0;
    samplerDesc.BorderColor[3] = 0;

    D3D12_INTERNAL_AssignStagingDescriptorHandle(
        renderer,
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
        &sampler->handle);

    ID3D12Device_CreateSampler(
        renderer->device,
        &samplerDesc,
        sampler->handle.cpuHandle);
    {
        const HRESULT removed = ID3D12Device_GetDeviceRemovedReason(renderer->device);
        if (FAILED(removed)) {
            char smpMsg[256];
            SDL_snprintf(
                smpMsg,
                sizeof(smpMsg),
                "ID3D12Device::CreateSampler removed D3D12 device! [filter=0x%X aniso=%u minLod=%.2f maxLod=%.2f bias=%.3f]",
                (unsigned)samplerDesc.Filter,
                (unsigned)samplerDesc.MaxAnisotropy,
                (double)samplerDesc.MinLOD,
                (double)samplerDesc.MaxLOD,
                (double)samplerDesc.MipLODBias);
            D3D12_INTERNAL_SetError(renderer, smpMsg, removed);
            D3D12_INTERNAL_DestroySampler(sampler);
            return NULL;
        }
    }"""
    for old, new in [
        (filter_old, filter_new),
        (sampler_old, sampler_new),
    ]:
        if s.count(old) != 1:
            raise RuntimeError(f"Unexpected D3D12 hardening v4 anchor (count={s.count(old)}): {old[:70]!r}")
        s = s.replace(old, new, 1)
    p.write_text("// SGT D3D12 hardening v4\n" + s)

# Guard GPU_RenderReadPixels against null or undersized backbuffer textures
# (for example when the window is minimized or hidden).
rg = Path(sys.argv[1]) / "src/render/gpu/SDL_render_gpu.c"
if rg.exists():
    rgs = rg.read_text()
    rg_marker = "// SGT GPU_RenderReadPixels null backbuffer guard"
    if rg_marker not in rgs:
        rg_old = """    } else {
        gpu_tex = data->backbuffer.texture;
        pixfmt = SDL_GetPixelFormatFromGPUTextureFormat(data->backbuffer.format);

        if (pixfmt == SDL_PIXELFORMAT_UNKNOWN) {"""
        rg_new = """    } else {
        gpu_tex = data->backbuffer.texture;
        pixfmt = SDL_GetPixelFormatFromGPUTextureFormat(data->backbuffer.format);

        if (!gpu_tex) {
            SDL_SetError("Backbuffer texture is unavailable");
            return NULL;
        }

        if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
            (Uint32)(rect->x + rect->w) > data->backbuffer.width ||
            (Uint32)(rect->y + rect->h) > data->backbuffer.height) {
            SDL_SetError("Readback rect exceeds backbuffer dimensions");
            return NULL;
        }

        if (pixfmt == SDL_PIXELFORMAT_UNKNOWN) {"""
        if rgs.count(rg_old) != 1:
            raise RuntimeError("Unexpected GPU_RenderReadPixels anchor")
        rg.write_text(rg_marker + "\n" + rgs.replace(rg_old, rg_new, 1))




