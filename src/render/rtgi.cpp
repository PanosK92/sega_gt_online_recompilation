#include "render/rtgi.h"
#include "app/package_paths.h"
#include "render/xbox_shaders.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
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

// The hit shader normalizes only the faces a ray hits. Keep tiny valid
// faces above its fallback threshold, including interpolated replay meshes.
bool RtDynamicMesh::triangle_normal(const Position& p0, const Position& p1, const Position& p2, RtTriangleAttr& attr)
{
    const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
    const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
    attr.nx = e1y * e2z - e1z * e2y;
    attr.ny = e1z * e2x - e1x * e2z;
    attr.nz = e1x * e2y - e1y * e2x;
    const float length2 = attr.nx * attr.nx + attr.ny * attr.ny + attr.nz * attr.nz;
    if (!(length2 > 1e-12f)) return false;
    return true;
}

// Also used in place when a direct frame needs exact compaction. Output
// indices can only move toward the front, so unread source faces are safe.
static size_t transform_range(const RtMeshRange& range, const RtDynamicMesh::Position* vertices,
                              const uint32_t* input, RtDynamicMesh::Position* output,
                              uint32_t* indices, RtTriangleAttr* attrs)
{
    const auto& w = range.world;
    for (uint32_t i = 0; i < range.vertex_count; ++i)
    {
        const float x = vertices[i][0], y = vertices[i][1], z = vertices[i][2];
        output[i] = {
            x * w[0] + y * w[4] + z * w[8] + w[12],
            x * w[1] + y * w[5] + z * w[9] + w[13],
            x * w[2] + y * w[6] + z * w[10] + w[14]};
    }
    size_t written = 0;
    for (uint32_t t = 0; t < range.triangle_count; ++t)
    {
        const uint32_t i = input[t * 3], j = input[t * 3 + 1], k = input[t * 3 + 2];
        if (i >= range.vertex_count || j >= range.vertex_count || k >= range.vertex_count) continue;
        RtTriangleAttr attr;
        if (!RtDynamicMesh::triangle_normal(output[i], output[j], output[k], attr)) continue;
        attr.packed_albedo = range.albedo;
        attr.packed_material = range.packed_material;
        indices[written * 3] = range.first_vertex + i;
        indices[written * 3 + 1] = range.first_vertex + j;
        indices[written * 3 + 2] = range.first_vertex + k;
        attrs[written++] = attr;
    }
    return written;
}

void RtDynamicMesh::finish_on_cpu()
{
    if (ranges.empty()) return;
    tri_attrs.resize(triangles());
    compacted.clear();
    size_t written = 0;
    for (const auto& range : ranges)
    {
        auto* verts = positions.data() + range.first_vertex;
        const auto count = transform_range(range, verts, indices.data() + range.first_triangle * 3, verts,
                                           indices.data() + written * 3, tri_attrs.data() + written);
        compacted.push_back({uint32_t(written), uint32_t(count)});
        written += count;
    }
    indices.resize(written * 3);
    tri_attrs.resize(written);
    ranges.clear();
}

void RtDynamicMesh::append(const std::vector<Position>& vertices, const std::vector<uint32_t>& local_indices,
                           const float* world, uint32_t albedo, uint32_t packed_material, bool gpu_transform)
{
    const size_t count = local_indices.size() / 3;
    if (!count || vertices.empty() || vertices.size() > max_vertices - positions.size()) return;
    // The GPU leaves holes for degenerate faces. Compact before they can
    // displace a draw that fit in the original frame's triangle budget.
    if (count > max_triangles - triangles() || ranges.size() == max_ranges || !gpu_transform)
        finish_on_cpu();
    if (count > max_triangles - triangles()) return;
    RtMeshRange range{uint32_t(positions.size()), uint32_t(vertices.size()), uint32_t(triangles()), uint32_t(count),
                      {}, albedo, packed_material};
    std::memcpy(range.world.data(), world, sizeof(range.world));
    if (gpu_transform && (positions.empty() || !ranges.empty()))
    {
        positions.insert(positions.end(), vertices.begin(), vertices.end());
        indices.insert(indices.end(), local_indices.begin(), local_indices.begin() + count * 3);
        ranges.push_back(range);
        return;
    }

    positions.resize(range.first_vertex + range.vertex_count);
    indices.resize((range.first_triangle + count) * 3);
    tri_attrs.resize(range.first_triangle + count);
    const auto written = transform_range(range, vertices.data(), local_indices.data(),
                                         positions.data() + range.first_vertex, indices.data() + range.first_triangle * 3,
                                         tri_attrs.data() + range.first_triangle);
    indices.resize((range.first_triangle + written) * 3);
    tri_attrs.resize(range.first_triangle + written);
}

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
constexpr uint32_t kMaxDynamicVerts = RtDynamicMesh::max_vertices;
constexpr uint32_t kMaxDynamicTris = RtDynamicMesh::max_triangles;
constexpr uint32_t kMaxDynamicIndices = kMaxDynamicTris * 3u;
// The low 24 bits of the DXR instance ID hold the first triangle attribute.
constexpr uint32_t kStaticAttrOffset = kFrameRing * kMaxDynamicTris;
static_assert(kStaticAttrOffset < (1u << 24));
constexpr uint32_t kSceneDescriptors = 11u; // t0..1, t3..7, u0..2, u4
constexpr uint32_t kDescriptorsPerPass = 4u; // t8, t9, u3, u8
constexpr uint32_t kPassesPerFrame = 13u; // 2 placement, trace, 4 filter, integrate, temporal, 3 denoise, reflections
constexpr uint32_t kDescriptorsPerFrame = 2u * kSceneDescriptors + kDescriptorsPerPass * kPassesPerFrame;
constexpr uint32_t kTotalHeapDescriptors = kDescriptorsPerFrame * kFrameRing;

constexpr uint32_t adaptive_grid_words(uint32_t uniform_count)
{
    // Allocator, four 8x8 slots per tile for each of two frames, then the quota and both grid dimensions.
    return 1u + 2u * (4u * uniform_count) + 3u;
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
    std::array<float, 2> sizes;
    uint32_t radiance_cache_reset_frame;
    uint32_t ray_reconstruction;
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
    std::array<float, 4> previous_clip_x, previous_clip_y, previous_clip_w, previous_projection;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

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

D3D12_RAYTRACING_GEOMETRY_DESC triangle_geometry(ID3D12Resource* vb, uint32_t vertices,
                                                ID3D12Resource* ib, uint32_t indices)
{
    D3D12_RAYTRACING_GEOMETRY_DESC geom{};
    geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geom.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress();
    geom.Triangles.VertexBuffer.StrideInBytes = sizeof(std::array<float, 3>);
    geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geom.Triangles.VertexCount = vertices;
    geom.Triangles.IndexBuffer = ib->GetGPUVirtualAddress();
    geom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    geom.Triangles.IndexCount = indices;
    return geom;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas_inputs(
    const D3D12_RAYTRACING_GEOMETRY_DESC& geom, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags)
{
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = flags;
    inputs.NumDescs = 1;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = &geom;
    return inputs;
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
    ComPtr<ID3D12PipelineState> pso_reflect, pso_mesh;
    ComPtr<ID3D12Resource> world_vertices, world_indices;
    ComPtr<ID3D12DescriptorHeap> srv_uav_heap;
    uint32_t desc_inc = 0;

    // Constant buffers (ring-buffered across kFrameRing).
    std::array<ComPtr<ID3D12Resource>, kFrameRing> cb_resources;
    std::array<RtgiConstantsGpu*, kFrameRing> cb_mapped{};

    // World-space Spatial Hash Radiance Cache (Spartan).
    ComPtr<ID3D12Resource> hash_buffer;
    ComPtr<ID3D12Resource> hash_clear_upload;
    bool cache_reset_pending = true;
    uint32_t cache_reset_frame = 0;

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

    // Fixed dynamic slices followed by the variable-size course, so every base fits in InstanceID.
    ComPtr<ID3D12Resource> tri_attrs_buffer;
    ComPtr<ID3D12Resource> tri_attrs_static_upload;
    uint32_t tri_attrs_static_cap = 0;
    bool tri_attrs_static_dirty = false;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tri_attrs_dyn_upload;
    std::array<void*, kFrameRing> tri_attrs_dyn_mapped{};

    // Dynamic mesh per-frame ring buffers + dynamic BLAS + TLAS.
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_vb_upload;
    std::array<void*, kFrameRing> dyn_vb_mapped{};
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_ib_upload;
    std::array<void*, kFrameRing> dyn_ib_mapped{};
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_blas;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> dyn_blas_scratch;

    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas_scratch;
    std::array<ComPtr<ID3D12Resource>, kFrameRing> tlas_instances_upload;
    std::array<D3D12_RAYTRACING_INSTANCE_DESC*, kFrameRing> tlas_instances_mapped{};

    unsigned out_w = 0;
    unsigned out_h = 0;
    uint32_t grid_w = 0, grid_h = 0, adaptive_capacity = 0;
    std::array<ComPtr<ID3D12Resource>, 2> probes, radiance, coverage, history;
    ComPtr<ID3D12Resource> adaptive_grid, filtered, irradiance, raw;
    std::array<float, 4> previous_x{}, previous_y{}, previous_w{}, previous_projection{};
    std::array<float, 3> previous_eye{};
    SDL_GPUTexture* sdl_output = nullptr;
    SDL_GPUTexture* sdl_refl_output = nullptr;
    bool refl_ran_last_frame = false;

    uint32_t frame_ring_cursor = 0;
    // The GPU writes each slot's last value here once it has finished reading the slot.
    ComPtr<ID3D12Resource> slot_markers;
    const volatile uint32_t* slot_finished = nullptr;
    std::array<uint32_t, kFrameRing> slot_pending{};
    uint32_t slot_value = 0;
    bool resources_in_flight = false;
    bool reported_mesh_transform = false;
    uint32_t history_slot = 0;
    bool history_valid = false;
    bool ray_reconstruction = false;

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
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 opts3{};
        if (FAILED(device5->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &opts3, sizeof(opts3))) ||
            !(opts3.WriteBufferImmediateSupportFlags & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT))
        {
            status = "Aether GI unavailable: GPU/driver lacks immediate buffer writes";
            return;
        }
        if (!create_pipelines_and_persistent_resources())
        {
            return;
        }
        is_supported = true;
        status = "Aether GI + RT Reflections ready (DXR 1.1 multi-bounce screen probes)";
    }

    // Native D3D12 resources are shared across buffered frames and aren't tracked by SDL.
    // One drain covers every replacement until the next compute command is recorded.
    bool wait_for_resources()
    {
        if (!resources_in_flight) return true;
        if (!SDL_WaitForGPUIdle(gpu))
        {
            is_supported = false;
            status = "Aether GI unavailable: failed to wait for buffered frames";
            return false;
        }
        if (frame_ring_cursor) hash_clear_upload.Reset();
        resources_in_flight = false;
        return true;
    }

    ~Impl()
    {
        if (gpu)
        {
            wait_for_resources();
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
        // Bind the scene once for all diffuse passes. Reflections use their own
        // scene table because t5 holds the specular surface instead of the old depth.
        const D3D12_DESCRIPTOR_RANGE scene_ranges[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 3, 0, 2},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 7},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, 10}};
        const D3D12_DESCRIPTOR_RANGE pass_ranges[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 8, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0, 2},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 8, 0, 3}};

        D3D12_ROOT_PARAMETER params[10]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].Descriptor.RegisterSpace = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {UINT(std::size(scene_ranges)), scene_ranges};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {UINT(std::size(pass_ranges)), pass_ranges};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[3].Constants = {1, 0, 4}; // b1: grid dimensions, adaptive capacity and pass phase

        // Direct root descriptors for mesh preparation (t10..12, u5..7).
        for (unsigned i = 0; i < 3; ++i)
        {
            params[4 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[4 + i].Descriptor.ShaderRegister = 10 + i;
            params[7 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[7 + i].Descriptor.ShaderRegister = 5 + i;
        }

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
        rs_desc.NumParameters = UINT(std::size(params));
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

        // Zero the hash table once. Later scene changes expire entries by frame number.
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

        slot_markers = create_buffer(device5.Get(), kFrameRing * sizeof(uint32_t), D3D12_HEAP_TYPE_READBACK,
                                     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        void* markers = nullptr;
        if (!slot_markers || FAILED(slot_markers->Map(0, nullptr, &markers)) || !markers)
        {
            status = "Aether GI unavailable: failed to allocate frame slot markers";
            return false;
        }
        std::memset(markers, 0, kFrameRing * sizeof(uint32_t));
        slot_finished = static_cast<const volatile uint32_t*>(markers);

        // Pre-allocate TLAS size for 2 instances (instance 0 = static track, instance 1 = dynamic cars/showroom).
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_in{};
        tlas_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlas_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        tlas_in.NumDescs = 2;
        tlas_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_info{};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_in, &tlas_info);

        // Building a BLAS fetches indexed vertices repeatedly. Stream them
        // into mapped VRAM on ReBAR devices, keeping ordinary uploads as fallback.
        const bool gpu_upload = SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(gpu), "sgt.d3d12.gpu_upload_heap", false) &&
            !SDL_getenv("SGT_FORCE_NO_GPU_UPLOAD_HEAP");
        const auto geometry_buffer = [&](uint64_t bytes, void*& mapped)
        {
            const D3D12_RANGE no_reads{0, 0};
            for (const auto heap : {D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_HEAP_TYPE_UPLOAD})
            {
                if (!gpu_upload && heap == D3D12_HEAP_TYPE_GPU_UPLOAD) continue;
                auto buffer = create_buffer(device5.Get(), bytes, heap, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
                if (buffer && SUCCEEDED(buffer->Map(0, &no_reads, &mapped))) return buffer;
            }
            return ComPtr<ID3D12Resource>{};
        };
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO dyn_info{};
        for (uint32_t i = 0; i < kFrameRing; ++i)
        {
            cb_resources[i] = create_buffer(device5.Get(), sizeof(RtgiConstantsGpu), D3D12_HEAP_TYPE_UPLOAD,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            dyn_vb_upload[i] = geometry_buffer(uint64_t(kMaxDynamicVerts) * sizeof(std::array<float, 3>), dyn_vb_mapped[i]);
            dyn_ib_upload[i] = geometry_buffer(uint64_t(kMaxDynamicIndices) * sizeof(uint32_t), dyn_ib_mapped[i]);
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

            if (!cb_resources[i] || !dyn_vb_upload[i] || !dyn_ib_upload[i] || !tri_attrs_dyn_upload[i] ||
                !tlas[i] || !tlas_scratch[i] || !tlas_instances_upload[i])
            {
                status = "Aether GI unavailable: failed to allocate ring-buffered DXR resources";
                return false;
            }

            // DXR prebuild sizes cover smaller vertex and index counts with the same
            // geometry layout and flags. Query once, then keep each slot's storage.
            if (i == 0)
            {
                const auto geom = triangle_geometry(dyn_vb_upload[i].Get(), kMaxDynamicVerts,
                                                    dyn_ib_upload[i].Get(), kMaxDynamicIndices);
                const auto inputs = blas_inputs(geom, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD);
                device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &dyn_info);
                if (!dyn_info.ResultDataMaxSizeInBytes)
                {
                    status = "Aether GI unavailable: failed to size dynamic BLAS";
                    return false;
                }
            }
            dyn_blas[i] = create_buffer(device5.Get(), dyn_info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
            dyn_blas_scratch[i] = create_buffer(device5.Get(), dyn_info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!dyn_blas[i] || !dyn_blas_scratch[i])
            {
                status = "Aether GI unavailable: failed to allocate dynamic BLAS";
                return false;
            }

            void* p = nullptr;
            cb_resources[i]->Map(0, nullptr, &p);
            cb_mapped[i] = static_cast<RtgiConstantsGpu*>(p);
            tri_attrs_dyn_upload[i]->Map(0, nullptr, &p);
            tri_attrs_dyn_mapped[i] = p;
            tlas_instances_upload[i]->Map(0, nullptr, &p);
            tlas_instances_mapped[i] = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(p);
        }

        // Optional scratch space for the direct race path. The command queue
        // consumes both buffers in the BLAS build before the next dispatch.
        if (load_pso("rtgi_mesh", pso_mesh))
        {
            const auto scratch = [&](uint64_t size)
            {
                return create_buffer(device5.Get(), size, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            };
            world_vertices = scratch(uint64_t(kMaxDynamicVerts) * sizeof(RtDynamicMesh::Position));
            world_indices = scratch(uint64_t(kMaxDynamicIndices) * sizeof(uint32_t));
            if (!world_vertices || !world_indices)
            {
                world_vertices.Reset();
                world_indices.Reset();
                pso_mesh.Reset();
            }
        }

        // Initial combined triangle-attributes buffer (0 static tris + kFrameRing * kMaxDynamicTris dynamic slices).
        return ensure_tri_attrs_buffer(0u);
    }

    bool ensure_tri_attrs_buffer(uint32_t required_static_tris)
    {
        if (tri_attrs_buffer && required_static_tris <= tri_attrs_static_cap)
        {
            return true;
        }
        if (tri_attrs_buffer && !wait_for_resources()) return false;
        tri_attrs_static_cap = (std::max)(required_static_tris, 65536u);
        const uint64_t total_tris = uint64_t(tri_attrs_static_cap) + kStaticAttrOffset;
        tri_attrs_buffer = create_buffer(device5.Get(), total_tris * sizeof(RtTriangleAttr),
                                         D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!tri_attrs_buffer)
        {
            is_supported = false;
            status = "Aether GI unavailable: failed to allocate triangle attributes";
            return false;
        }
        return true;
    }

    void set_static_course(const RtStaticCourseMesh* mesh)
    {
        if (!is_supported) return;
        if (!mesh || mesh->positions.empty() || mesh->indices.empty() || mesh->tri_attrs.empty())
        {
            if (static_revision != 0)
            {
                if (!wait_for_resources()) return;
                static_revision = 0;
                static_vert_count = 0;
                static_index_count = 0;
                static_tri_count = 0;
                static_blas_dirty = false;
                tri_attrs_static_dirty = false;
                static_vb_upload.Reset();
                static_ib_upload.Reset();
                tri_attrs_static_upload.Reset();
                static_vb.Reset();
                static_ib.Reset();
                static_blas.Reset();
                static_blas_scratch.Reset();
                cache_reset_pending = true;
            }
            return;
        }
        if (mesh->revision == static_revision) return;

        if (static_revision != 0 && !wait_for_resources()) return;
        if (!ensure_tri_attrs_buffer(uint32_t(mesh->tri_attrs.size()))) return;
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

        if (!static_vb_upload || !static_ib_upload || !tri_attrs_static_upload || !static_vb || !static_ib)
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

        const auto geom = triangle_geometry(static_vb.Get(), static_vert_count, static_ib.Get(), static_index_count);
        const auto inputs = blas_inputs(geom, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE);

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
        cache_reset_pending = true;
    }

    bool ensure_targets(unsigned w, unsigned h)
    {
        if (sdl_output && sdl_refl_output && out_w == w && out_h == h) return true;
        if ((sdl_output || sdl_refl_output) && !wait_for_resources()) return false;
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

        const auto texture = [&](ComPtr<ID3D12Resource>& target, unsigned width, unsigned height,
                                 DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = width;
            desc.Height = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            target.Reset();
            return SUCCEEDED(device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&target)));
        };
        const auto atlas = [&](ComPtr<ID3D12Resource>& target, DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT)
        {
            return texture(target, grid_w * 8u, atlas_h * 8u, format);
        };
        if (!atlas(radiance[0]) || !atlas(radiance[1]) || !atlas(filtered) || !atlas(irradiance) ||
            !atlas(coverage[0], DXGI_FORMAT_R16G16B16A16_FLOAT) || !atlas(coverage[1], DXGI_FORMAT_R16G16B16A16_FLOAT) ||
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
        uint32_t mesh_ranges = 0;
        bool use_static = false;
        bool use_dynamic = false;
    };

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(uint32_t index) const
    {
        auto handle = srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * desc_inc;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(uint32_t index) const
    {
        auto handle = srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64(index) * desc_inc;
        return handle;
    }

    void bind_scene(ID3D12GraphicsCommandList4* cmd, uint32_t slot, uint32_t base,
                    ID3D12Resource* scene, ID3D12Resource* geometry, ID3D12Resource* previous,
                    ID3D12Resource* velocity, ID3D12Resource* specular)
    {
        const uint32_t tiles = grid_w * grid_h;
        const uint32_t count = tiles + adaptive_capacity;
        auto* dev = device5.Get();
        write_tlas_srv(dev, tlas[slot]->GetGPUVirtualAddress(), cpu_at(base));
        write_buffer_srv(dev, tri_attrs_buffer.Get(), kStaticAttrOffset + tri_attrs_static_cap, sizeof(RtTriangleAttr), cpu_at(base + 1));
        write_tex2d_srv(dev, scene, cpu_at(base + 2));
        write_tex2d_srv(dev, geometry, cpu_at(base + 3));
        write_tex2d_srv(dev, previous, cpu_at(base + 4));
        write_tex2d_srv(dev, velocity, cpu_at(base + 5));
        write_tex2d_srv(dev, specular, cpu_at(base + 6));
        write_buffer_uav(dev, probes[history_slot].Get(), count, kProbeBytes, cpu_at(base + 7));
        write_buffer_uav(dev, hash_buffer.Get(), kCacheWords, 4, cpu_at(base + 8));
        write_buffer_uav(dev, adaptive_grid.Get(), adaptive_grid_words(tiles), sizeof(uint32_t), cpu_at(base + 9));
        write_buffer_uav(dev, probes[history_slot ^ 1u].Get(), count, kProbeBytes, cpu_at(base + 10));

        ID3D12DescriptorHeap* heaps[]{srv_uav_heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(root_sig.Get());
        cmd->SetComputeRootConstantBufferView(0, cb_resources[slot]->GetGPUVirtualAddress());
        cmd->SetComputeRootDescriptorTable(1, gpu_at(base));
    }

    void bind_pass(ID3D12GraphicsCommandList4* cmd, uint32_t base,
                   ID3D12Resource* input, ID3D12Resource* input2, ID3D12Resource* output,
                   ID3D12Resource* coverage_out = nullptr)
    {
        write_tex2d_srv(device5.Get(), input, cpu_at(base));
        write_tex2d_srv(device5.Get(), input2, cpu_at(base + 1));
        write_tex2d_uav(device5.Get(), output, DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_at(base + 2));
        write_tex2d_uav(device5.Get(), coverage_out, DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_at(base + 3));
        cmd->SetComputeRootDescriptorTable(2, gpu_at(base));
    }

    // Presentation alone does not bound how many slots the GPU still reads.
    // SDL skips it while the window is hidden, for example.
    bool next_slot_busy() const
    {
        const uint32_t slot = frame_ring_cursor % kFrameRing;
        return is_supported && slot_finished[slot] != slot_pending[slot];
    }

    void mark_slot(ID3D12GraphicsCommandList4* cmd, uint32_t slot)
    {
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker{slot_markers->GetGPUVirtualAddress() + slot * sizeof(uint32_t), ++slot_value};
        const auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        cmd->WriteBufferImmediate(1, &marker, &mode);
        slot_pending[slot] = slot_value;
    }

    void transform_meshes(ID3D12GraphicsCommandList4* cmd, uint32_t slot, uint32_t ranges)
    {
        ID3D12Resource* outputs[] = {world_vertices.Get(), world_indices.Get(), tri_attrs_buffer.Get()};
        D3D12_RESOURCE_BARRIER barriers[3]{};
        for (unsigned i = 0; i < 3; ++i)
        {
            auto& b = barriers[i];
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = outputs[i];
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        cmd->ResourceBarrier(3, barriers);
        cmd->SetComputeRootSignature(root_sig.Get());
        cmd->SetPipelineState(pso_mesh.Get());
        cmd->SetComputeRootShaderResourceView(4, dyn_vb_upload[slot]->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(5, dyn_ib_upload[slot]->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(6, tri_attrs_dyn_upload[slot]->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(7, world_vertices->GetGPUVirtualAddress());
        cmd->SetComputeRootUnorderedAccessView(8, world_indices->GetGPUVirtualAddress());
        const auto offset = uint64_t(slot) * kMaxDynamicTris * sizeof(RtTriangleAttr);
        cmd->SetComputeRootUnorderedAccessView(9, tri_attrs_buffer->GetGPUVirtualAddress() + offset);
        cmd->Dispatch(ranges, 1, 1);
        for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(3, barriers);
    }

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
        const uint32_t dyn_attr_offset = slot * kMaxDynamicTris;

        // 1. Initialize the cache before the first trace.
        if (self.frame_ring_cursor == 0 && self.hash_clear_upload)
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

            const auto geom = triangle_geometry(self.static_vb.Get(), self.static_vert_count,
                                                self.static_ib.Get(), self.static_index_count);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.DestAccelerationStructureData = self.static_blas->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = self.static_blas_scratch->GetGPUVirtualAddress();
            build.Inputs = blas_inputs(geom, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE);
            cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = self.static_blas.Get();
            cmd->ResourceBarrier(1, &uav);
            self.static_blas_dirty = false;
        }

        // 3. Copy static and/or dynamic triangle attributes into combined GPU buffer.
        const bool upload_attrs = ctx.use_dynamic && !ctx.mesh_ranges;
        if (self.tri_attrs_static_dirty || upload_attrs)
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
                cmd->CopyBufferRegion(self.tri_attrs_buffer.Get(), uint64_t(kStaticAttrOffset) * sizeof(RtTriangleAttr),
                                      self.tri_attrs_static_upload.Get(), 0,
                                      uint64_t(self.static_tri_count) * sizeof(RtTriangleAttr));
                self.tri_attrs_static_dirty = false;
            }
            if (upload_attrs)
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
            if (ctx.mesh_ranges) self.transform_meshes(cmd.Get(), slot, ctx.mesh_ranges);
            auto* vb = ctx.mesh_ranges ? self.world_vertices.Get() : self.dyn_vb_upload[slot].Get();
            auto* ib = ctx.mesh_ranges ? self.world_indices.Get() : self.dyn_ib_upload[slot].Get();
            const auto geom = triangle_geometry(vb, ctx.dyn_verts, ib, ctx.dyn_indices);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.DestAccelerationStructureData = self.dyn_blas[slot]->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = self.dyn_blas_scratch[slot]->GetGPUVirtualAddress();
            build.Inputs = blas_inputs(geom, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD);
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
            desc.InstanceID = attr_offset;
            desc.InstanceMask = 0xFFu;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            desc.AccelerationStructure = blas_va;
            ++inst_count;
        };
        if (ctx.use_static && self.static_blas)
            add_instance(self.static_blas->GetGPUVirtualAddress(), kStaticAttrOffset);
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

        const uint32_t scene_base = slot * kDescriptorsPerFrame;
        self.bind_scene(cmd.Get(), slot, scene_base, res_scene, res_ao_geom, res_old_geom, res_velocity, res_pbr_spec);
        const uint32_t curr = self.history_slot;
        const uint32_t prev = curr ^ 1u;
        const uint32_t uniform_count = self.grid_w * self.grid_h;
        const uint32_t count_probes = uniform_count + self.adaptive_capacity;
        const uint32_t atlas_rows = (count_probes + self.grid_w - 1u) / self.grid_w;

        uint32_t pass_index = 0;
        const auto dispatch = [&](ID3D12PipelineState* pipeline, uint32_t phase, uint32_t gx, uint32_t gy,
                                  ID3D12Resource* input, ID3D12Resource* input2, ID3D12Resource* output,
                                  ID3D12Resource* coverage_out = nullptr)
        {
            const uint32_t base = scene_base + kSceneDescriptors + pass_index++ * kDescriptorsPerPass;
            self.bind_pass(cmd.Get(), base, input ? input : res_scene, input2 ? input2 : res_scene, output, coverage_out);
            const uint32_t constants[] = {self.grid_w, self.grid_h, self.adaptive_capacity, phase};
            cmd->SetComputeRoot32BitConstants(3, 4, constants, 0);
            cmd->SetPipelineState(pipeline);

            // SDL owns the final output transition. Internal atlases and histories
            // stay readable between dispatches. Probe buffers stay in UAV state.
            D3D12_RESOURCE_BARRIER transitions[2]{};
            const UINT transition_count = coverage_out ? 2u : (output != res_full_out ? 1u : 0u);
            for (UINT i = 0; i < transition_count; ++i)
            {
                auto& b = transitions[i];
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = i == 0 ? output : coverage_out;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (transition_count) cmd->ResourceBarrier(transition_count, transitions);
            cmd->Dispatch(gx, gy, 1);
            if (transition_count)
            {
                for (UINT i = 0; i < transition_count; ++i)
                    std::swap(transitions[i].Transition.StateBefore, transitions[i].Transition.StateAfter);
                cmd->ResourceBarrier(transition_count, transitions);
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
        auto* current_coverage = self.coverage[curr].Get();
        dispatch(self.pso_trace.Get(), 0, self.grid_w, atlas_rows,
                 self.coverage[prev].Get(), self.radiance[prev].Get(), current, current_coverage);
        // Preserve sharp radiance and sky/emitter coverage together for next frame's reprojection.
        ID3D12Resource* chain[] = {current, filtered, irradiance, filtered, irradiance};
        for (uint32_t phase = 0; phase < 4; ++phase)
            dispatch(self.pso_filter.Get(), phase, self.grid_w, atlas_rows, chain[phase], current_coverage, chain[phase + 1]);

        const uint32_t gx = (self.out_w + 7u) / 8u;
        const uint32_t gy = (self.out_h + 7u) / 8u;
        auto* raw = self.raw.Get();
        auto* accumulated = self.history[curr].Get();
        auto* old = self.history[prev].Get();
        if (self.ray_reconstruction)
            dispatch(self.pso_integrate.Get(), 0, gx, gy, irradiance, nullptr, res_full_out);
        else
        {
            dispatch(self.pso_integrate.Get(), 0, gx, gy, irradiance, nullptr, raw);
            dispatch(self.pso_temporal.Get(), 0, gx, gy, raw, old, accumulated);
            dispatch(self.pso_denoise.Get(), 1, gx, gy, accumulated, raw, old);
            dispatch(self.pso_denoise.Get(), 2, gx, gy, old, accumulated, raw);
            dispatch(self.pso_denoise.Get(), 4, gx, gy, raw, accumulated, res_full_out);
        }
        self.mark_slot(cmd.Get(), slot);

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
        const uint32_t base = (slot + 1) * kDescriptorsPerFrame - kSceneDescriptors - kDescriptorsPerPass;
        self.bind_scene(cmd.Get(), slot, base, res_scene, res_ao_geom, res_ssr_surf, res_ao_geom, res_pbr_spec);
        self.bind_pass(cmd.Get(), base + kSceneDescriptors, res_scene, res_scene, res_refl_out);

        const uint32_t full_gx = (self.out_w + 7u) / 8u;
        const uint32_t full_gy = (self.out_h + 7u) / 8u;
        // Finish the integration pass's cache reads before reflection hits update the same cells.
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = self.hash_buffer.Get();
        cmd->ResourceBarrier(1, &barrier);
        cmd->SetPipelineState(self.pso_reflect.Get());
        cmd->Dispatch(full_gx, full_gy, 1);
        self.mark_slot(cmd.Get(), slot);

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

        cache_reset_pending |= params.reset_radiance_cache;

        // The last course can remain resident after leaving a race. Parked
        // scenes supply both the room and the car through the dynamic mesh.
        const bool parked = params.sky_sun_side[3] > 0.5f;
        const bool use_static = !parked && static_vert_count > 0 && static_index_count >= 3 && static_blas != nullptr;
        uint32_t dyn_verts = 0;
        uint32_t dyn_indices = 0;
        uint32_t dyn_tris = 0;
        const auto mesh_ranges = dynamic_mesh ? uint32_t(dynamic_mesh->ranges.size()) : 0u;
        if (dynamic_mesh && !dynamic_mesh->positions.empty() && !dynamic_mesh->indices.empty())
        {
            dyn_verts = (std::min)(uint32_t(dynamic_mesh->positions.size()), kMaxDynamicVerts);
            dyn_tris = (std::min)(uint32_t(mesh_ranges ? dynamic_mesh->triangles() : dynamic_mesh->tri_attrs.size()), kMaxDynamicTris);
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
            // The CPU path uploads attributes. The compute path reuses that
            // upload space for a smaller list of per-draw transforms instead.
            if (mesh_ranges)
                std::memcpy(tri_attrs_dyn_mapped[slot], dynamic_mesh->ranges.data(), size_t(mesh_ranges) * sizeof(RtMeshRange));
            else
                std::memcpy(tri_attrs_dyn_mapped[slot], dynamic_mesh->tri_attrs.data(), size_t(dyn_tris) * sizeof(RtTriangleAttr));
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
        cb.sizes = {float(out_w), float(out_h)};
        if (cache_reset_pending) cache_reset_frame = frame_ring_cursor;
        cb.radiance_cache_reset_frame = cache_reset_frame;
        cb.ray_reconstruction = params.ray_reconstruction ? 1u : 0u;
        cb.inv_sizes = {1.0f / float(out_w), 1.0f / float(out_h), 0.f, 0.f};
        cb.mirror_rect = params.mirror_rect;
        cb.sun_dir_strength = params.sun_dir_strength;
        cb.sun_color_shadow = params.sun_color_shadow;
        cb.sky_zenith = params.sky_zenith;
        cb.sky_horizon = params.sky_horizon;
        cb.sky_sun_side = params.sky_sun_side;
        cb.sky_ground = params.sky_ground;
        // The pixel history stops updating while Ray Reconstruction replaces it.
        if (ray_reconstruction != params.ray_reconstruction) history_valid = false;
        ray_reconstruction = params.ray_reconstruction;
        const bool history_ok = params.history_valid && history_valid && !cache_reset_pending && old_ao_geometry && velocity;
        history_valid = false;
        // Direct rendering, interpolated frames and photo snapshots each use a
        // different guest clock. Age the cache once per successful GI dispatch.
        cb.frame_flags = {
            frame_ring_cursor,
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
        ctx.mesh_ranges = mesh_ranges;
        ctx.use_static = use_static;
        ctx.use_dynamic = use_dynamic;

        // Reproject positions relative to the current eye. Apply the small camera
        // displacement here so nearby surfaces retain precision far from the origin.
        const std::array<float, 3> eye{params.inv_view_row0[3], params.inv_view_row1[3], params.inv_view_row2[3]};
        const auto relative_clip_row = [&](std::array<float, 4> row)
        {
            row[3] = row[0] * (eye[0] - previous_eye[0]) +
                     row[1] * (eye[1] - previous_eye[1]) +
                     row[2] * (eye[2] - previous_eye[2]);
            return row;
        };
        cb.previous_projection = previous_projection;
        cb.inv_sizes[2] = std::hypot(eye[0] - previous_eye[0], eye[1] - previous_eye[1], eye[2] - previous_eye[2]);
        cb.previous_clip_x = relative_clip_row(previous_x);
        cb.previous_clip_y = relative_clip_row(previous_y);
        cb.previous_clip_w = relative_clip_row(previous_w);

        SDL_GPUTexture* textures[6]{
            scene_color,
            ao_geometry,
            old_ao_geometry ? old_ao_geometry : ao_geometry,
            velocity ? velocity : ao_geometry,
            pbr_spec ? pbr_spec : ao_geometry,
            sdl_output};

        resources_in_flight = true;
        if (!run_compute(command, textures, 6, &Impl::dispatch_callback, &ctx))
        {
            return nullptr;
        }

        if (mesh_ranges && !reported_mesh_transform)
        {
            if (SDL_getenv("SGT_VERIFY_SCENES"))
                SDL_Log("Aether GI prepared %u indexed meshes on the GPU (%u vertices, %u triangles).",
                        mesh_ranges, dyn_verts, dyn_tris);
            reported_mesh_transform = true;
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
        previous_eye = eye;
        previous_projection = params.projection;
        cache_reset_pending = false;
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
bool RtgiSystem::can_transform_meshes() const
{
#ifdef _WIN32
    return supported() && impl->pso_mesh && impl->static_blas;
#else
    return false;
#endif
}
bool RtgiSystem::next_slot_busy() const
{
#ifdef _WIN32
    return impl && impl->next_slot_busy();
#else
    return false;
#endif
}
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
