cmake_minimum_required(VERSION 3.24)
# Debug, Release, and Development. Development is set before project() so the
# Visual Studio generator emits it instead of MinSizeRel and RelWithDebInfo.
set(CMAKE_CONFIGURATION_TYPES "Debug;Release;Development" CACHE STRING "Visual Studio configurations" FORCE)
project(sega_gt_online LANGUAGES C CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # Release speed with a full PDB, frame pointers, and no ICF for readable crash stacks.
    set(CMAKE_C_FLAGS_DEVELOPMENT "/Zi /O2 /Ob2 /Oy- /DNDEBUG" CACHE STRING "Development C flags" FORCE)
    set(CMAKE_CXX_FLAGS_DEVELOPMENT "/Zi /O2 /Ob2 /Oy- /DNDEBUG" CACHE STRING "Development C++ flags" FORCE)
    set(CMAKE_EXE_LINKER_FLAGS_DEVELOPMENT "/DEBUG:FULL /INCREMENTAL:NO /OPT:REF /OPT:NOICF" CACHE STRING "Development linker flags" FORCE)
    set(CMAKE_SHARED_LINKER_FLAGS_DEVELOPMENT "${CMAKE_EXE_LINKER_FLAGS_DEVELOPMENT}" CACHE STRING "Development shared linker flags" FORCE)
    add_compile_options("$<$<CONFIG:Release>:/Zi>")
    add_link_options("$<$<CONFIG:Release>:/DEBUG:FULL>" "$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()

# Local SDL3 is built in Release; Development links that DLL.
set(CMAKE_MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
if(WIN32)
    set(_default_publish OFF)
    if(EXISTS "${CMAKE_SOURCE_DIR}/../binaries")
        set(_default_publish ON)
    endif()
    option(SGT_PUBLISH "Publish the package and root solution after building" ${_default_publish})
    if(EXISTS "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16/cmake")
        list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16")
    endif()
else()
    option(SGT_PUBLISH "Publish the package and root solution after building" OFF)
    if(EXISTS "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16-linux/lib/cmake/SDL3")
        list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16-linux")
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16-linux/lib64/cmake/SDL3")
        list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16-linux")
    endif()
endif()
find_package(SDL3 3.4 CONFIG REQUIRED)

include(tools/xbox_game_code.cmake)

# The shared translation also needs its indirect branch targets on US discs.
add_custom_command(OUTPUT "${generated}/translated_switches.inc"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/translate_switches.py"
            "${xbe}" "${generated}/translated_switches.inc"
    DEPENDS tools/translate_switches.py "${xbe}"
    VERBATIM)

add_executable(sega_gt_online
    # Application shell, launcher adapter, settings, paths, crash handling, auto-updater
    src/app/main.cpp
    src/app/launcher_adapter.cpp
    src/app/frontend_shortcuts.cpp
    src/app/package_paths.cpp
    src/app/runtime_bundle.cpp
    src/app/crash_report.cpp
    src/app/auto_updater.cpp
    src/app/graphics_settings.cpp
    src/app/settings_parser.cpp

    # Original Xbox runtime, kernel services, disc, threads, files, saves, net
    src/xbox/runtime.cpp
    src/xbox/guest_faults.cpp
    src/xbox/disc.cpp
    src/xbox/region_disc.cpp
    src/xbox/region_data.cpp
    "${generated}/translated_switches.inc"
    src/xbox/native_services.cpp
    src/xbox/d3d_lighting_services.cpp
    src/xbox/d3d_device_services.cpp
    src/xbox/sega_material_services.cpp
    src/xbox/sega_math_services.cpp
    src/xbox/threads.cpp
    src/xbox/memory.cpp
    src/xbox/files.cpp
    src/xbox/save.cpp
    src/xbox/career_backups.cpp
    src/xbox/crypto.cpp
    src/xbox/ethernet.cpp
    src/xbox/official_results_check.cpp

    # GPU renderer, PBR materials, post-processing, upscalers, UI text & icons
    src/render/xbox_graphics.cpp
    src/render/xbox_command_submission.cpp
    src/render/xbox_geometry_cache.cpp
    src/render/xbox_pushbuffer.cpp
    src/render/xbox_postprocess.cpp
    src/render/xbox_stage_env.cpp
    src/render/xbox_shadows.cpp
    src/render/xbox_textures.cpp
    src/render/hd_textures.cpp
    src/render/xbox_draw.cpp
    src/render/xbox_draw_motion.cpp
    src/render/xbox_car_cache.cpp
    src/render/inferred_materials.cpp
    src/render/xbox_interpolation.cpp
    src/render/xbox_photo_session.cpp
    src/render/contact_shadows.cpp
    src/render/cortao.cpp
    src/render/rtgi.cpp
    src/render/screen_space_reflections.cpp
    src/render/dlss.cpp
    src/render/temporal_upscaler.cpp
    src/render/frame_generation.cpp
    src/render/frame_generation_dlss.cpp
    src/render/frame_generation_fsr.cpp
    src/render/frame_generation_xess.cpp
    src/render/road_markings.cpp
    src/render/xbox_road_markings.cpp
    src/render/font_rasterizer.cpp
    src/render/ui_text.cpp
    src/render/controller_icons.cpp

    # Audio engine & HRTF spatialization
    src/audio/xbox_audio.cpp
    src/audio/hrtf_tables.cpp
    src/audio/music_folder.cpp
    src/audio/song_decoder.cpp
    src/audio/user_music.cpp

    # Gamepad, DualSense haptics, driving camera & racing wheel input
    src/input/xbox_input.cpp
    src/input/driving_camera.cpp
    src/input/xbox_input_verify.cpp
    src/input/wheel_input.cpp
    src/input/wheel_setup.cpp

    # Quality-of-life enhancements, mods & localization
    src/qol/xbox_qol.cpp
    src/qol/showroom_garage.cpp
    src/qol/custom_single_race.cpp
    src/qol/christmas_mode.cpp
    src/qol/online_parts_mod.cpp
    src/qol/career_mods.cpp
    src/qol/parts_dyno_overlay.cpp
    src/qol/unused_cars_shop.cpp
    src/qol/photo_mode.cpp
    src/qol/factory_paints.cpp
    src/qol/paint_studio.cpp
    src/qol/greek_localization.cpp
)

target_include_directories(sega_gt_online PRIVATE src)
target_compile_definitions(sega_gt_online PRIVATE XBE_SHA256="${identity}")
set_source_files_properties(
    src/xbox/runtime.cpp
    src/xbox/guest_faults.cpp
    src/xbox/files.cpp
    src/xbox/career_backups.cpp
    src/xbox/threads.cpp
    src/xbox/ethernet.cpp
    src/audio/xbox_audio.cpp
    PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/std:c++20>$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-std=c++20>"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../launcher/CMakeLists.txt")
    set(_default_launcher_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../launcher")
else()
    set(_default_launcher_dir "${CMAKE_CURRENT_SOURCE_DIR}/launcher")
endif()
set(RECOMPILATIONS_LAUNCHER_DIR "${_default_launcher_dir}" CACHE PATH
    "Recompilations Launcher source directory")
if(NOT TARGET recompilations::launcher)
    if(NOT EXISTS "${RECOMPILATIONS_LAUNCHER_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Launcher missing at '${RECOMPILATIONS_LAUNCHER_DIR}': set RECOMPILATIONS_LAUNCHER_DIR to the launcher project")
    endif()
    add_subdirectory("${RECOMPILATIONS_LAUNCHER_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/launcher")
endif()

if(WIN32)
    target_link_libraries(sega_gt_online PRIVATE recompilations::launcher translated SDL3::SDL3 crypt32)
else()
    target_include_directories(sega_gt_online PRIVATE src/render/linux_compat)
    target_link_libraries(sega_gt_online PRIVATE recompilations::launcher translated SDL3::SDL3)
endif()

if(MSVC)
    # Screens nest (career -> event -> race -> replay) with 100-400 KB frames; 1 MB default overflows.
    target_link_options(sega_gt_online PRIVATE /STACK:16777216 /DELAYLOAD:SDL3.dll /DELAY:UNLOAD /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
    target_compile_options(sega_gt_online PRIVATE /W4 /utf-8 /MP4 /FS)
else()
    target_link_options(sega_gt_online PRIVATE -Wl,-z,stack-size=16777216 -rdynamic -static-libstdc++ -static-libgcc)
    target_compile_options(sega_gt_online PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/settings.defaults.ini"
    "${CMAKE_CURRENT_SOURCE_DIR}/VERSION"
)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/settings.defaults.ini" SETTINGS_DEFAULTS)
configure_file(src/app/settings_defaults.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/settings_defaults.h" @ONLY)

# App version (from VERSION file by default; overridable with -DSGT_VERSION=X.Y)
set(SGT_VERSION "" CACHE STRING "Override release version string (e.g. 1.0, 1.1)")
if(SGT_VERSION STREQUAL "")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" SGT_VERSION_STRING)
    string(STRIP "${SGT_VERSION_STRING}" SGT_VERSION_STRING)
else()
    set(SGT_VERSION_STRING "${SGT_VERSION}")
endif()
if(SGT_VERSION_STRING MATCHES "^([0-9]+)\\.([0-9]+)(\\.([0-9]+))?$")
    set(SGT_VERSION_MAJOR "${CMAKE_MATCH_1}")
    set(SGT_VERSION_MINOR "${CMAKE_MATCH_2}")
    if("${CMAKE_MATCH_4}" STREQUAL "")
        set(SGT_VERSION_PATCH 0)
    else()
        set(SGT_VERSION_PATCH "${CMAKE_MATCH_4}")
    endif()
else()
    message(FATAL_ERROR "Invalid SGT_VERSION '${SGT_VERSION_STRING}' (expected MAJOR.MINOR or MAJOR.MINOR.PATCH)")
endif()
configure_file(src/app/app_version.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/app_version.h" @ONLY)
target_include_directories(sega_gt_online PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
set_target_properties(sega_gt_online PROPERTIES OUTPUT_NAME "sega_gt_online")
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT sega_gt_online)

# --- Shader compilation (DXIL for Direct3D 12 + SPIR-V for Vulkan) ---

if(WIN32)
    find_program(DXC_EXECUTABLE dxc REQUIRED)
endif()
find_program(GLSLANG_EXECUTABLE NAMES glslangValidator glslang REQUIRED)

set(SHADER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders")
set(SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
set(COMPILED_SHADERS)

# Only CI sets this flag, after an exact match for the shader sources,
# build rules and compilers. Rebuild missing or incomplete output pairs.
function(shader_outputs base)
    set(outputs "${base}.spv")
    if(WIN32)
        list(PREPEND outputs "${base}.dxil")
    endif()
    set(shader_files ${outputs} PARENT_SCOPE)
    set(shader_cached FALSE PARENT_SCOPE)
    if(NOT SGT_CI_REUSE_SHADERS)
        return()
    endif()
    foreach(output IN LISTS outputs)
        if(NOT EXISTS "${output}")
            return()
        endif()
        file(SIZE "${output}" size)
        if(size EQUAL 0)
            return()
        endif()
    endforeach()
    set(shader_cached TRUE PARENT_SCOPE)
endfunction()

function(compile_shader OUTPUT_NAME STAGE SOURCE_FILE)
    cmake_parse_arguments(ARG "" "PROFILE" "DXC_EXTRA;GLSL_EXTRA;DEFINES;DEPENDS;SPV_FORMATS" ${ARGN})
    set(OUT_BASE "${SHADER_OUT_DIR}/${OUTPUT_NAME}.${STAGE}")
    shader_outputs("${OUT_BASE}")
    set(COMPILED_SHADERS ${COMPILED_SHADERS} ${shader_files} PARENT_SCOPE)
    if(shader_cached)
        return()
    endif()
    set(DEFINES_ARGS)
    foreach(DEF ${ARG_DEFINES})
        list(APPEND DEFINES_ARGS "-D${DEF}")
    endforeach()
    set(SPV_POST_CMD)
    set(EXTRA_DEPENDS)
    if(ARG_SPV_FORMATS)
        set(SPV_POST_CMD COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/set_spv_image_formats.py" "${OUT_BASE}.spv" ${ARG_SPV_FORMATS})
        set(EXTRA_DEPENDS "${CMAKE_SOURCE_DIR}/tools/set_spv_image_formats.py")
    endif()
    if(WIN32)
        add_custom_command(
            OUTPUT ${shader_files}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_OUT_DIR}"
            COMMAND "${DXC_EXECUTABLE}" -T ${ARG_PROFILE} ${ARG_DXC_EXTRA} -E main -O3 ${DEFINES_ARGS} -Fo "${OUT_BASE}.dxil" "${SOURCE_FILE}"
            COMMAND "${GLSLANG_EXECUTABLE}" -D -V ${ARG_GLSL_EXTRA} ${DEFINES_ARGS} -S ${STAGE} -e main --hlsl-iomap --auto-sampled-textures -o "${OUT_BASE}.spv" "${SOURCE_FILE}"
            ${SPV_POST_CMD}
            DEPENDS "${SOURCE_FILE}" ${ARG_DEPENDS} ${EXTRA_DEPENDS}
            VERBATIM
        )
    else()
        add_custom_command(
            OUTPUT ${shader_files}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_OUT_DIR}"
            COMMAND "${GLSLANG_EXECUTABLE}" -D -V ${ARG_GLSL_EXTRA} ${DEFINES_ARGS} -S ${STAGE} -e main --hlsl-iomap --auto-sampled-textures -o "${OUT_BASE}.spv" "${SOURCE_FILE}"
            ${SPV_POST_CMD}
            DEPENDS "${SOURCE_FILE}" ${ARG_DEPENDS} ${EXTRA_DEPENDS}
            VERBATIM
        )
    endif()
endfunction()

set(XBOX_VS_DEPS
    "${SHADER_SRC_DIR}/xbox_fixed_position.hlsli"
    "${SHADER_SRC_DIR}/xbox_lighting.hlsli"
    "${SHADER_SRC_DIR}/xbox_draw_table.hlsli"
    "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli"
)
set(XBOX_FS_DEPS
    "${SHADER_SRC_DIR}/xbox_lighting.hlsli"
    "${SHADER_SRC_DIR}/xbox_draw_table.hlsli"
    "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli"
    "${SHADER_SRC_DIR}/xbox_gaussian.hlsli"
    "${SHADER_SRC_DIR}/microfacet.hlsli"
    "${SHADER_SRC_DIR}/projector_volume.hlsli"
    "${SHADER_SRC_DIR}/srgb.hlsli"
)

# Vertex shaders
compile_shader(fxaa                  vert "${SHADER_SRC_DIR}/fxaa.vert.hlsl"              PROFILE vs_6_0)
compile_shader(ssr_composite         vert "${SHADER_SRC_DIR}/ssr_composite.vert.hlsl"     PROFILE vs_6_0 DEPENDS "${SHADER_SRC_DIR}/fxaa.vert.hlsl")
compile_shader(xbox_clear            vert "${SHADER_SRC_DIR}/xbox_clear.vert.hlsl"        PROFILE vs_6_0)
compile_shader(xbox_screen           vert "${SHADER_SRC_DIR}/xbox_screen.vert.hlsl"       PROFILE vs_6_0)
compile_shader(xbox_replay_depth     vert "${SHADER_SRC_DIR}/xbox_replay_depth.vert.hlsl" PROFILE vs_6_0 DEPENDS "${SHADER_SRC_DIR}/xbox_screen.vert.hlsl")
compile_shader(xbox_shadow_depth     vert "${SHADER_SRC_DIR}/xbox_shadow_depth.vert.hlsl" PROFILE vs_6_0)
compile_shader(xbox_shadow_depth_alpha vert "${SHADER_SRC_DIR}/xbox_shadow_depth.vert.hlsl" PROFILE vs_6_0 DEFINES XBOX_SHADOW_ALPHA=1)
compile_shader(xbox_wheel_mask       vert "${SHADER_SRC_DIR}/xbox_wheel_mask.vert.hlsl"   PROFILE vs_6_0 DEPENDS "${SHADER_SRC_DIR}/xbox_fixed_position.hlsli")

compile_shader(xbox_textured         vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_color            vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_PACKED_COLOR=1 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_normal           vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_PACKED_NORMAL=1 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_texture_table    vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_TEXTURE_TABLE=1 XBOX_PACKED_COLOR=1 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_unpacked_table   vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_TEXTURE_TABLE=1 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_normal_table     vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_PACKED_NORMAL=1 XBOX_TEXTURE_TABLE=1 DEPENDS ${XBOX_VS_DEPS})
compile_shader(xbox_static_table     vert "${SHADER_SRC_DIR}/xbox_textured.vert.hlsl"     PROFILE vs_6_0 DEFINES XBOX_PACKED_STATIC=1 XBOX_TEXTURE_TABLE=1 DEPENDS ${XBOX_VS_DEPS})

# Xbox combiner & material fragment shader variants
set(XBOX_FRAGMENT_VARIANTS
    xbox_reflections_baseline
    xbox_projector_only
    xbox_projector
    xbox_projector_detail
    xbox_dual_projector
    xbox_dual_projector_detail
    xbox_track_textured
    xbox_track_diffuse
    xbox_textured_three_cubes
    xbox_textured_three_planar
    xbox_four_tap
    xbox_planar_pair
    xbox_planar_reflections
    xbox_triple_cube
    xbox_texture_mix
    xbox_single_cube
    xbox_single_reflection
    xbox_masked_reflections
    xbox_blended_base_cube
    xbox_detail_reflections
    xbox_cube_pair
    xbox_reflections
    xbox_diffuse
)
compile_shader(xbox_textured     frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_textured_vel frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_textured_ao  frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_PBR_SPEC_OUT=1 DEPENDS ${XBOX_FS_DEPS})
foreach(VARIANT ${XBOX_FRAGMENT_VARIANTS})
    string(TOUPPER "${VARIANT}" DEFINE_NAME)
    compile_shader(${VARIANT} frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES "${DEFINE_NAME}=1" DEPENDS ${XBOX_FS_DEPS})
    if(NOT "${VARIANT}" STREQUAL "xbox_reflections_baseline")
        compile_shader(${VARIANT}_vel frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES "${DEFINE_NAME}=1" XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
        compile_shader(${VARIANT}_ao  frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES "${DEFINE_NAME}=1" XBOX_PBR_SPEC_OUT=1 DEPENDS ${XBOX_FS_DEPS})
    endif()
endforeach()

compile_shader(xbox_texture_table                frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TEXTURE_TABLE=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_texture_table_vel            frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TEXTURE_TABLE=1 XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table          frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table_opaque   frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table_vel      frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table_vel_opaque frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 XBOX_VELOCITY_OUT=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table_ao       frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 XBOX_PBR_SPEC_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_track_texture_table_ao_opaque frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_TRACK_TEXTURED=1 XBOX_TEXTURE_TABLE=1 XBOX_PBR_SPEC_OUT=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table            frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table_opaque     frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table_vel        frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table_vel_opaque frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_VELOCITY_OUT=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table_ao         frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_PBR_SPEC_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_reflections_table_ao_opaque  frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_PBR_SPEC_OUT=1 XBOX_OPAQUE_EARLY_Z=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_masked_reflections_table     frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_MASKED_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_masked_reflections_table_vel frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_MASKED_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_VELOCITY_OUT=1 DEPENDS ${XBOX_FS_DEPS})
compile_shader(xbox_masked_reflections_table_ao  frag "${SHADER_SRC_DIR}/xbox_textured.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_MASKED_REFLECTIONS=1 XBOX_REFLECTION_TABLE=1 XBOX_PBR_SPEC_OUT=1 DEPENDS ${XBOX_FS_DEPS})

# Core Xbox render-pass fragment shaders
compile_shader(xbox_clear            frag "${SHADER_SRC_DIR}/xbox_clear.frag.hlsl"        PROFILE ps_6_0)
compile_shader(xbox_screen           frag "${SHADER_SRC_DIR}/xbox_screen.frag.hlsl"       PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/xbox_gaussian.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_replay_depth     frag "${SHADER_SRC_DIR}/xbox_replay_depth.frag.hlsl" PROFILE ps_6_0)
compile_shader(xbox_shadow_depth     frag "${SHADER_SRC_DIR}/xbox_shadow_depth.frag.hlsl" PROFILE ps_6_0)
compile_shader(xbox_shadow_depth_alpha frag "${SHADER_SRC_DIR}/xbox_shadow_depth.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_SHADOW_ALPHA=1)
compile_shader(xbox_wheel_mask       frag "${SHADER_SRC_DIR}/xbox_wheel_mask.frag.hlsl"   PROFILE ps_6_0)
compile_shader(xbox_hud_limit        frag "${SHADER_SRC_DIR}/xbox_hud_limit.frag.hlsl"    PROFILE ps_6_0)
compile_shader(xbox_copy             frag "${SHADER_SRC_DIR}/xbox_copy.frag.hlsl"         PROFILE ps_6_0)
compile_shader(xbox_mirror_resolve   frag "${SHADER_SRC_DIR}/xbox_mirror_resolve.frag.hlsl" PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_copy_depth       frag "${SHADER_SRC_DIR}/xbox_copy_depth.frag.hlsl"     PROFILE ps_6_0)
compile_shader(xbox_scene_depth      frag "${SHADER_SRC_DIR}/xbox_scene_depth.frag.hlsl"  PROFILE ps_6_0)
compile_shader(xbox_camera_velocity  frag "${SHADER_SRC_DIR}/xbox_camera_velocity.frag.hlsl" PROFILE ps_6_0)
compile_shader(xbox_visible_reflection frag "${SHADER_SRC_DIR}/xbox_visible_reflection.frag.hlsl" PROFILE ps_6_0)

# Post-processing, lighting, AO, RTGI, SSR, shafts, bloom, exposure, tone mapping, AA
compile_shader(xbox_temporal_prepare frag "${SHADER_SRC_DIR}/xbox_temporal_prepare.frag.hlsl" PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_rr_guides        frag "${SHADER_SRC_DIR}/xbox_rr_guides.frag.hlsl"        PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_temporal_output  frag "${SHADER_SRC_DIR}/xbox_temporal_output.frag.hlsl"  PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_fg_prepare       frag "${SHADER_SRC_DIR}/xbox_fg_prepare.frag.hlsl"       PROFILE ps_6_0)
compile_shader(xbox_hdr10_output     frag "${SHADER_SRC_DIR}/xbox_hdr10_output.frag.hlsl"     PROFILE ps_6_0)
compile_shader(xbox_fg_hud           frag "${SHADER_SRC_DIR}/xbox_fg_hud.frag.hlsl"           PROFILE ps_6_0)
compile_shader(xbox_ao_geometry      frag "${SHADER_SRC_DIR}/xbox_ao_geometry.frag.hlsl"  PROFILE ps_6_0)
compile_shader(xbox_ao_apply         frag "${SHADER_SRC_DIR}/xbox_ao_apply.frag.hlsl"     PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli" "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli")
compile_shader(xbox_contact_apply    frag "${SHADER_SRC_DIR}/xbox_ao_apply.frag.hlsl"     PROFILE ps_6_0 DEFINES XBOX_CONTACT_SHADOWS=1 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli" "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli")
compile_shader(xbox_rtgi_apply       frag "${SHADER_SRC_DIR}/xbox_rtgi_apply.frag.hlsl"   PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_headlights_apply frag "${SHADER_SRC_DIR}/xbox_headlights_apply.frag.hlsl" PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli" "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli")
compile_shader(xbox_ssr_apply        frag "${SHADER_SRC_DIR}/xbox_ssr_apply.frag.hlsl"    PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(ssr_composite         frag "${SHADER_SRC_DIR}/ssr_composite.frag.hlsl"     PROFILE ps_6_0)
compile_shader(xbox_shafts_trace     frag "${SHADER_SRC_DIR}/xbox_shafts_trace.frag.hlsl" PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/xbox_shafts.hlsli")
compile_shader(xbox_shafts_apply     frag "${SHADER_SRC_DIR}/volumetric_composite.frag.hlsl" PROFILE ps_6_0 DEFINES XBOX_SHAFTS=1 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli" "${SHADER_SRC_DIR}/xbox_shafts.hlsli" "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli")
compile_shader(motion_neighbor       frag "${SHADER_SRC_DIR}/motion_neighbor.frag.hlsl"   PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/motion_blur.hlsli")
compile_shader(xbox_camera_blur      frag "${SHADER_SRC_DIR}/motion_blur.frag.hlsl"       PROFILE ps_6_0 DEFINES XBOX_CAMERA_MOTION=1 DEPENDS "${SHADER_SRC_DIR}/motion_blur.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(dof_prefilter         frag "${SHADER_SRC_DIR}/dof_prefilter.frag.hlsl"     PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(dof_prefilter_far     frag "${SHADER_SRC_DIR}/dof_prefilter.frag.hlsl"     PROFILE ps_6_0 DEFINES DOF_FAR_ONLY=1 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(dof_dilate            frag "${SHADER_SRC_DIR}/dof_dilate.frag.hlsl"        PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli")
compile_shader(dof_bokeh             frag "${SHADER_SRC_DIR}/dof_bokeh.frag.hlsl"         PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli")
compile_shader(dof_bokeh_far         frag "${SHADER_SRC_DIR}/dof_bokeh.frag.hlsl"         PROFILE ps_6_0 DEFINES DOF_FAR_ONLY=1 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli")
compile_shader(dof_postfilter        frag "${SHADER_SRC_DIR}/dof_postfilter.frag.hlsl"    PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli")
compile_shader(dof_postfilter_far    frag "${SHADER_SRC_DIR}/dof_postfilter.frag.hlsl"    PROFILE ps_6_0 DEFINES DOF_FAR_ONLY=1 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli")
compile_shader(dof_composite         frag "${SHADER_SRC_DIR}/dof_composite.frag.hlsl"     PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/dof_common.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(exposure_percentile   frag "${SHADER_SRC_DIR}/exposure_percentile.frag.hlsl" PROFILE ps_6_0)
compile_shader(exposure_adapt        frag "${SHADER_SRC_DIR}/exposure_adapt.frag.hlsl"    PROFILE ps_6_0)
compile_shader(exposure_output       frag "${SHADER_SRC_DIR}/exposure_output.frag.hlsl"   PROFILE ps_6_0)
compile_shader(bloom_extract         frag "${SHADER_SRC_DIR}/bloom_extract.frag.hlsl"     PROFILE ps_6_0)
compile_shader(bloom_filter          frag "${SHADER_SRC_DIR}/bloom_filter.frag.hlsl"      PROFILE ps_6_0)
compile_shader(bloom_composite       frag "${SHADER_SRC_DIR}/bloom_composite.frag.hlsl"   PROFILE ps_6_0)
compile_shader(fxaa                  frag "${SHADER_SRC_DIR}/fxaa.frag.hlsl"              PROFILE ps_6_0)
compile_shader(gt7_output            frag "${SHADER_SRC_DIR}/gt7_output.frag.hlsl"        PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/gt7_tonemapping.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(gt7_cas_fused         comp "${SHADER_SRC_DIR}/gt7_cas_fused.comp.hlsl"     PROFILE cs_6_0 DEPENDS "${SHADER_SRC_DIR}/gt7_tonemapping.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli" GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f)
compile_shader(cas                   frag "${SHADER_SRC_DIR}/cas.frag.hlsl"               PROFILE ps_6_0 DEPENDS "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/ffx_a.h" "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/ffx_cas.h")
compile_shader(photo_grade           frag "${SHADER_SRC_DIR}/photo_grade.frag.hlsl"       PROFILE ps_6_0 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")

# Compute shaders
file(GLOB SSSR_HEADERS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/*.h")
set(CORTAO_HEADERS
    "${CMAKE_SOURCE_DIR}/third_party/cortao/CORTAOBase.h"
    "${CMAKE_SOURCE_DIR}/third_party/cortao/CORTAOPrepass.h"
    "${CMAKE_SOURCE_DIR}/third_party/cortao/CORTAOMainPass.h"
)
compile_shader(xbox_cortao_prepass      comp "${SHADER_SRC_DIR}/xbox_cortao_prepass.comp.hlsl"      PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=r32f u1=r32f DEPENDS ${CORTAO_HEADERS})
compile_shader(xbox_cortao_main         comp "${SHADER_SRC_DIR}/xbox_cortao_main.comp.hlsl"         PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f DEPENDS ${CORTAO_HEADERS})
compile_shader(xbox_cortao_temporal     comp "${SHADER_SRC_DIR}/xbox_cortao_temporal.comp.hlsl"     PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=rgba16f)
compile_shader(xbox_cortao_denoise      comp "${SHADER_SRC_DIR}/xbox_cortao_denoise.comp.hlsl"      PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f)
compile_shader(xbox_cortao_denoise_final comp "${SHADER_SRC_DIR}/xbox_cortao_denoise.comp.hlsl"     PROFILE cs_6_0 DEFINES CORTAO_DENOISE_FINAL=1 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f)
compile_shader(screen_space_shadows     comp "${SHADER_SRC_DIR}/screen_space_shadows.comp.hlsl"     PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 DEPENDS "${SHADER_SRC_DIR}/bend_sss_gpu.hlsl")
compile_shader(xbox_sky_ibl             comp "${SHADER_SRC_DIR}/xbox_sky_ibl.comp.hlsl"             PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(xbox_ibl_prefilter       comp "${SHADER_SRC_DIR}/xbox_ibl_prefilter.comp.hlsl"       PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=rgba16f u2=rgba16f u3=rgba16f u4=rgba16f u5=rgba16f DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli" "${SHADER_SRC_DIR}/xbox_stage_ibl.hlsli")
compile_shader(exposure_histogram       comp "${SHADER_SRC_DIR}/exposure_histogram.comp.hlsl"       PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1)
compile_shader(exposure_histogram_clear comp "${SHADER_SRC_DIR}/exposure_histogram_clear.comp.hlsl" PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1)
compile_shader(xbox_visibility          comp "${SHADER_SRC_DIR}/xbox_visibility.comp.hlsl"          PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 DEPENDS "${SHADER_SRC_DIR}/xbox_visibility_sum.hlsli")
compile_shader(xbox_visibility_total    comp "${SHADER_SRC_DIR}/xbox_visibility_total.comp.hlsl"    PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 DEPENDS "${SHADER_SRC_DIR}/xbox_visibility_sum.hlsli")
compile_shader(xbox_ssr_prepare         comp "${SHADER_SRC_DIR}/xbox_ssr_prepare.comp.hlsl"         PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u1=rgba16f u2=rgba16f u3=rgba16f DEPENDS "${SHADER_SRC_DIR}/srgb.hlsli")
compile_shader(motion_tile              comp "${SHADER_SRC_DIR}/motion_tile.comp.hlsl"              PROFILE cs_6_0 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rg16f)
compile_shader(ssr_depth                comp "${SHADER_SRC_DIR}/ssr_depth.comp.hlsl"                PROFILE cs_6_0 DXC_EXTRA -HV 2018 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=r32f u1=r32f u2=r32f u3=r32f u4=r32f u5=r32f DEPENDS "${SHADER_SRC_DIR}/ssr_common.hlsli" ${SSSR_HEADERS})
compile_shader(ssr_intersect            comp "${SHADER_SRC_DIR}/ssr_intersect.comp.hlsl"            PROFILE cs_6_0 DXC_EXTRA -HV 2018 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=r16f DEPENDS "${SHADER_SRC_DIR}/ssr_common.hlsli" ${SSSR_HEADERS})
compile_shader(ssr_reproject            comp "${SHADER_SRC_DIR}/ssr_reproject.comp.hlsl"            PROFILE cs_6_0 DXC_EXTRA -HV 2018 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=rgba16f u2=r16f u3=r16f DEPENDS "${SHADER_SRC_DIR}/ssr_common.hlsli" ${SSSR_HEADERS})
compile_shader(ssr_prefilter            comp "${SHADER_SRC_DIR}/ssr_prefilter.comp.hlsl"            PROFILE cs_6_0 DXC_EXTRA -HV 2018 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=r16f DEPENDS "${SHADER_SRC_DIR}/ssr_common.hlsli" ${SSSR_HEADERS})
compile_shader(ssr_temporal             comp "${SHADER_SRC_DIR}/ssr_temporal.comp.hlsl"             PROFILE cs_6_0 DXC_EXTRA -HV 2018 GLSL_EXTRA --target-env vulkan1.1 SPV_FORMATS u0=rgba16f u1=r16f DEPENDS "${SHADER_SRC_DIR}/ssr_common.hlsli" ${SSSR_HEADERS})

# DXR 1.1 Aether GI compute shaders (SM 6.5 DXIL, Windows D3D12 only)
if(WIN32)
    function(compile_rt_compute_shader OUTPUT_NAME SOURCE_FILE)
        cmake_parse_arguments(ARG "" "" "DEPENDS" ${ARGN})
        set(OUT_BASE "${SHADER_OUT_DIR}/${OUTPUT_NAME}.comp")
        shader_outputs("${OUT_BASE}")
        set(COMPILED_SHADERS ${COMPILED_SHADERS} ${shader_files} PARENT_SCOPE)
        if(shader_cached)
            return()
        endif()
        add_custom_command(
            OUTPUT ${shader_files}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_OUT_DIR}"
            COMMAND "${DXC_EXECUTABLE}" -T cs_6_5 -E main -O3 -Fo "${OUT_BASE}.dxil" "${SOURCE_FILE}"
            COMMAND "${DXC_EXECUTABLE}" -spirv -fspv-target-env=vulkan1.2 -T cs_6_5 -E main -O3 -Fo "${OUT_BASE}.spv" "${SOURCE_FILE}"
            DEPENDS "${SOURCE_FILE}" ${ARG_DEPENDS}
            VERBATIM
        )
    endfunction()

    set(SPARTAN_DIR "${SHADER_SRC_DIR}/spartan")
    set(RTGI_DEPS "${SHADER_SRC_DIR}/rtgi_common.hlsli" "${SHADER_SRC_DIR}/srgb.hlsli"
        "${SPARTAN_DIR}/common_hash.hlsl" "${SPARTAN_DIR}/common_radiance_cache.hlsl" "${SPARTAN_DIR}/rt_gi_common.hlsl" "${SPARTAN_DIR}/surface.hlsli")
    foreach(PASS probe_place probe_trace probe_filter integrate temporal denoise)
        compile_rt_compute_shader(rt_gi_${PASS} "${SPARTAN_DIR}/rt_gi_${PASS}.hlsl"
            DEPENDS ${RTGI_DEPS} "${SPARTAN_DIR}/bindings.hlsli")
    endforeach()
    compile_rt_compute_shader(rtgi_mesh "${SHADER_SRC_DIR}/rtgi_mesh.comp.hlsl" DEPENDS ${RTGI_DEPS})
    compile_rt_compute_shader(rtgi_reflect "${SHADER_SRC_DIR}/rtgi_reflect.comp.hlsl" DEPENDS ${RTGI_DEPS})
endif()

add_custom_target(compiled_shaders DEPENDS ${COMPILED_SHADERS})
add_dependencies(sega_gt_online compiled_shaders)

# Write the exact shader manifest so stale build-directory shaders are never embedded.
string(REPLACE ";" "\n" SHADER_MANIFEST_CONTENT "${COMPILED_SHADERS}")
set(SHADER_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/shader_manifest.txt")
file(WRITE "${SHADER_MANIFEST}" "${SHADER_MANIFEST_CONTENT}\n")

if(WIN32)
    include(tools/fetch-dlss.cmake)
    include(tools/fetch-fsr.cmake)
    include(tools/fetch-xess.cmake)
    include(tools/fetch-streamline.cmake)

    enable_language(RC)

    # Ship a single game binary. The player can extract a standalone --play helper on demand.
    add_executable(direct_play WIN32 src/app/windows/direct_play.cpp src/app/windows/direct_play.rc)
    target_include_directories(direct_play PRIVATE src/app/windows)
    set_target_properties(direct_play PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/helpers")
    add_dependencies(sega_gt_online direct_play)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/direct_play_embed.rc"
        CONTENT "103 RCDATA \"$<TARGET_FILE:direct_play>\"\n")
    target_sources(sega_gt_online PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/direct_play_embed.rc")

    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/runtime.bundle" "${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle.rc"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/bundle_runtime.py" "${CMAKE_CURRENT_BINARY_DIR}" "${SHADER_MANIFEST}"
        DEPENDS
            ${COMPILED_SHADERS}
            "${SHADER_MANIFEST}"
            "${CMAKE_SOURCE_DIR}/tools/bundle_runtime.py"
            "${CMAKE_SOURCE_DIR}/.local/SDL3-3.4.16/bin/SDL3.dll"
            "${FSR_RUNTIME}" "${FSR_SDK_ROOT}/docs/license.md"
            "${FSR_FG_RUNTIME}"
            "${XESS_SDK_ROOT}/bin/libxess.dll" "${XESS_SDK_ROOT}/LICENSE.txt"
            "${XESS_SDK_ROOT}/bin/libxess_fg.dll" "${XESS_SDK_ROOT}/bin/libxell.dll"
            ${STREAMLINE_RUNTIME} "${STREAMLINE_SDK_ROOT}/license.txt"
            "${DLSS_SDK_ROOT}/lib/Windows_x86_64/rel/nvngx_dlss.dll" "${DLSS_SDK_ROOT}/lib/Windows_x86_64/rel/nvngx_dlssd.dll" "${DLSS_SDK_ROOT}/LICENSE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/LICENSE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/NOTICE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/blue_noise.bin"
            "${CMAKE_SOURCE_DIR}/third_party/bend/LICENSE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/bend/NOTICE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/spartan/LICENSE.md"
            "${CMAKE_SOURCE_DIR}/src/render/shaders/spartan/license.md"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/LICENSE"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/occluder_lut_24x24x16_16_rays.bin"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/bent_normal_lut_16_rays.bin"
        VERBATIM
    )
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle.rc" PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/runtime.bundle")
    target_sources(sega_gt_online PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle.rc"
        src/app/windows/app.rc
    )
    target_include_directories(sega_gt_online PRIVATE
        src/app/windows
        "${DLSS_SDK_ROOT}/include"
    )
    target_include_directories(sega_gt_online SYSTEM PRIVATE
        "${XESS_SDK_ROOT}/inc"
        "${STREAMLINE_SDK_ROOT}/include"
        "${FSR_SDK_ROOT}/Kits/FidelityFX/api/include"
        "${FSR_SDK_ROOT}/Kits/FidelityFX/upscalers/include"
        "${FSR_SDK_ROOT}/Kits/FidelityFX/framegeneration/include"
    )
    target_link_libraries(sega_gt_online PRIVATE
        delayimp dbghelp bcrypt user32 comdlg32 dwrite gdi32 ws2_32 iphlpapi winhttp uxtheme dwmapi comctl32 shell32 ole32
        "$<$<CONFIG:Debug>:${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib>"
        "$<$<NOT:$<CONFIG:Debug>>:${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib>"
        dxgi d3d12
    )
else()
    enable_language(ASM)
    find_package(ZLIB REQUIRED)
    find_package(Freetype REQUIRED)
    find_package(Threads REQUIRED)

    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/runtime.bundle" "${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle_embed.S"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/bundle_runtime.py" "${CMAKE_CURRENT_BINARY_DIR}" "${SHADER_MANIFEST}"
        DEPENDS
            ${COMPILED_SHADERS}
            "${SHADER_MANIFEST}"
            "${CMAKE_SOURCE_DIR}/tools/bundle_runtime.py"
            "${CMAKE_SOURCE_DIR}/third_party/fidelityfx/blue_noise.bin"
            "${CMAKE_SOURCE_DIR}/third_party/bend/LICENSE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/bend/NOTICE.txt"
            "${CMAKE_SOURCE_DIR}/third_party/spartan/LICENSE.md"
            "${CMAKE_SOURCE_DIR}/src/render/shaders/spartan/license.md"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/LICENSE"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/occluder_lut_24x24x16_16_rays.bin"
            "${CMAKE_SOURCE_DIR}/third_party/cortao/bent_normal_lut_16_rays.bin"
        VERBATIM
    )
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle_embed.S" PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/runtime.bundle")
    target_sources(sega_gt_online PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/runtime_bundle_embed.S"
    )
    target_link_libraries(sega_gt_online PRIVATE
        ZLIB::ZLIB Freetype::Freetype Threads::Threads dl m
    )
endif()

if(SGT_PUBLISH)
    add_custom_target(publish_layout ALL
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/publish_layout.py" "${CMAKE_BINARY_DIR}" "$<CONFIG>"
        DEPENDS sega_gt_online
        VERBATIM
    )
    add_custom_command(TARGET sega_gt_online POST_BUILD
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/publish_layout.py" "${CMAKE_BINARY_DIR}" "$<CONFIG>"
        VERBATIM
    )
    set_property(TARGET sega_gt_online PROPERTY VS_DEBUGGER_COMMAND "${CMAKE_SOURCE_DIR}/../binaries/sega_gt_online.exe")
    set_property(TARGET sega_gt_online PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/../binaries")
endif()
