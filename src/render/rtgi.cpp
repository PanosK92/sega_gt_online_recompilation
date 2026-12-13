#include "render/rtgi.h"
#include "app/package_paths.h"
#include "render/xbox_shaders.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#endif

namespace sgt::host
{

#ifdef _WIN32
namespace
{
using Microsoft::WRL::ComPtr;
using NativeDevice = void* (SDLCALL*)(SDL_GPUDevice*);
using NativeCompute = bool (SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32,
                                      bool (SDLCALL*)(void*, void*, void**, Uint32, void*), void*);

constexpr uint32_t kFrameRing = 3u;
constexpr uint32_t kCacheWords = (1u << 19) * 6u; // common_radiance_cache.hlsl
constexpr uint32_t kProbeBytes = 32u;
constexpr uint32_t kMaxDynamicVerts = 131072u;
constexpr uint32_t kMaxDynamicTris = 98304u;
constexpr uint32_t kMaxDynamicIndices = kMaxDynamicTris * 3u;
constexpr uint32_t kDescriptorsPerPass = 15u; // 10 SRVs + 5 UAVs
constexpr uint32_t kPassesPerFrame = 13u; // 2 placement, trace, 4 filter, integrate, temporal, 3 denoise, reflections
constexpr uint32_t kDescriptorsPerFrame = kDescriptorsPerPass * kPassesPerFrame;
constexpr uint32_t kTotalHeapDescriptors = kDescriptorsPerFrame * kFrameRing;

constexpr uint32_t adaptive_grid_words(uint32_t uniform_count)
{
    // Allocator, four 8x8 slots per tile for each of two frames, then their packed grid dimensions.
    return 1u + 2u * (4u * uniform_count) + 2u;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // D3D12 CBV requires 256-byte alignment padding
#endif
struct alignas(256) RtgiConstantsGpu
{
    std::array<float, 4> projection;
    std::array<float, 4> view_sign;
    std::array<float, 4> inv_view_row0;
    std::array<float, 4> inv_view_row1;
    std::array<float, 4> inv_view_row2;
    std::array<float, 4> view_proj_row0;
    std::array<float, 4> view_proj_row1;
    std::array<float, 4> view_proj_row2;
    std::array<float, 4> view_proj_row3;
    std::array<float, 4> cam_right;
    std::array<float, 4> cam_up;
    std::array<float, 4> cam_forward;
    std::array<float, 4> old_cam_right;
    std::array<float, 4> old_cam_up;
    std::array<float, 4> old_cam_forward;
    std::array<float, 4> sizes;
    std::array<float, 4> inv_sizes;
    std::array<float, 4> mirror_rect;
    std::array<float, 4> sun_dir_strength;
    std::array<float, 4> sun_color_shadow;
    std::array<float, 4> sky_zenith;
    std::array<float, 4> sky_horizon;
    std::array<float, 4> sky_sun_side;
    std::array<float, 4> sky_ground;
    std::array<uint32_t, 4> frame_flags;
    std::array<RtgiLocalLight, 4> local_lights;
    std::array<RtgiHeadlight, 6> headlights;
    std::array<float, 4> previous_clip_x, previous_clip_y, previous_clip_w;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct RtInstanceMetaGpu
{
    uint32_t tri_attr_offset = 0;
    uint32_t flags = 1;
    float pad0 = 0.0f;
    float pad1 = 0.0f;
    std::array<float, 4> albedo_tint{1.0f, 1.0f, 1.0f, 0.0f};
};
static_assert(sizeof(RtInstanceMetaGpu) == 32, "RtInstanceMetaGpu must match HLSL layout");

DXGI_FORMAT resolve_srv_format(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT:             return DXGI_FORMAT_R32_FLOAT;
    default:                                return fmt;
    }
}

ComPtr<ID3D12Resource> create_buffer(ID3D12Device* dev, uint64_t bytes, D3D12_HEAP_TYPE heap,
                                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial_state)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (std::max<uint64_t>)(bytes, 256ull);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, initial_state, nullptr, IID_PPV_ARGS(&res))))
    {
        return nullptr;
    }
    return res;
}

void write_buffer_srv(ID3D12Device* dev, ID3D12Resource* res, uint32_t count, uint32_t stride,
                      D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = (std::max)(count, 1u);
    srv.Buffer.StructureByteStride = stride;
    dev->CreateShaderResourceView(res, &srv, cpu_handle);
}

void write_buffer_uav(ID3D12Device* dev, ID3D12Resource* res, uint32_t count, uint32_t stride,
                      D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0;
    uav.Buffer.NumElements = (std::max)(count, 1u);
    uav.Buffer.StructureByteStride = stride;
    dev->CreateUnorderedAccessView(res, nullptr, &uav, cpu_handle);
}

void write_tex2d_srv(ID3D12Device* dev, ID3D12Resource* res, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle)
{
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = resolve_srv_format(d.Format);
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(res, &srv, cpu_handle);
}

void write_tex2d_uav(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = fmt;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    dev->CreateUnorderedAccessView(res, nullptr, &uav, cpu_handle);
}

void write_tlas_srv(ID3D12Device* dev, D3D12_GPU_VIRTUAL_ADDRESS gpu_va, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.RaytracingAccelerationStructure.Location = gpu_va;
    dev->CreateShaderResourceView(nullptr, &srv, cpu_handle);
}
} // namespace
#endif

struct RtgiSystem::Impl
{
    SDL_GPUDevice* gpu = nullptr;
    bool is_supported = false;
    std::string status = "Aether GI unavailable";

#ifdef _WIN32
    NativeCompute run_compute = nullptr;
    ComPtr<ID3D12Device5> device5;
    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso_place, pso_trace, pso_filter;
    ComPtr<ID3D12PipelineState> pso_integrate, pso_temporal, pso_denoise;
    ComPtr<ID3D12PipelineState> pso_reflect;
    ComPtr<ID3D12DescriptorHeap> srv_uav_heap;
    uint32_t desc_inc = 0;

    // Constant buffers (ring-buffered across kFrameRing).
    std::array<ComPtr<ID3D12Resource>, kFrameRing> cb_resources;
    std::array<RtgiConstantsGpu*, kFrameRing> cb_mapped{};

    // World-space Spatial Hash Radiance Cache (Spartan).
    ComPtr<ID3D12Resource> hash_buffer;
    ComPtr<ID3D12Resource> hash_clear_upload;
    bool hash_needs_clear = true;

    // Static course geometry + BLAS.
    uint64_t static_revision = 0;
    uint32_t static_vert_count = 0;
    uint32_t static_index_count = 0;
    uint32_t static_tri_count = 0;
    bool static_blas_dirty = false;
    ComPtr<ID3D12Resource> static_vb_upload;
    ComPtr<ID3D12Resource> static_ib_upload;
    ComPtr<ID3D12Resource> static_vb;
    ComPtr<ID3D12Resource> static_ib;
    ComPtr<ID3D12Resource> static_blas;
    ComPtr<ID3D12Resource> static_blas_scratch;

    // Combined triangle attributes buffer: [0..static_tri_count-1] static, followed by kFrameRing dynamic slices.
    ComPtr<ID3D12Resource> tri_attrs_buffer;
    ComPtr<ID3D12Resource> tri_attrs_static_upload;
    uint32_t tri_attrs_static_cap = 0;
    bool tri_attrs_static_dirty = false;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tri_attrs_dyn_upload;
    std::array<RtTriangleAttr*, kFrameRing> tri_attrs_dyn_mapped{};

    // Dynamic mesh per-frame ring buffers + dynamic BLAS + TLAS.
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_vb_upload;
    std::array<std::array<float, 3>*, kFrameRing> dyn_vb_mapped{};
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_ib_upload;
    std::array<uint32_t*, kFrameRing> dyn_ib_mapped{};
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_blas;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_blas_scratch;
    std::array<uint64_t, kFrameRing> dyn_blas_size{};
    std::array<uint64_t, kFrameRing> dyn_scratch_size{};

    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas_scratch;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas_instances_upload;
    std::array<D3D12_RAYTRACING_INSTANCE_DESC*, kFrameRing> tlas_instances_mapped{};
    std::array<ComPtr<ID3D12Resource>, kFrameRing> inst_meta_upload;
    std::array<RtInstanceMetaGpu*, kFrameRing> inst_meta_mapped{};

    unsigned out_w = 0;
    unsigned out_h = 0;
    uint32_t grid_w = 0, grid_h = 0, adaptive_capacity = 0;
    std::array<ComPtr<ID3D12Resource>, 2> probes, radiance, history;
    ComPtr<ID3D12Resource> adaptive_grid, filtered, irradiance, raw;
    std::array<float, 4> previous_x{}, previous_y{}, previous_w{};
    SDL_GPUTexture* sdl_output = nullptr;
    SDL_GPUTexture* sdl_refl_output = nullptr;
    bool refl_ran_last_frame = false;

    uint32_t frame_ring_cursor = 0;
    uint32_t history_slot = 0;
    bool history_valid = false;

    explicit Impl(SDL_GPUDevice* d) : gpu(d)
    {
        if (!gpu)
        {
            status = "Aether GI unavailable: null GPU device";
            return;
        }
        const char* driver = SDL_GetGPUDeviceDriver(gpu);
        if (!driver || SDL_strcmp(driver, "direct3d12") != 0)
        {
            status = "Aether GI unavailable: DXR 1.1 currently requires Direct3D 12 backend";
            return;
        }
        HMODULE mod = GetModuleHandleW(L"SDL3.dll");
        if (!mod)
        {
            status = "Aether GI unavailable: SDL3.dll not loaded";
            return;
        }
        auto get_dev = reinterpret_cast<NativeDevice>(GetProcAddress(mod, "SDL_SGT_GetD3D12Device_v1"));
        run_compute = reinterpret_cast<NativeCompute>(GetProcAddress(mod, "SDL_SGT_RunD3D12Compute_v1"));
        if (!get_dev || !run_compute)
        {
            status = "Aether GI unavailable: SDL D3D12 native compute bridge missing";
            return;
        }
        auto* base_dev = static_cast<ID3D12Device*>(get_dev(gpu));
        if (!base_dev || FAILED(base_dev->QueryInterface(IID_PPV_ARGS(&device5))) || !device5)
        {
            status = "Aether GI unavailable: ID3D12Device5 not supported";
            return;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
        if (FAILED(device5->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) ||
            opts5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
        {
            status = "Aether GI unavailable: GPU/driver lacks DXR 1.1 inline RayQuery";
            return;
        }
        if (!create_pipelines_and_persistent_resources())
        {
            return;
        }
        is_supported = true;
        status = "Aether GI + RT Reflections ready (DXR 1.1 multi-bounce screen probes)";
    }

    ~Impl()
    {
        if (gpu)
        {
            SDL_WaitForGPUIdle(gpu);
            if (sdl_output)
            {
                SDL_ReleaseGPUTexture(gpu, sdl_output);
                sdl_output = nullptr;
            }
            if (sdl_refl_output)
            {
                SDL_ReleaseGPUTexture(gpu, sdl_refl_output);
                sdl_refl_output = nullptr;
            }
        }
    }

    bool create_pipelines_and_persistent_resources()
    {
        // Root signature:
        //   [0] Root CBV (b0, space0)
        //   [1] Descriptor Table: SRVs t0..t9 (10 descriptors)
        //   [2] Descriptor Table: UAVs u0..u4 (5 descriptors)
        //   [3] Probe grid and phase (b1)
        //   Static Samplers: s0 = Linear Clamp, s1 = Point Clamp
        D3D12_DESCRIPTOR_RANGE srv_range{};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 10;
        srv_range.BaseShaderRegister = 0;
        srv_range.RegisterSpace = 0;
        srv_range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_DESCRIPTOR_RANGE uav_range{};
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = 5;
        uav_range.BaseShaderRegister = 0;
        uav_range.RegisterSpace = 0;
        uav_range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].Descriptor.RegisterSpace = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv_range;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uav_range;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[3].Constants = {1, 0, 4}; // b1: grid dimensions, adaptive capacity and pass phase

        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[0].ShaderRegister = 0;
        samplers[0].RegisterSpace = 0;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        samplers[1] = samplers[0];
        samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[1].ShaderRegister = 1;

        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.NumParameters = 4;
        rs_desc.pParameters = params;
        rs_desc.NumStaticSamplers = 2;
        rs_desc.pStaticSamplers = samplers;

        ComPtr<ID3DBlob> sig_blob, err_blob;
        using SerializeRootSigFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        HMODULE d3d12_mod = GetModuleHandleW(L"d3d12.dll");
        if (!d3d12_mod) d3d12_mod = LoadLibraryW(L"d3d12.dll");
        auto serialize_rs = d3d12_mod ? reinterpret_cast<SerializeRootSigFn>(GetProcAddress(d3d12_mod, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize_rs || FAILED(serialize_rs(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob)))
        {
            status = "Aether GI unavailable: failed to serialize D3D12 root signature";
            return false;
        }
        if (FAILED(device5->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(),
                                                IID_PPV_ARGS(&root_sig))))
        {
            status = "Aether GI unavailable: failed to create D3D12 root signature";
            return false;
        }

        const auto load_pso = [&](const char* shader_name, ComPtr<ID3D12PipelineState>& out_pso) -> bool
        {
            const auto path = cache_directory() / "shaders" / (std::string(shader_name) + ".comp.dxil");
            const auto code = sgt::render::cached_shader_bytecode(path);
            if (!code || code->empty())
            {
                status = std::string("Aether GI unavailable: missing shader ") + shader_name + ".comp.dxil";
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = root_sig.Get();
            desc.CS.pShaderBytecode = code->data();
            desc.CS.BytecodeLength = code->size();
            if (FAILED(device5->CreateComputePipelineState(&desc, IID_PPV_ARGS(&out_pso))))
            {
                status = std::string("Aether GI unavailable: failed to create PSO for ") + shader_name;
                return false;
            }
            return true;
        };

        if (!load_pso("rt_gi_probe_place", pso_place) ||
            !load_pso("rt_gi_probe_trace", pso_trace) ||
            !load_pso("rt_gi_probe_filter", pso_filter) ||
            !load_pso("rt_gi_integrate", pso_integrate) ||
            !load_pso("rt_gi_temporal", pso_temporal) ||
            !load_pso("rt_gi_denoise", pso_denoise) ||
            !load_pso("rtgi_reflect", pso_reflect))
        {
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kTotalHeapDescriptors;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device5->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_uav_heap))))
        {
            status = "Aether GI unavailable: failed to create descriptor heap";
            return false;
        }
        desc_inc = device5->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Allocate Spartan spatial hash radiance cache + zeroed upload buffer for clean clears.
        const uint64_t hash_bytes = uint64_t(kCacheWords) * sizeof(uint32_t);
        hash_buffer = create_buffer(device5.Get(), hash_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        hash_clear_upload = create_buffer(device5.Get(), hash_bytes, D3D12_HEAP_TYPE_UPLOAD,
                                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!hash_buffer || !hash_clear_upload)
        {
            status = "Aether GI unavailable: failed to allocate radiance hash grid";
            return false;
        }
        void* hash_zero = nullptr;
        if (FAILED(hash_clear_upload->Map(0, nullptr, &hash_zero)) || !hash_zero)
        {
            status = "Aether GI unavailable: failed to map radiance cache reset buffer";
            return false;
        }
        std::memset(hash_zero, 0, size_t(hash_bytes));
        hash_clear_upload->Unmap(0, nullptr);

        // Pre-allocate TLAS size for 2 instances (instance 0 = static track, instance 1 = dynamic cars/showroom).
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_in{};
        tlas_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlas_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        tlas_in.NumDescs = 2;
        tlas_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_info{};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_in, &tlas_info);

        // Pre-allocate ring-buffered CBs, dynamic geometry upload buffers, dynamic BLAS, TLAS, and instance metadata.
        for (uint32_t i = 0; i < kFrameRing; ++i)
        {
            cb_resources[i] = create_buffer(device5.Get(), sizeof(RtgiConstantsGpu), D3D12_HEAP_TYPE_UPLOAD,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            dyn_vb_upload[i] = create_buffer(device5.Get(), uint64_t(kMaxDynamicVerts) * sizeof(std::array<float, 3>),
                                             D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            dyn_ib_upload[i] = create_buffer(device5.Get(), uint64_t(kMaxDynamicIndices) * sizeof(uint32_t),
                                             D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            tri_attrs_dyn_upload[i] = create_buffer(device5.Get(), uint64_t(kMaxDynamicTris) * sizeof(RtTriangleAttr),
                                                    D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            tlas[i] = create_buffer(device5.Get(), (std::max<uint64_t>)(tlas_info.ResultDataMaxSizeInBytes, 65536ull),
                                    D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
            tlas_scratch[i] = create_buffer(device5.Get(), (std::max<uint64_t>)(tlas_info.ScratchDataSizeInBytes, 65536ull),
                                            D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            tlas_instances_upload[i] = create_buffer(device5.Get(), 4ull * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                                                     D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            inst_meta_upload[i] = create_buffer(device5.Get(), 4ull * sizeof(RtInstanceMetaGpu),
                                                D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);

            if (!cb_resources[i] || !dyn_vb_upload[i] || !dyn_ib_upload[i] || !tri_attrs_dyn_upload[i] ||
                !tlas[i] || !tlas_scratch[i] || !tlas_instances_upload[i] || !inst_meta_upload[i])
            {
                status = "Aether GI unavailable: failed to allocate ring-buffered DXR resources";
                return false;
            }
            void* p = nullptr;
            cb_resources[i]->Map(0, nullptr, &p);
            cb_mapped[i] = static_cast<RtgiConstantsGpu*>(p);
            dyn_vb_upload[i]->Map(0, nullptr, &p);
            dyn_vb_mapped[i] = static_cast<std::array<float, 3>*>(p);
            dyn_ib_upload[i]->Map(0, nullptr, &p);
            dyn_ib_mapped[i] = static_cast<uint32_t*>(p);
            tri_attrs_dyn_upload[i]->Map(0, nullptr, &p);
            tri_attrs_dyn_mapped[i] = static_cast<RtTriangleAttr*>(p);
            tlas_instances_upload[i]->Map(0, nullptr, &p);
            tlas_instances_mapped[i] = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(p);
            inst_meta_upload[i]->Map(0, nullptr, &p);
            inst_meta_mapped[i] = static_cast<RtInstanceMetaGpu*>(p);
        }

        // Initial combined triangle-attributes buffer (0 static tris + kFrameRing * kMaxDynamicTris dynamic slices).
        ensure_tri_attrs_buffer(0u);
        return tri_attrs_buffer != nullptr;
    }

    void ensure_tri_attrs_buffer(uint32_t required_static_tris)
    {
        if (tri_attrs_buffer && required_static_tris <= tri_attrs_static_cap)
        {
            return;
        }
        SDL_WaitForGPUIdle(gpu);
        tri_attrs_static_cap = (std::max)(required_static_tris, 65536u);
        const uint64_t total_tris = uint64_t(tri_attrs_static_cap) + uint64_t(kFrameRing) * kMaxDynamicTris;
        tri_attrs_buffer = create_buffer(device5.Get(), total_tris * sizeof(RtTriangleAttr),
                                         D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    void set_static_course(const RtStaticCourseMesh* mesh)
    {
        if (!is_supported) return;
        if (!mesh || mesh->positions.empty() || mesh->indices.empty() || mesh->tri_attrs.empty())
        {
            if (static_revision != 0)
            {
                SDL_WaitForGPUIdle(gpu);
                static_revision = 0;
                static_vert_count = 0;
                static_index_count = 0;
                static_tri_count = 0;
                static_blas_dirty = false;
                tri_attrs_static_dirty = false;
                static_vb.Reset();
                static_ib.Reset();
                static_blas.Reset();
                static_blas_scratch.Reset();
                hash_needs_clear = true;
            }
            return;
        }
        if (mesh->revision == static_revision) return;

        SDL_WaitForGPUIdle(gpu);
        static_revision = mesh->revision;
        static_vert_count = uint32_t(mesh->positions.size());
        static_index_count = uint32_t(mesh->indices.size());
        static_tri_count = uint32_t(mesh->tri_attrs.size());

        const uint64_t vb_bytes = uint64_t(static_vert_count) * sizeof(std::array<float, 3>);
        const uint64_t ib_bytes = uint64_t(static_index_count) * sizeof(uint32_t);
        const uint64_t attr_bytes = uint64_t(static_tri_count) * sizeof(RtTriangleAttr);

        static_vb_upload = create_buffer(device5.Get(), vb_bytes, D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        static_ib_upload = create_buffer(device5.Get(), ib_bytes, D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        tri_attrs_static_upload = create_buffer(device5.Get(), attr_bytes, D3D12_HEAP_TYPE_UPLOAD,
                                                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        static_vb = create_buffer(device5.Get(), vb_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        static_ib = create_buffer(device5.Get(), ib_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        ensure_tri_attrs_buffer(static_tri_count);

        if (!static_vb_upload || !static_ib_upload || !tri_attrs_static_upload ||
            !static_vb || !static_ib || !tri_attrs_buffer)
        {
            static_vert_count = static_index_count = static_tri_count = 0;
            return;
        }

        void* p = nullptr;
        static_vb_upload->Map(0, nullptr, &p);
        std::memcpy(p, mesh->positions.data(), size_t(vb_bytes));
        static_vb_upload->Unmap(0, nullptr);

        static_ib_upload->Map(0, nullptr, &p);
        std::memcpy(p, mesh->indices.data(), size_t(ib_bytes));
        static_ib_upload->Unmap(0, nullptr);

        tri_attrs_static_upload->Map(0, nullptr, &p);
        std::memcpy(p, mesh->tri_attrs.data(), size_t(attr_bytes));
        tri_attrs_static_upload->Unmap(0, nullptr);

        D3D12_RAYTRACING_GEOMETRY_DESC geom{};
        geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geom.Triangles.VertexBuffer.StartAddress = static_vb->GetGPUVirtualAddress();
        geom.Triangles.VertexBuffer.StrideInBytes = sizeof(std::array<float, 3>);
        geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geom.Triangles.VertexCount = static_vert_count;
        geom.Triangles.IndexBuffer = static_ib->GetGPUVirtualAddress();
        geom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geom.Triangles.IndexCount = static_index_count;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = 1;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = &geom;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

        static_blas = create_buffer(device5.Get(), info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        static_blas_scratch = create_buffer(device5.Get(), info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        static_blas_dirty = (static_blas != nullptr && static_blas_scratch != nullptr);
        tri_attrs_static_dirty = true;
        hash_needs_clear = true;
    }

    bool ensure_targets(unsigned w, unsigned h)
    {
        if (sdl_output && sdl_refl_output && out_w == w && out_h == h) return true;
        SDL_WaitForGPUIdle(gpu);
        if (sdl_output)
        {
            SDL_ReleaseGPUTexture(gpu, sdl_output);
            sdl_output = nullptr;
        }
        if (sdl_refl_output)
        {
            SDL_ReleaseGPUTexture(gpu, sdl_refl_output);
            sdl_refl_output = nullptr;
        }
        out_w = out_h = 0;
        history_valid = false;
        grid_w = (w + 15u) / 16u;
        grid_h = (h + 15u) / 16u;
        const uint32_t uniform_count = grid_w * grid_h;
        adaptive_capacity = std::max(uniform_count / 4u, 64u);
        const uint32_t count = uniform_count + adaptive_capacity;
        const uint32_t atlas_h = (count + grid_w - 1u) / grid_w;

        const auto buffer = [&](uint64_t bytes)
        {
            return create_buffer(device5.Get(), bytes, D3D12_HEAP_TYPE_DEFAULT,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        adaptive_grid = buffer(adaptive_grid_words(uniform_count) * sizeof(uint32_t));
        if (!adaptive_grid) return false;
        for (auto& data : probes)
        {
            data = buffer(count * kProbeBytes);
            if (!data) return false;
        }

        const auto texture = [&](ComPtr<ID3D12Resource>& target, unsigned width, unsigned height)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = width;
            desc.Height = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            target.Reset();
            return SUCCEEDED(device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&target)));
        };
        const auto atlas = [&](ComPtr<ID3D12Resource>& target)
        {
            return texture(target, grid_w * 8u, atlas_h * 8u);
        };
        if (!atlas(radiance[0]) || !atlas(radiance[1]) || !atlas(filtered) || !atlas(irradiance) ||
            !texture(history[0], w, h) || !texture(history[1], w, h) || !texture(raw, w, h))
            return false;

        SDL_GPUTextureCreateInfo td{};
        td.type = SDL_GPU_TEXTURETYPE_2D;
        td.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        td.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        td.width = w;
        td.height = h;
        td.layer_count_or_depth = 1;
        td.num_levels = 1;
        sdl_output = SDL_CreateGPUTexture(gpu, &td);
        sdl_refl_output = SDL_CreateGPUTexture(gpu, &td);
        if (!sdl_output || !sdl_refl_output) return false;

        out_w = w;
        out_h = h;
        return true;
    }

    struct CallbackCtx
    {
        Impl* self = nullptr;
        uint32_t ring = 0;
        uint32_t dyn_verts = 0;
        uint32_t dyn_indices = 0;
        uint32_t dyn_tris = 0;
        bool use_static = false;
        bool use_dynamic = false;
        bool clear_hash = false;
    };

    static bool SDLCALL dispatch_callback(void*, void* raw_cmd, void** resources, Uint32 count, void* userdata)
    {
        if (count < 6 || !raw_cmd || !userdata) return false;
        auto& ctx = *static_cast<CallbackCtx*>(userdata);
        auto& self = *ctx.self;
        auto* base_cmd = static_cast<ID3D12GraphicsCommandList*>(raw_cmd);
        ComPtr<ID3D12GraphicsCommandList4> cmd;
        if (FAILED(base_cmd->QueryInterface(IID_PPV_ARGS(&cmd))) || !cmd) return false;

        auto* res_scene = static_cast<ID3D12Resource*>(resources[0]);
        auto* res_ao_geom = static_cast<ID3D12Resource*>(resources[1]);
        auto* res_old_geom = static_cast<ID3D12Resource*>(resources[2]);
        auto* res_velocity = static_cast<ID3D12Resource*>(resources[3]);
        auto* res_pbr_spec = static_cast<ID3D12Resource*>(resources[4]);
        auto* res_full_out = static_cast<ID3D12Resource*>(resources[5]);

        const uint32_t slot = ctx.ring;
        const uint32_t dyn_attr_offset = self.tri_attrs_static_cap + slot * kMaxDynamicTris;

        // 1. Optional Spartan spatial hash clear on course/scene transitions.
        if (ctx.clear_hash)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = self.hash_buffer.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmd->ResourceBarrier(1, &b);
            cmd->CopyResource(self.hash_buffer.Get(), self.hash_clear_upload.Get());
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            cmd->ResourceBarrier(1, &b);
        }

        // 2. Upload & build static course BLAS once per course load.
        if (self.static_blas_dirty && ctx.use_static)
        {
            cmd->CopyBufferRegion(self.static_vb.Get(), 0, self.static_vb_upload.Get(), 0,
                                  uint64_t(self.static_vert_count) * sizeof(std::array<float, 3>));
            cmd->CopyBufferRegion(self.static_ib.Get(), 0, self.static_ib_upload.Get(), 0,
                                  uint64_t(self.static_index_count) * sizeof(uint32_t));
            D3D12_RESOURCE_BARRIER b[2]{};
            b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition.pResource = self.static_vb.Get();
            b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            b[1] = b[0];
            b[1].Transition.pResource = self.static_ib.Get();
            cmd->ResourceBarrier(2, b);

            D3D12_RAYTRACING_GEOMETRY_DESC geom{};
            geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geom.Triangles.VertexBuffer.StartAddress = self.static_vb->GetGPUVirtualAddress();
            geom.Triangles.VertexBuffer.StrideInBytes = sizeof(std::array<float, 3>);
            geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geom.Triangles.VertexCount = self.static_vert_count;
            geom.Triangles.IndexBuffer = self.static_ib->GetGPUVirtualAddress();
            geom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geom.Triangles.IndexCount = self.static_index_count;

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.DestAccelerationStructureData = self.static_blas->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = self.static_blas_scratch->GetGPUVirtualAddress();
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            build.Inputs.NumDescs = 1;
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = &geom;
            cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = self.static_blas.Get();
            cmd->ResourceBarrier(1, &uav);
            self.static_blas_dirty = false;
        }

        // 3. Copy static and/or dynamic triangle attributes into combined GPU buffer.
        if (self.tri_attrs_static_dirty || ctx.use_dynamic)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = self.tri_attrs_buffer.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmd->ResourceBarrier(1, &b);

            if (self.tri_attrs_static_dirty && self.static_tri_count > 0)
            {
                cmd->CopyBufferRegion(self.tri_attrs_buffer.Get(), 0,
                                      self.tri_attrs_static_upload.Get(), 0,
                                      uint64_t(self.static_tri_count) * sizeof(RtTriangleAttr));
                self.tri_attrs_static_dirty = false;
            }
            if (ctx.use_dynamic && ctx.dyn_tris > 0)
            {
                cmd->CopyBufferRegion(self.tri_attrs_buffer.Get(),
                                      uint64_t(dyn_attr_offset) * sizeof(RtTriangleAttr),
                                      self.tri_attrs_dyn_upload[slot].Get(), 0,
                                      uint64_t(ctx.dyn_tris) * sizeof(RtTriangleAttr));
            }

            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            cmd->ResourceBarrier(1, &b);
        }

        // 4. Build per-frame dynamic BLAS (cars + showroom/garage meshes).
        if (ctx.use_dynamic)
        {
            D3D12_RAYTRACING_GEOMETRY_DESC geom{};
            geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geom.Triangles.VertexBuffer.StartAddress = self.dyn_vb_upload[slot]->GetGPUVirtualAddress();
            geom.Triangles.VertexBuffer.StrideInBytes = sizeof(std::array<float, 3>);
            geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geom.Triangles.VertexCount = ctx.dyn_verts;
            geom.Triangles.IndexBuffer = self.dyn_ib_upload[slot]->GetGPUVirtualAddress();
            geom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geom.Triangles.IndexCount = ctx.dyn_indices;

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.DestAccelerationStructureData = self.dyn_blas[slot]->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = self.dyn_blas_scratch[slot]->GetGPUVirtualAddress();
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            build.Inputs.NumDescs = 1;
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = &geom;
            cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = self.dyn_blas[slot].Get();
            cmd->ResourceBarrier(1, &uav);
        }

        // 5. Build 1-or-2 instance TLAS.
        uint32_t inst_count = 0;
        const auto add_instance = [&](D3D12_GPU_VIRTUAL_ADDRESS blas_va, uint32_t attr_offset)
        {
            auto& desc = self.tlas_instances_mapped[slot][inst_count];
            std::memset(&desc, 0, sizeof(desc));
            desc.Transform[0][0] = 1.0f;
            desc.Transform[1][1] = 1.0f;
            desc.Transform[2][2] = 1.0f;
            desc.InstanceID = inst_count;
            desc.InstanceMask = 0xFFu;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            desc.AccelerationStructure = blas_va;

            auto& meta = self.inst_meta_mapped[slot][inst_count];
            meta.tri_attr_offset = attr_offset;
            meta.flags = 1u; // Already world-space normals.
            meta.albedo_tint = {1.0f, 1.0f, 1.0f, 0.0f};
            ++inst_count;
        };
        if (ctx.use_static && self.static_blas)
            add_instance(self.static_blas->GetGPUVirtualAddress(), 0u);
        if (ctx.use_dynamic && self.dyn_blas[slot])
            add_instance(self.dyn_blas[slot]->GetGPUVirtualAddress(), dyn_attr_offset);
        if (inst_count == 0) return false;

        {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlas_build{};
            tlas_build.DestAccelerationStructureData = self.tlas[slot]->GetGPUVirtualAddress();
            tlas_build.ScratchAccelerationStructureData = self.tlas_scratch[slot]->GetGPUVirtualAddress();
            tlas_build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            tlas_build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            tlas_build.Inputs.NumDescs = inst_count;
            tlas_build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            tlas_build.Inputs.InstanceDescs = self.tlas_instances_upload[slot]->GetGPUVirtualAddress();
            cmd->BuildRaytracingAccelerationStructure(&tlas_build, 0, nullptr);

            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = self.tlas[slot].Get();
            cmd->ResourceBarrier(1, &uav);
        }

        // 6. Bind our shader-visible descriptor heap and root signature.
        ID3D12DescriptorHeap* heaps[1]{self.srv_uav_heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(self.root_sig.Get());
        cmd->SetComputeRootConstantBufferView(0, self.cb_resources[slot]->GetGPUVirtualAddress());

        const uint32_t curr = self.history_slot;
        const uint32_t prev = curr ^ 1u;
        const uint32_t uniform_count = self.grid_w * self.grid_h;
        const uint32_t count_probes = uniform_count + self.adaptive_capacity;
        const uint32_t atlas_rows = (count_probes + self.grid_w - 1u) / self.grid_w;
        const uint32_t total_tri_attrs = self.tri_attrs_static_cap + kFrameRing * kMaxDynamicTris;

        uint32_t pass_index = 0;
        const auto dispatch = [&](ID3D12PipelineState* pipeline, uint32_t phase, uint32_t gx, uint32_t gy,
                                  ID3D12Resource* input, ID3D12Resource* input2, ID3D12Resource* output)
        {
            const uint32_t base = slot * kDescriptorsPerFrame + pass_index++ * kDescriptorsPerPass;
            auto cpu_base = self.srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
            auto gpu_base = self.srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
            cpu_base.ptr += SIZE_T(base) * self.desc_inc;
            gpu_base.ptr += UINT64(base) * self.desc_inc;

            const auto cpu_at = [&](uint32_t idx)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_base;
                h.ptr += SIZE_T(idx) * self.desc_inc;
                return h;
            };

            // SRVs t0..t9
            write_tlas_srv(self.device5.Get(), self.tlas[slot]->GetGPUVirtualAddress(), cpu_at(0));
            write_buffer_srv(self.device5.Get(), self.tri_attrs_buffer.Get(), total_tri_attrs, sizeof(RtTriangleAttr), cpu_at(1));
            write_buffer_srv(self.device5.Get(), self.inst_meta_upload[slot].Get(), 4u, sizeof(RtInstanceMetaGpu), cpu_at(2));
            write_tex2d_srv(self.device5.Get(), res_scene, cpu_at(3));
            write_tex2d_srv(self.device5.Get(), res_ao_geom, cpu_at(4));
            write_tex2d_srv(self.device5.Get(), res_old_geom, cpu_at(5));
            write_tex2d_srv(self.device5.Get(), res_velocity, cpu_at(6));
            write_tex2d_srv(self.device5.Get(), res_pbr_spec, cpu_at(7));
            write_tex2d_srv(self.device5.Get(), input ? input : res_scene, cpu_at(8));
            write_tex2d_srv(self.device5.Get(), input2 ? input2 : res_scene, cpu_at(9));

            write_buffer_uav(self.device5.Get(), self.probes[curr].Get(), count_probes, kProbeBytes, cpu_at(10));
            write_buffer_uav(self.device5.Get(), self.hash_buffer.Get(), kCacheWords, 4, cpu_at(11));
            write_buffer_uav(self.device5.Get(), self.adaptive_grid.Get(), adaptive_grid_words(uniform_count), sizeof(uint32_t), cpu_at(12));
            write_tex2d_uav(self.device5.Get(), output, DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_at(13));
            write_buffer_uav(self.device5.Get(), self.probes[prev].Get(), count_probes, kProbeBytes, cpu_at(14));

            D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = gpu_base;
            uav_gpu.ptr += UINT64(10u) * self.desc_inc;
            cmd->SetComputeRootDescriptorTable(1, gpu_base);
            cmd->SetComputeRootDescriptorTable(2, uav_gpu);
            const uint32_t constants[] = {self.grid_w, self.grid_h, self.adaptive_capacity, phase};
            cmd->SetComputeRoot32BitConstants(3, 4, constants, 0);
            cmd->SetPipelineState(pipeline);

            // SDL owns the final output transition. Internal atlases and histories
            // stay readable between dispatches. Probe buffers stay in UAV state.
            D3D12_RESOURCE_BARRIER transition{};
            transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            transition.Transition.pResource = output;
            transition.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            transition.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (output != res_full_out) cmd->ResourceBarrier(1, &transition);
            cmd->Dispatch(gx, gy, 1);
            if (output != res_full_out)
            {
                std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
                cmd->ResourceBarrier(1, &transition);
            }
            if (pipeline == self.pso_place.Get() || pipeline == self.pso_trace.Get() ||
                (pipeline == self.pso_filter.Get() && phase == 3))
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                cmd->ResourceBarrier(1, &barrier);
            }
        };

        for (uint32_t phase = 0; phase < 2; ++phase)
            dispatch(self.pso_place.Get(), phase, ((self.grid_w << phase) + 7) / 8, ((self.grid_h << phase) + 7) / 8,
                     nullptr, nullptr, res_full_out);

        auto* current = self.radiance[curr].Get();
        auto* filtered = self.filtered.Get();
        auto* irradiance = self.irradiance.Get();
        dispatch(self.pso_trace.Get(), 0, self.grid_w, atlas_rows, nullptr, self.radiance[prev].Get(), current);
        // Preserve unblurred radiance for next frame. The fourth pass converts to SH3 irradiance.
        ID3D12Resource* chain[] = {current, filtered, irradiance, filtered, irradiance};
        for (uint32_t phase = 0; phase < 4; ++phase)
            dispatch(self.pso_filter.Get(), phase, self.grid_w, atlas_rows, chain[phase], nullptr, chain[phase + 1]);

        const uint32_t gx = (self.out_w + 7u) / 8u;
        const uint32_t gy = (self.out_h + 7u) / 8u;
        auto* raw = self.raw.Get();
        auto* accumulated = self.history[curr].Get();
        auto* old = self.history[prev].Get();
        dispatch(self.pso_integrate.Get(), 0, gx, gy, irradiance, nullptr, raw);
        dispatch(self.pso_temporal.Get(), 0, gx, gy, raw, old, accumulated);
        dispatch(self.pso_denoise.Get(), 1, gx, gy, accumulated, raw, old);
        dispatch(self.pso_denoise.Get(), 2, gx, gy, old, accumulated, raw);
        dispatch(self.pso_denoise.Get(), 4, gx, gy, raw, accumulated, res_full_out);

        return true;
    }

    static bool SDLCALL dispatch_reflect_callback(void*, void* raw_cmd, void** resources, Uint32 count, void* userdata)
    {
        if (count < 5 || !raw_cmd || !userdata) return false;
        auto& ctx = *static_cast<CallbackCtx*>(userdata);
        auto& self = *ctx.self;
        auto* base_cmd = static_cast<ID3D12GraphicsCommandList*>(raw_cmd);
        ComPtr<ID3D12GraphicsCommandList4> cmd;
        if (FAILED(base_cmd->QueryInterface(IID_PPV_ARGS(&cmd))) || !cmd) return false;

        auto* res_scene = static_cast<ID3D12Resource*>(resources[0]);
        auto* res_ao_geom = static_cast<ID3D12Resource*>(resources[1]);
        auto* res_ssr_surf = static_cast<ID3D12Resource*>(resources[2]);
        auto* res_pbr_spec = static_cast<ID3D12Resource*>(resources[3]);
        auto* res_refl_out = static_cast<ID3D12Resource*>(resources[4]);

        const uint32_t slot = ctx.ring;
        const uint32_t total_tri_attrs = self.tri_attrs_static_cap + kFrameRing * kMaxDynamicTris;

        ID3D12DescriptorHeap* heaps[1]{self.srv_uav_heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(self.root_sig.Get());
        cmd->SetComputeRootConstantBufferView(0, self.cb_resources[slot]->GetGPUVirtualAddress());

        const uint32_t base = slot * kDescriptorsPerFrame + (kPassesPerFrame - 1) * kDescriptorsPerPass;
        auto cpu_base = self.srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu_base = self.srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
        cpu_base.ptr += SIZE_T(base) * self.desc_inc;
        gpu_base.ptr += UINT64(base) * self.desc_inc;

        const auto cpu_at = [&](uint32_t idx)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_base;
            h.ptr += SIZE_T(idx) * self.desc_inc;
            return h;
        };

        // SRVs t0..t9 (t5 = gSsrSurface)
        write_tlas_srv(self.device5.Get(), self.tlas[slot]->GetGPUVirtualAddress(), cpu_at(0));
        write_buffer_srv(self.device5.Get(), self.tri_attrs_buffer.Get(), total_tri_attrs, sizeof(RtTriangleAttr), cpu_at(1));
        write_buffer_srv(self.device5.Get(), self.inst_meta_upload[slot].Get(), 4u, sizeof(RtInstanceMetaGpu), cpu_at(2));
        write_tex2d_srv(self.device5.Get(), res_scene, cpu_at(3));
        write_tex2d_srv(self.device5.Get(), res_ao_geom, cpu_at(4));
        write_tex2d_srv(self.device5.Get(), res_ssr_surf, cpu_at(5));
        write_tex2d_srv(self.device5.Get(), res_ao_geom, cpu_at(6));
        write_tex2d_srv(self.device5.Get(), res_pbr_spec, cpu_at(7));
        write_tex2d_srv(self.device5.Get(), res_scene, cpu_at(8));
        write_tex2d_srv(self.device5.Get(), res_scene, cpu_at(9));
        for (uint32_t index : {10u, 11u, 12u, 14u})
            write_buffer_uav(self.device5.Get(), self.hash_buffer.Get(), kCacheWords, 4, cpu_at(index));
        write_tex2d_uav(self.device5.Get(), res_refl_out, DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_at(13));

        D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = gpu_base;
        uav_gpu.ptr += UINT64(10u) * self.desc_inc;
        cmd->SetComputeRootDescriptorTable(1, gpu_base);
        cmd->SetComputeRootDescriptorTable(2, uav_gpu);

        const uint32_t full_gx = (self.out_w + 7u) / 8u;
        const uint32_t full_gy = (self.out_h + 7u) / 8u;
        // Finish the integration pass's cache reads before reflection hits update the same cells.
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = self.hash_buffer.Get();
        cmd->ResourceBarrier(1, &barrier);
        cmd->SetPipelineState(self.pso_reflect.Get());
        cmd->Dispatch(full_gx, full_gy, 1);

        return true;
    }

    SDL_GPUTexture* render(SDL_GPUCommandBuffer* command,
                           SDL_GPUTexture* scene_color,
                           SDL_GPUTexture* ao_geometry,
                           SDL_GPUTexture* old_ao_geometry,
                           SDL_GPUTexture* velocity,
                           SDL_GPUTexture* pbr_spec,
                           SDL_GPUTexture* ssr_surface,
                           unsigned ao_w,
                           unsigned ao_h,
                           const RtgiFrameParams& params,
                           const RtDynamicMesh* dynamic_mesh)
    {
        refl_ran_last_frame = false;
        if (!is_supported || !command || !scene_color || !ao_geometry || !ao_w || !ao_h)
            return nullptr;

        // The last course can remain resident after leaving a race. Parked
        // scenes supply both the room and the car through the dynamic mesh.
        const bool parked = params.sky_sun_side[3] > 0.5f;
        const bool use_static = !parked && static_vert_count > 0 && static_index_count >= 3 && static_blas != nullptr;
        uint32_t dyn_verts = 0;
        uint32_t dyn_indices = 0;
        uint32_t dyn_tris = 0;
        if (dynamic_mesh && !dynamic_mesh->positions.empty() && !dynamic_mesh->indices.empty() && !dynamic_mesh->tri_attrs.empty())
        {
            dyn_verts = (std::min)(uint32_t(dynamic_mesh->positions.size()), kMaxDynamicVerts);
            dyn_tris = (std::min)(uint32_t(dynamic_mesh->tri_attrs.size()), kMaxDynamicTris);
            dyn_indices = (std::min)(uint32_t(dynamic_mesh->indices.size()), dyn_tris * 3u);
            dyn_tris = dyn_indices / 3u;
            dyn_indices = dyn_tris * 3u;
        }
        const bool use_dynamic = (dyn_verts >= 3u && dyn_indices >= 3u && dyn_tris >= 1u);
        if (!use_static && !use_dynamic)
        {
            history_valid = false;
            return nullptr;
        }

        if (!ensure_targets(ao_w, ao_h)) return nullptr;

        const uint32_t slot = frame_ring_cursor % kFrameRing;
        if (use_dynamic)
        {
            std::memcpy(dyn_vb_mapped[slot], dynamic_mesh->positions.data(), size_t(dyn_verts) * sizeof(std::array<float, 3>));
            std::memcpy(dyn_ib_mapped[slot], dynamic_mesh->indices.data(), size_t(dyn_indices) * sizeof(uint32_t));
            std::memcpy(tri_attrs_dyn_mapped[slot], dynamic_mesh->tri_attrs.data(), size_t(dyn_tris) * sizeof(RtTriangleAttr));

            D3D12_RAYTRACING_GEOMETRY_DESC geom{};
            geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geom.Triangles.VertexBuffer.StartAddress = dyn_vb_upload[slot]->GetGPUVirtualAddress();
            geom.Triangles.VertexBuffer.StrideInBytes = sizeof(std::array<float, 3>);
            geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geom.Triangles.VertexCount = dyn_verts;
            geom.Triangles.IndexBuffer = dyn_ib_upload[slot]->GetGPUVirtualAddress();
            geom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geom.Triangles.IndexCount = dyn_indices;

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            inputs.NumDescs = 1;
            inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            inputs.pGeometryDescs = &geom;

            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
            device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
            if (!dyn_blas[slot] || info.ResultDataMaxSizeInBytes > dyn_blas_size[slot])
            {
                SDL_WaitForGPUIdle(gpu);
                dyn_blas_size[slot] = (std::max<uint64_t>)(info.ResultDataMaxSizeInBytes * 2ull, 256ull * 1024ull);
                dyn_blas[slot] = create_buffer(device5.Get(), dyn_blas_size[slot], D3D12_HEAP_TYPE_DEFAULT,
                                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
            }
            if (!dyn_blas_scratch[slot] || info.ScratchDataSizeInBytes > dyn_scratch_size[slot])
            {
                SDL_WaitForGPUIdle(gpu);
                dyn_scratch_size[slot] = (std::max<uint64_t>)(info.ScratchDataSizeInBytes * 2ull, 256ull * 1024ull);
                dyn_blas_scratch[slot] = create_buffer(device5.Get(), dyn_scratch_size[slot], D3D12_HEAP_TYPE_DEFAULT,
                                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (!dyn_blas[slot] || !dyn_blas_scratch[slot]) return nullptr;
        }

        // Fill per-frame constant buffer.
        auto& cb = *cb_mapped[slot];
        cb.projection = params.projection;
        cb.view_sign = params.view_sign;
        cb.inv_view_row0 = params.inv_view_row0;
        cb.inv_view_row1 = params.inv_view_row1;
        cb.inv_view_row2 = params.inv_view_row2;
        cb.view_proj_row0 = params.view_proj_row0;
        cb.view_proj_row1 = params.view_proj_row1;
        cb.view_proj_row2 = params.view_proj_row2;
        cb.view_proj_row3 = params.view_proj_row3;
        cb.cam_right = params.cam_right;
        cb.cam_up = params.cam_up;
        cb.cam_forward = params.cam_forward;
        cb.old_cam_right = params.old_cam_right;
        cb.old_cam_up = params.old_cam_up;
        cb.old_cam_forward = params.old_cam_forward;
        cb.sizes = {float(out_w), float(out_h), 0.f, 0.f};
        cb.inv_sizes = {1.0f / float(out_w), 1.0f / float(out_h), 0.f, 0.f};
        cb.mirror_rect = params.mirror_rect;
        cb.sun_dir_strength = params.sun_dir_strength;
        cb.sun_color_shadow = params.sun_color_shadow;
        cb.sky_zenith = params.sky_zenith;
        cb.sky_horizon = params.sky_horizon;
        cb.sky_sun_side = params.sky_sun_side;
        cb.sky_ground = params.sky_ground;
        const bool history_ok = params.history_valid && history_valid && !params.reset_radiance_cache &&
            !hash_needs_clear && old_ao_geometry && velocity;
        history_valid = false;
        cb.frame_flags = {
            params.frame_index,
            history_ok ? 1u : 0u,
            params.pbr_spec_valid && pbr_spec ? 1u : 0u,
            (params.local_light_count & 255u) | ((params.headlight_count & 255u) << 8u)};
        cb.local_lights = params.local_lights;
        cb.headlights = params.headlights;

        CallbackCtx ctx{};
        ctx.self = this;
        ctx.ring = slot;
        ctx.dyn_verts = dyn_verts;
        ctx.dyn_indices = dyn_indices;
        ctx.dyn_tris = dyn_tris;
        ctx.use_static = use_static;
        ctx.use_dynamic = use_dynamic;
        ctx.clear_hash = hash_needs_clear || params.reset_radiance_cache;
        cb.previous_clip_x = previous_x;
        cb.previous_clip_y = previous_y;
        cb.previous_clip_w = previous_w;

        SDL_GPUTexture* textures[6]{
            scene_color,
            ao_geometry,
            old_ao_geometry ? old_ao_geometry : ao_geometry,
            velocity ? velocity : ao_geometry,
            pbr_spec ? pbr_spec : ao_geometry,
            sdl_output};

        if (!run_compute(command, textures, 6, &Impl::dispatch_callback, &ctx))
        {
            return nullptr;
        }

        if (ssr_surface && sdl_refl_output && pso_reflect)
        {
            SDL_GPUTexture* refl_textures[5]{
                scene_color,
                ao_geometry,
                ssr_surface,
                pbr_spec ? pbr_spec : ao_geometry,
                sdl_refl_output};
            if (run_compute(command, refl_textures, 5, &Impl::dispatch_reflect_callback, &ctx))
            {
                refl_ran_last_frame = true;
            }
        }

        previous_x = params.view_proj_row0;
        previous_y = params.view_proj_row1;
        previous_w = params.view_proj_row3;
        hash_needs_clear = false;
        history_valid = true;
        history_slot ^= 1u;
        ++frame_ring_cursor;
        return sdl_output;
    }

    SDL_GPUTexture* reflection_output() const
    {
        return (is_supported && refl_ran_last_frame) ? sdl_refl_output : nullptr;
    }
#else
    explicit Impl(SDL_GPUDevice* d) : gpu(d)
    {
        status = "Aether GI unavailable on non-Windows backend";
    }

    void set_static_course(const RtStaticCourseMesh*) {}

    SDL_GPUTexture* render(SDL_GPUCommandBuffer*, SDL_GPUTexture*, SDL_GPUTexture*, SDL_GPUTexture*,
                           SDL_GPUTexture*, SDL_GPUTexture*, SDL_GPUTexture*, unsigned, unsigned,
                           const RtgiFrameParams&, const RtDynamicMesh*)
    {
        return nullptr;
    }

    SDL_GPUTexture* reflection_output() const { return nullptr; }
#endif
};

RtgiSystem::RtgiSystem(SDL_GPUDevice* device) : impl(std::make_unique<Impl>(device)) {}
RtgiSystem::~RtgiSystem() = default;

bool RtgiSystem::supported() const { return impl && impl->is_supported; }
const char* RtgiSystem::status_message() const { return impl ? impl->status.c_str() : "Aether GI uninitialized"; }
unsigned RtgiSystem::width() const
{
#ifdef _WIN32
    return impl ? impl->out_w : 0u;
#else
    return 0u;
#endif
}
unsigned RtgiSystem::height() const
{
#ifdef _WIN32
    return impl ? impl->out_h : 0u;
#else
    return 0u;
#endif
}

void RtgiSystem::set_static_course(const RtStaticCourseMesh* mesh)
{
    if (impl) impl->set_static_course(mesh);
}

SDL_GPUTexture* RtgiSystem::render(SDL_GPUCommandBuffer* command,
                                   SDL_GPUTexture* scene_color,
                                   SDL_GPUTexture* ao_geometry,
                                   SDL_GPUTexture* old_ao_geometry,
                                   SDL_GPUTexture* velocity,
                                   SDL_GPUTexture* pbr_spec,
                                   SDL_GPUTexture* ssr_surface,
                                   unsigned ao_w,
                                   unsigned ao_h,
                                   const RtgiFrameParams& params,
                                   const RtDynamicMesh* dynamic_mesh)
{
    if (!impl) return nullptr;
    return impl->render(command, scene_color, ao_geometry, old_ao_geometry, velocity, pbr_spec, ssr_surface,
                        ao_w, ao_h, params, dynamic_mesh);
}

SDL_GPUTexture* RtgiSystem::reflection_output() const
{
    return impl ? impl->reflection_output() : nullptr;
}

} // namespace sgt::host
