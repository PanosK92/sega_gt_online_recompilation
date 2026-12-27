# Pinned official NVIDIA Streamline SDK for DLSS Frame Generation; cached outside tracked source.
# The signed runtime files only ship in the release archive, so extract just what the game uses.
set(STREAMLINE_SDK_ROOT "${CMAKE_SOURCE_DIR}/.local/streamline-sdk")
set(STREAMLINE_FILES
    "bin/nvngx_dlssg.dll" "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"
    "bin/sl.common.dll" "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75"
    "bin/sl.dlss_g.dll" "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f"
    "bin/sl.interposer.dll" "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf"
    "bin/sl.pcl.dll" "5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770"
    "bin/sl.reflex.dll" "443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122")
set(STREAMLINE_RUNTIME)
set(streamline_ready TRUE)
foreach(required "include/sl.h" "license.txt" "3rd-party-licenses.md" "bin/reflex.license.txt" "bin/nvngx_dlss.license.txt")
    if(NOT EXISTS "${STREAMLINE_SDK_ROOT}/${required}")
        set(streamline_ready FALSE)
    endif()
endforeach()
list(LENGTH STREAMLINE_FILES streamline_count)
math(EXPR streamline_last "${streamline_count} - 1")
foreach(index RANGE 0 ${streamline_last} 2)
    math(EXPR hash_index "${index} + 1")
    list(GET STREAMLINE_FILES ${index} relative)
    list(GET STREAMLINE_FILES ${hash_index} expected)
    list(APPEND STREAMLINE_RUNTIME "${STREAMLINE_SDK_ROOT}/${relative}")
    set(actual "")
    if(EXISTS "${STREAMLINE_SDK_ROOT}/${relative}")
        file(SHA256 "${STREAMLINE_SDK_ROOT}/${relative}" actual)
    endif()
    if(NOT actual STREQUAL expected)
        set(streamline_ready FALSE)
    endif()
endforeach()
if(NOT streamline_ready)
    set(streamline_archive "${STREAMLINE_SDK_ROOT}/streamline.zip")
    set(streamline_unpacked "${STREAMLINE_SDK_ROOT}/unpacked")
    file(MAKE_DIRECTORY "${STREAMLINE_SDK_ROOT}/bin")
    message(STATUS "Downloading NVIDIA Streamline 2.14.16 (276 MB)")
    file(DOWNLOAD "https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip"
        "${streamline_archive}" EXPECTED_HASH "SHA256=32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b" TLS_VERIFY ON)
    file(ARCHIVE_EXTRACT INPUT "${streamline_archive}" DESTINATION "${streamline_unpacked}"
        PATTERNS "include/*" "bin/x64/*" "license.txt" "3rd-party-licenses.md")
    file(COPY "${streamline_unpacked}/include" "${streamline_unpacked}/license.txt" "${streamline_unpacked}/3rd-party-licenses.md"
        DESTINATION "${STREAMLINE_SDK_ROOT}")
    foreach(name nvngx_dlssg.dll sl.common.dll sl.dlss_g.dll sl.interposer.dll sl.pcl.dll sl.reflex.dll reflex.license.txt nvngx_dlss.license.txt)
        file(COPY "${streamline_unpacked}/bin/x64/${name}" DESTINATION "${STREAMLINE_SDK_ROOT}/bin")
    endforeach()
    file(REMOVE_RECURSE "${streamline_unpacked}")
    file(REMOVE "${streamline_archive}")
endif()
