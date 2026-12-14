# Release CI computes the key after compiler detection and disc verification.
# Keep the versioned host, original disc and generated C++ outside the cache.
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B -c "import capstone; print(capstone.__version__)"
    OUTPUT_VARIABLE capstone_version OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY)
set(inputs
    "${_actual_xbe_sha256};${Python3_VERSION};${capstone_version}"
    "${CMAKE_VERSION};${CMAKE_GENERATOR};${CMAKE_GENERATOR_PLATFORM}"
    "${CMAKE_CXX_COMPILER};${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}"
    "${CMAKE_CXX_COMPILER_ID};${CMAKE_CXX_COMPILER_VERSION};${CMAKE_CXX_COMPILER_TARGET}"
    "${CMAKE_SYSTEM_NAME};${CMAKE_SYSTEM_PROCESSOR};${CMAKE_SIZEOF_VOID_P}"
    "${CMAKE_VS_PLATFORM_TOOLSET};${CMAKE_VS_PLATFORM_TOOLSET_VERSION};${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}"
    "${CMAKE_MSVC_RUNTIME_LIBRARY};${CMAKE_CXX_FLAGS};${CMAKE_CXX_FLAGS_RELEASE}"
    "${CMAKE_STATIC_LINKER_FLAGS};${CMAKE_STATIC_LINKER_FLAGS_RELEASE}")
file(GLOB translator_files CONFIGURE_DEPENDS "${x86}/*.py" "${x86}/*.cpp" "${x86}/*.h")
foreach(input IN ITEMS ${translator_files} ${observed_seeds}
        "${CMAKE_CURRENT_LIST_FILE}" "${CMAKE_CURRENT_LIST_DIR}/xbox_game_code.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt" "${CMAKE_CURRENT_SOURCE_DIR}/${seed_file}"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/xbox/native_services.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/xbox/guest_stops.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/xbox/runtime.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/app/package_paths.h")
    file(SHA256 "${input}" digest)
    list(APPEND inputs "${input}=${digest}")
endforeach()
string(SHA256 translation_key "${inputs}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/translation-key.txt" "${translation_key}\n")

# Use a keyed directory so reconfiguration after any input change cannot
# silently select an earlier archive. MSVC's /Zi needs the matching PDB.
set(translation_dir "${CMAKE_CURRENT_BINARY_DIR}/translation-cache/${translation_key}")
set(translation_lib "${translation_dir}/${CMAKE_STATIC_LIBRARY_PREFIX}translated${CMAKE_STATIC_LIBRARY_SUFFIX}")
if(NOT SGT_CI_REUSE_TRANSLATION)
    return()
endif()
set(cache_files "${translation_lib}")
if(MSVC)
    list(APPEND cache_files "${translation_dir}/translated.pdb")
endif()
foreach(output IN LISTS cache_files)
    if(NOT EXISTS "${output}")
        return()
    endif()
    file(SIZE "${output}" size)
    if(size EQUAL 0)
        return()
    endif()
endforeach()
message(STATUS "Reusing compiled Xbox translation")
add_library(translated STATIC IMPORTED)
set_target_properties(translated PROPERTIES
    IMPORTED_CONFIGURATIONS Release
    IMPORTED_LOCATION_RELEASE "${translation_lib}")
