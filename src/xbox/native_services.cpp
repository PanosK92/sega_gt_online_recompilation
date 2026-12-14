#define NOMINMAX
#include "xbox/native_services_internal.h"
#include "audio/xbox_audio.h"
#include "input/xbox_input.h"
#include "render/xbox_graphics.h"
#include "xbox/files.h"
#include <array>
#include <iterator>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <cstdlib>
#include <sys/random.h>
#endif

namespace
{
using namespace xbox_services;

uint32_t mount_utility_drive(Cpu& cpu, XboxFiles& files, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    files.mount_utility(cpu.rd32(cpu.r[4] + 4) != 0);
    cpu.r[0] = 1;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t initialize_kernel_code_segment(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    // XAPI 0x18ce12 only changes CS when the kernel PE ends in an INIT
    // section. Platform services here are host functions with no guest INIT
    // section. The matching path at 0x18ce74 returns with no global writes.
    return cpu.pop32();
}

struct PlatformFunction
{
    uint32_t address;
    XboxPlatformService invoke;
};

uint32_t create_graphics_device(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox device creation without SDL");
    return graphics->create_device(cpu, log);
}

uint32_t controller_service(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput* input, XboxAudio&, std::ostream& log)
{
    if (!input) return cpu.stop(cpu.eip, "Xbox controller request without SDL");
    return input->dispatch(cpu, log);
}

uint32_t initialize_audio(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.initialize(cpu, log);
}

uint32_t audio_buffer(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.buffer(cpu, log);
}

uint32_t audio_stream(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.stream(cpu, log);
}

uint32_t download_audio_effects(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.download_effects(cpu, log);
}

uint32_t effect_data(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.effect_data(cpu, log);
}

uint32_t set_mixbin_headroom(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream&)
{
    return audio.set_headroom(cpu);
}

uint32_t lock_vertex_buffer(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox vertex buffer lock without graphics");
    return graphics->lock_vertex_buffer(cpu);
}

uint32_t finish_surface_lock(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox surface lock without graphics");
    return graphics->finish_surface_lock(cpu);
}

uint32_t wait_for_gpu(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU wait without graphics");
    return graphics->wait_for_idle(cpu, log);
}

uint32_t configure_tile(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU tile without graphics");
    return graphics->configure_tile(cpu, log);
}

uint32_t network_entropy(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto address = cpu.rd32(cpu.r[4] + 4), capacity = cpu.rd32(cpu.r[4] + 8);
#ifdef _WIN32
    if (capacity && BCryptGenRandom(nullptr, cpu.host(address), capacity, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Cannot obtain entropy for the Xbox network stack");
#else
    size_t got = 0;
    while (got < capacity)
    {
        const ssize_t n = getrandom(cpu.host(address) + got, capacity - got, 0);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot obtain entropy for the Xbox network stack");
        }
        got += static_cast<size_t>(n);
    }
#endif
    cpu.r[0] = capacity;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t kick_off(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU kick-off without graphics");
    return graphics->kick_off(cpu, log);
}

uint32_t read_gpu_completion(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU completion read without graphics");
    return graphics->read_completion(cpu, log);
}


uint32_t simple_render_state(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox render state without SDL");
    if (cpu.eip == 0x1720a0 || cpu.eip == 0x172160) return graphics->set_material_blend(cpu, log);
    return graphics->set_simple_render_state(cpu, log);
}

uint32_t draw_arrays(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox array draw without SDL");
    return cpu.eip == 0x207794 ? graphics->draw_user_vertices(cpu, log) : graphics->draw_vertices(cpu, log);
}

uint32_t end_primitive(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox immediate draw without SDL");
    return graphics->end_primitive(cpu, log);
}

constexpr PlatformFunction functions[] = {
    {0x00012000, sega_atan},
    {0x000122e0, sega_atan2},
    {0x000125d0, sega_sin},
    {0x00012800, sega_asin},
    {0x000128b0, sega_cos},
    {0x00012ab0, sega_acos},
    {0x00012f30, sega_transform_vec4},
    {0x00012fb0, sega_store_matrix},
    {0x000130b0, sega_load_matrix},
    {0x000134a0, sega_pop_matrix},
    {0x00013500, sega_pop_load_matrix},
    {0x00013520, sega_push_matrix},
    {0x000136d0, sega_rotate_x},
    {0x00013810, sega_rotate_y},
    {0x000138a0, sega_rotate_z},
    {0x00013b00, sega_translate},
    {0x00013bc0, sega_reset_matrix},
    {0x00013e70, sega_invert_matrix4x4},
    {0x00014020, sega_reset_matrix},
    {0x0009df50, sega_prepare_scene_light},
    {0x00149d90, sega_find_prefix},
    {0x0016c860, sega_transform_course_sphere},
    {0x0016c8c0, sega_test_camera_sphere_frustum},
    {0x0016cb40, sega_test_course_sphere},
    {0x0016de30, sega_course_raycast},
    {0x0016f5c0, set_cached_render_flag<0x631bd4, 0x40304, 0x16f5e1, 0x214ddc>},
    {0x0016f5f0, set_cached_render_flag<0x631bd8, 0x40300, 0x16f611, 0x214de0>},
    {0x0016f620, set_cached_render_flag<0x631be8, 0x4035c, 0x16f641, 0x214df0>},
    {0x0016fc80, mesh_shading},
    {0x0016fcc0, mesh_vertex_state},
    {0x0016fda0, sega_enable_scene_light},
    {0x0016fdf0, mesh_culling},
    {0x001709a0, sega_radix_sort},
    {0x00170b20, mesh_vertex_state},
    {0x00170b80, set_material_textures},
    {0x00170eb0, set_material_textures},
    {0x0017116f, set_material_textures},
    {0x001711bc, set_material_textures},
    {0x0017128c, set_material_textures},
    {0x001713cc, set_material_textures},
    {0x00171504, set_material_textures},
    {0x00171517, set_material_textures},
    {0x00171742, set_material_textures},
    {0x00171777, set_material_textures},
    {0x001717c0, prepare_mesh_record},
    {0x001719f8, prepare_material_mesh_draw},
    {0x00171a58, prepare_material_mesh_draw},
    {0x00171ad9, prepare_mesh_record},
    {0x00171d91, prepare_mesh_record},
    {0x00171db0, begin_material_draw},
    {0x00172023, finish_material_draw},
    {0x00172029, finish_material_draw},
    {0x0017202f, finish_material_draw},
    {0x00172047, finish_material_draw},
    {0x0017208e, finish_material_draw},
    {0x001720a0, simple_render_state},
    {0x00172160, simple_render_state},
    {0x00172220, transparent_material_draw},
    {0x001725b0, sega_reset_material_cache},
    {0x00172b50, sega_draw_material_list},
    {0x00172d0c, sega_draw_material_list},
    {0x00172d30, sega_draw_material_list},
    {0x00173650, bind_2d_texture},
    {0x00178f60, init_xpr_font},
    {0x00186d8d, mount_utility_drive},
    {0x0018ce12, initialize_kernel_code_segment},
    {0x0018f854, d3dx_vec3_transform},
    {0x0018f920, d3dx_matrix_multiply},
    {0x001f04a0, crt_strncmp},
    {0x00204200, simple_render_state},
    {0x002043c0, update_viewport_projection},
    {0x00204620, mesh_culling},
    {0x00204710, set_texture_factor},
    {0x002047e0, set_dxt1_noise},
    {0x00204ac0, set_texture_coordinates},
    {0x00204e20, viewport_transform_packet},
    {0x00205140, set_multisample_target},
    {0x00205920, set_device_transform},
    {0x00205ab0, set_material},
    {0x00205af0, get_visibility_result},
    {0x00205dc0, bind_surface_resources},
    {0x00205ea0, write_surface_bindings},
    {0x002060d0, set_target_viewport},
    {0x00206300, set_directional_light},
    {0x00206750, bind_texture},
    {0x00206900, bind_mesh_indices},
    {0x002071e0, lock_vertex_buffer},
    {0x00207794, draw_arrays},
    {0x00207876, draw_arrays},
    {0x002078f0, draw_indexed_vertices},
    {0x0020790d, draw_indexed_vertices},
    {0x00207923, draw_indexed_vertices},
    {0x00207aae, draw_indexed_vertices},
    {0x00207c43, end_primitive},
    {0x00207c80, describe_fixed_vertices},
    {0x002083f0, bind_mesh_stream},
    {0x002087f0, set_vertex_shader},
    {0x00208c9d, finish_surface_lock},
    {0x0020ab20, create_graphics_device},
    {0x0020b1f0, write_transform_packet},
    {0x0020b560, kick_off},
    {0x0020b680, write_fence},
    {0x0020b694, write_fence},
    {0x0020b74a, read_gpu_completion},
    {0x0020b877, read_gpu_completion},
    {0x0020ba50, wait_for_gpu},
    {0x0020bb90, multiply_transform},
    {0x0020bc90, specular_coefficients},
    {0x0020bcd0, specular_coefficients},
    {0x0020bd02, specular_coefficients},
    {0x0020bd16, specular_coefficients},
    {0x0020be40, inverse_transform},
    {0x0020e4b6, configure_tile},
    {0x0020e6a4, configure_tile},
    {0x0020e930, color_material_sources},
    {0x0020eec0, write_texture_states},
    {0x0020f290, write_texture_states},
    {0x0020f2e0, write_texture_states},
    {0x0020f650, write_light_colors},
    {0x0020f740, emit_material_colors},
    {0x0020f900, write_specular_parameters},
    {0x0020f934, write_specular_parameters},
    {0x0020f963, write_specular_parameters},
    {0x0020f9c2, write_specular_parameters},
    {0x0020f9f1, write_specular_parameters},
    {0x0020fa40, write_dirty_light_banks},
    {0x0020fa58, write_dirty_light_banks},
    {0x0020fac9, write_dirty_light_banks},
    {0x0020faed, write_dirty_light_banks},
    {0x0020fb06, write_dirty_light_banks},
    {0x0020fb32, write_dirty_light_banks},
    {0x0020fd5b, write_dirty_light_banks},
    {0x0020ff90, flush_device_state},
    {0x0020ffa9, flush_device_state},
    {0x0020ffb5, flush_device_state},
    {0x0020ffc2, flush_device_state},
    {0x0020ffce, flush_device_state},
    {0x0020ffd9, flush_device_state},
    {0x0020ffe4, flush_device_state},
    {0x0020fff3, flush_device_state},
    {0x0020ffff, flush_device_state},
    {0x00210010, set_vertex_streams},
    {0x00210038, set_vertex_streams},
    {0x0021007f, set_vertex_streams},
    {0x00226c57, effect_data},
    {0x00226d28, download_audio_effects},
    {0x00226dc1, effect_data},
    {0x00226e6a, effect_data},
    {0x0022745f, set_mixbin_headroom},
    {0x00227947, initialize_audio},
    {0x00227bca, audio_stream},
    {0x00227c48, audio_stream},
    {0x002282d3, audio_stream},
    {0x002283a5, audio_stream},
    {0x0022869c, audio_stream},
    {0x0022872b, audio_stream},
    {0x0022ac66, audio_buffer},
    {0x0022acd9, audio_buffer},
    {0x0022ad1b, audio_buffer},
    {0x0022b125, audio_buffer},
    {0x0022b1f3, audio_buffer},
    {0x0022b383, audio_buffer},
    {0x0022b39d, audio_buffer},
    {0x0022b4ed, audio_buffer},
    {0x0028e1db, network_entropy},
    {0x0029273e, controller_service},
    {0x00292743, controller_service},
    {0x00292765, controller_service},
    {0x002927d2, controller_service},
    {0x00292828, controller_service},
    {0x00292834, controller_service},
    {0x00292a0c, controller_service},
    {0x00292a7f, controller_service},
};
static_assert([] {
    for (size_t i = 1; i < std::size(functions); ++i)
        if (functions[i - 1].address >= functions[i].address) return false;
    return true;
}());
constexpr auto first_block = functions[0].address >> 8;
constexpr auto last_block = functions[std::size(functions) - 1].address >> 8;
static_assert(std::size(functions) <= UINT8_MAX);
constexpr auto service_blocks = [] {
    std::array<uint8_t, last_block - first_block + 1> blocks{};
    uint8_t used = 0;
    for (const auto& function : functions)
    {
        auto& block = blocks[(function.address >> 8) - first_block];
        if (!block) block = ++used;
    }
    return blocks;
}();
constexpr auto service_slots = [] {
    // Block zero is empty. Other blocks store one-based function indices.
    std::array<std::array<uint8_t, 256>, service_blocks.back() + 1> slots{};
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        const auto address = functions[i].address;
        slots[service_blocks[(address >> 8) - first_block]][address & 255] = uint8_t(i + 1);
    }
    return slots;
}();
const auto service_handlers = [] {
    std::array<XboxPlatformService, std::size(functions) + 1> handlers{};
#ifdef _WIN32
    const bool translated_specular = GetEnvironmentVariableW(L"SGT_TRANSLATED_SPECULAR", nullptr, 0) != 0;
#else
    const bool translated_specular = std::getenv("SGT_TRANSLATED_SPECULAR") != nullptr;
#endif
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        const auto handler = functions[i].invoke;
        if (translated_specular && (handler == specular_coefficients || handler == write_specular_parameters)) continue;
        handlers[i + 1] = handler;
    }
    return handlers;
}();
}

XboxPlatformService xbox_platform_service(uint32_t address)
{
    const auto block = (address >> 8) - first_block;
    if (block >= service_blocks.size()) return nullptr;
    const auto slot = service_slots[service_blocks[block]][address & 255];
    return service_handlers[slot];
}

void for_each_xbox_platform_service(void (*callback)(uint32_t address, XboxPlatformService service, void* context), void* context)
{
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        if (service_handlers[i + 1]) callback(functions[i].address, service_handlers[i + 1], context);
    }
}
