#include "render/xbox_graphics.h"
#include "render/road_markings.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <ostream>

const XboxGraphics::PaintStrip* XboxGraphics::ground_paint(Cpu& cpu, unsigned key,
                                                           std::ostream& log)
{
    using sgt::host::RoadMesh;
    using sgt::host::RoadVertex;
    const auto device_address = cpu.rd32(0x214f88);
    if (!device_address)
        return nullptr;
    std::array<float, 16> m{};
    // D3DDevice_SetTransform(6): the original course draw's model-to-world transform.
    for (unsigned i = 0; i < m.size(); ++i)
        m[i] = cpu.rdf32(device_address + 0xde0 + 4 * i);
    const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) + m[1] * (m[6] * m[8] - m[4] * m[10]) +
                      m[2] * (m[4] * m[9] - m[5] * m[8]);
    if (!std::isfinite(det) || std::abs(det) < 1e-8f)
        return nullptr;
    // Transform a world-space height correction back into the submitted vertex stream.
    const std::array<float, 3> up{(m[6] * m[8] - m[4] * m[10]) / det,
                                  (m[10] * m[0] - m[8] * m[2]) / det,
                                  (m[2] * m[4] - m[0] * m[6]) / det};
    auto& cached = paint_strips[{indexed_material, vertex_offsets[0], key}];
    const auto indices = [](unsigned i)
    {
        return std::array<unsigned, 3>{i + (i & 1), i + 1 - (i & 1), i + 2};
    };
    // Only positions affect clipping against the road. Interpolate the current
    // stream on every use, since other attributes can change between draws.
    const auto apply_samples = [&]() -> const PaintStrip*
    {
        if (cached.samples.empty()) return nullptr;
        cached.grounded.resize(cached.samples.size());
        for (size_t i = 0; i < cached.samples.size(); ++i)
        {
            const auto& sample = cached.samples[i];
            const auto ids = indices(sample.triangle);
            const float a = sample.a, b = sample.b, c = 1 - a - b;
            auto& v = cached.grounded[i];
            for (unsigned slot = 0; slot < v.size(); ++slot)
                for (unsigned j = 0; j < 4; ++j)
                    v[slot][j] = a * vertices[ids[0]][slot][j] + b * vertices[ids[1]][slot][j] +
                                 c * vertices[ids[2]][slot][j];
            for (unsigned j = 0; j < 3; ++j) v[0][j] += sample.lift * up[j];
        }
        return &cached;
    };
    if (cached.world == m && cached.positions.size() == vertices.size() &&
        std::equal(cached.positions.begin(), cached.positions.end(), vertices.begin(),
                   [](const auto& position, const Vertex& v) { return position == v[0]; }) &&
        std::all_of(cached.objects.begin(), cached.objects.end(),
                    [&](const auto& entry)
                    {
                        return cpu.rd32(0x4bbbe8 + 8 * entry.first) == entry.second;
                    }))
        return apply_samples();
    cached = {};
    std::vector<RoadMesh> meshes(2);
    auto& paint = meshes[0];
    auto& road = meshes[1];
    paint.texture = key;
    std::vector<std::array<float, 3>> world(vertices.size());
    std::array<float, 3> lo, hi;
    lo.fill(std::numeric_limits<float>::max());
    hi.fill(std::numeric_limits<float>::lowest());
    for (size_t i = 0; i < vertices.size(); ++i)
    {
        const auto& p = vertices[i][0];
        if (p[3] != 1)
            return nullptr;
        for (unsigned j = 0; j < 3; ++j)
        {
            const float v = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j];
            if (!std::isfinite(v))
                return nullptr;
            world[i][j] = v;
            lo[j] = (std::min)(lo[j], v);
            hi[j] = (std::max)(hi[j], v);
        }
    }
    // The clipper operates in model units (ten per metre). Carry strip triangle IDs
    // and barycentric weights through its color and UV channels to recover all Xbox attributes.
    for (unsigned i = 0; i + 2 < vertices.size(); ++i)
    {
        const auto ids = indices(i);
        if (world[ids[0]] == world[ids[1]] || world[ids[1]] == world[ids[2]] ||
            world[ids[0]] == world[ids[2]])
            continue;
        for (unsigned j = 0; j < 3; ++j)
        {
            const auto& p = world[ids[j]];
            paint.indices.push_back(unsigned(paint.vertices.size()));
            paint.vertices.push_back(
                {10 * p[0], 10 * p[1], 10 * p[2], float(j == 0), float(j == 1), float(i)});
        }
    }
    // 0x14a0a0 searches the static course sector grid and its immediate neighbours.
    constexpr unsigned grid = 0x533b30;
    const auto scale = cpu.rdf32(0x29b250);
    const auto sector = [&](float v, unsigned axis)
    {
        return int(std::clamp(v * scale + cpu.rdf32(grid + 0x28004 + 4 * axis), -2.f, 130.f));
    };
    std::set<unsigned> objects;
    for (int z = (std::max)(0, sector(lo[2], 1) - 1); z <= (std::min)(127, sector(hi[2], 1) + 1);
         ++z)
        for (int x = (std::max)(0, sector(lo[0], 0) - 1);
             x <= (std::min)(127, sector(hi[0], 0) + 1); ++x)
        {
            const auto id = cpu.rd16(grid + (128 * z + x) * 6);
            if (id)
                objects.insert(id);
        }
    // Neighbouring sectors can repeat the same large road face. Count its area once.
    std::set<std::array<std::array<float, 3>, 3>> faces;
    for (auto id : objects)
    {
        const auto object = cpu.rd32(0x4bbbe8 + 8 * id);
        cached.objects.emplace_back(id, object);
        if (!object)
            continue;
        const auto records = cpu.rd32(object + 0x90);
        for (unsigned k = 0; k < cpu.rd32(object + 0x8c); ++k)
        {
            const auto rec = records + 168 * k;
            bool overlap = true;
            for (unsigned j = 0; j < 3; ++j)
                overlap &= cpu.rdf32(rec + 0x80 + 4 * j) >= lo[j] - .25f &&
                           cpu.rdf32(rec + 0x8c + 4 * j) <= hi[j] + .25f;
            if (!overlap)
                continue;
            const auto vp = cpu.rd32(rec + 0x9c), ip = cpu.rd32(rec + 0xa4);
            const auto nv = cpu.rd32(rec + 0x98), ni = cpu.rd32(rec + 0xa0);
            for (unsigned n = 0; n + 2 < ni; n += 3)
            {
                std::array<RoadVertex, 3> face{};
                for (unsigned j = 0; j < 3; ++j)
                {
                    const auto index = cpu.rd16(ip + 2 * (n + j));
                    if (index >= nv)
                        return nullptr;
                    const auto p = vp + 20 * index;
                    face[j] = {10 * cpu.rdf32(p), 10 * cpu.rdf32(p + 4), 10 * cpu.rdf32(p + 8)};
                }
                std::array<std::array<float, 3>, 3> corners;
                for (unsigned j = 0; j < 3; ++j)
                    corners[j] = {face[j].x, face[j].y, face[j].z};
                std::sort(corners.begin(), corners.end());
                if (!faces.insert(corners).second)
                    continue;
                for (const auto& v : face)
                {
                    road.indices.push_back(unsigned(road.vertices.size()));
                    road.vertices.push_back(v);
                }
            }
        }
    }
    if (!objects.empty())
    {
        cached.world = m;
        cached.positions.reserve(vertices.size());
        for (const auto& v : vertices) cached.positions.push_back(v[0]);
    }
    const auto aligned = sgt::host::conform_road_markings(meshes, 0, false);
    if (!aligned)
        return nullptr;
    cached.samples.reserve(paint.grounded_indices.size());
    for (unsigned index : paint.grounded_indices)
    {
        const auto& sample = paint.grounded_vertices[index];
        const auto triangle = unsigned(std::lround(sample.r));
        const auto ids = indices(triangle);
        const float a = sample.u, b = sample.v, c = 1 - a - b;
        const float lift =
            .1f * sample.y - (a * world[ids[0]][1] + b * world[ids[1]][1] + c * world[ids[2]][1]);
        cached.displacement = (std::max)(cached.displacement, std::abs(lift));
        cached.samples.push_back({triangle, a, b, lift});
    }
    if (check_road_paint && observed_paint.insert(key).second)
        log << "Original road paint " << key << " over " << faces.size()
            << " unique support faces, " << cached.samples.size() << " vertices, displacement "
            << cached.displacement << " m.\n";
    return apply_samples();
}
