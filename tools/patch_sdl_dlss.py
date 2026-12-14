"""Add a narrow, versioned D3D12 NGX bridge; keep SDL ownership/state tracking."""
import sys
from pathlib import Path
root = Path(sys.argv[1])
p = root / "src/gpu/d3d12/SDL_gpu_d3d12.c"
s = p.read_text()
marker = "// SGT native compute bridge v1"
if marker not in s:
    anchor = "static void D3D12_INTERNAL_WriteGPUDescriptors("
    assert s.count(anchor) == 1, "Unexpected SDL native-compute bridge anchor"
    bridge = r"""// SGT native compute bridge v1. Called outside SDL passes, on the render thread.
// No private layouts escape this translation unit. Inputs stay read-only; the
// final texture is UAV output. Track all resources through SDL submission/fences.
typedef bool (SDLCALL *SGTNativeComputeCallback)(void *, void *, void **, Uint32, void *);
SDL_DECLSPEC void * SDLCALL SDL_SGT_GetD3D12Device_v1(SDL_GPUDevice *device)
{
    if (!device || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") != 0) {
        return NULL;
    }
    return ((D3D12Renderer *)device->driverData)->device;
}
SDL_DECLSPEC bool SDLCALL SDL_SGT_RunD3D12Compute_v1(SDL_GPUCommandBuffer *command,
    SDL_GPUTexture **textures, Uint32 count, SGTNativeComputeCallback callback, void *userdata)
{
    D3D12CommandBuffer *cmd = (D3D12CommandBuffer *)command;
    void *resources[8];
    D3D12Texture *tracked[8];
    if (!command || !callback || count > 8) {
        return SDL_SetError("Invalid native compute bridge call");
    }
    for (Uint32 i = 0; i < count; ++i) {
        tracked[i] = ((D3D12TextureContainer *)textures[i])->activeTexture;
        resources[i] = tracked[i]->resource;
        D3D12_INTERNAL_TrackTexture(cmd, tracked[i]);
        D3D12_INTERNAL_TextureTransitionFromDefaultUsage(cmd,
            i + 1 == count ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
    }
    bool ok = callback(cmd->renderer->device, cmd->graphicsCommandList, resources, count, userdata);
    for (Uint32 i = 0; i < count; ++i) {
        D3D12_INTERNAL_TextureTransitionToDefaultUsage(cmd,
            i + 1 == count ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
    }
    // NGX changes descriptor heaps/root signatures. Restore SDL heaps; subsequent
    // SDL passes bind their pipelines and descriptors normally. Never cycle them.
    if (cmd->gpuDescriptorHeaps[0] && cmd->gpuDescriptorHeaps[1]) {
        ID3D12DescriptorHeap *heaps[2] = {cmd->gpuDescriptorHeaps[0]->handle,
                                        cmd->gpuDescriptorHeaps[1]->handle};
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd->graphicsCommandList, 2, heaps);
    }
    return ok;
}

"""
    p.write_text(s.replace(anchor, bridge + anchor, 1))
# SDL_internal.h hides SDL_DECLSPEC for private implementation symbols. This
# deliberately narrow extension bypasses dynapi and exports its versioned ABI.
s = p.read_text()

# Apply to both fresh and previously patched SDL trees without replacing the
# command counters or descriptor invalidation installed by patch_sdl_tracking.
if "// SGT unique compute inputs" not in s:
    begin = """        D3D12_INTERNAL_TrackTexture(cmd, tracked[i]);
        D3D12_INTERNAL_TextureTransitionFromDefaultUsage(cmd,
            i + 1 == count ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :"""
    end = """        D3D12_INTERNAL_TextureTransitionToDefaultUsage(cmd,
            i + 1 == count ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :"""
    if s.count(begin) != 1 or s.count(end) != 1:
        raise RuntimeError("Unexpected SDL native compute transition anchors")
    s = s.replace(begin, """        // SGT unique compute inputs. Several read slots may use the same
        // fallback texture. Preserve every callback slot but transition once.
        if (i + 1 < count) {
            for (Uint32 j = 0; j < i; ++j) {
                if (resources[i] == resources[j]) {
                    tracked[i] = NULL;
                    break;
                }
            }
            if (!tracked[i]) continue;
        }
""" + begin, 1)
    s = s.replace(end, "        if (!tracked[i]) continue;\n" + end, 1)

s = s.replace("SDL_DECLSPEC void * SDLCALL SDL_SGT_", "__declspec(dllexport) void * SDLCALL SDL_SGT_")
s = s.replace("SDL_DECLSPEC bool SDLCALL SDL_SGT_", "__declspec(dllexport) bool SDLCALL SDL_SGT_")
p.write_text(s)
print("SDL D3D12 native-compute bridge ready")
