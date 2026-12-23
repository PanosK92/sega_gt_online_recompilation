#include "rtgi_common.hlsli"

// One group owns the vertex and triangle ranges of one cached draw.
// Order the arithmetic as in RtDynamicMesh so world-space edges and the
// small-face thresholds agree with the CPU replay path.
struct MeshRange
{
    uint first_vertex, vertex_count, first_triangle, triangle_count;
    float4 x, y, z, translation;
    uint albedo, packedMaterial;
};

// Match RtDynamicMesh in rtgi.h.
static const uint max_vertices = 131072;
static const uint max_triangles = 98304;

StructuredBuffer<float3> vertices : register(t10);
StructuredBuffer<uint3> triangles : register(t11);
StructuredBuffer<MeshRange> ranges : register(t12);
RWStructuredBuffer<float3> world : register(u5);
RWStructuredBuffer<uint3> faces : register(u6);
RWStructuredBuffer<RtTriangleAttr> attributes : register(u7);

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    MeshRange mesh = ranges[group.x];
    // Root descriptors have no bounds checks. A corrupt range must not write
    // outside the buffers or loop long enough to hang the GPU.
    mesh.first_vertex = min(mesh.first_vertex, max_vertices - 1);
    mesh.vertex_count = min(mesh.vertex_count, max_vertices - mesh.first_vertex);
    mesh.first_triangle = min(mesh.first_triangle, max_triangles - 1);
    mesh.triangle_count = min(mesh.triangle_count, max_triangles - mesh.first_triangle);
    for (uint v = lane; v < mesh.vertex_count; v += 64)
    {
        const uint index = mesh.first_vertex + v;
        const float3 p = vertices[index];
        precise float3 result = p.x * mesh.x.xyz + p.y * mesh.y.xyz + p.z * mesh.z.xyz + mesh.translation.xyz;
        world[index] = result;
    }

    DeviceMemoryBarrierWithGroupSync();
    for (uint t = lane; t < mesh.triangle_count; t += 64)
    {
        const uint index = mesh.first_triangle + t;
        uint3 ids = triangles[index];
        if (any(ids >= mesh.vertex_count)) ids = 0;
        ids += mesh.first_vertex;
        precise float3 p0 = world[ids.x];
        precise float3 a = world[ids.y] - p0;
        precise float3 b = world[ids.z] - p0;
        precise float3 n = a.yzx * b.zxy - a.zxy * b.yzx;
        precise float length2 = n.x * n.x + n.y * n.y + n.z * n.z;
        // Keep the DXR primitive index aligned with the hit attributes.
        // Three identical indices make invalid or degenerate faces unhittable.
        if (!(length2 > 1e-12f)) ids = mesh.first_vertex;
        if (length2 < 1e-8f) n *= 128.0f;
        faces[index] = ids;
        RtTriangleAttr attr = {n, mesh.albedo, mesh.packedMaterial};
        attributes[index] = attr;
    }
}
