#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
LOCAL_DIR="${PROJECT_ROOT}/.local"
ARCHIVE="${LOCAL_DIR}/SDL-release-3.4.16.zip"
SOURCE="${LOCAL_DIR}/SDL-release-3.4.16"
BUILD="${LOCAL_DIR}/sdl-gpu-build-linux"
INSTALL="${LOCAL_DIR}/SDL3-3.4.16-linux"
PYTHON="${PYTHON:-python3}"

mkdir -p "${LOCAL_DIR}"

if [[ ! -f "${ARCHIVE}" ]]; then
    curl -fsSL -o "${ARCHIVE}" "https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.16.zip"
fi

EXPECTED_SHA="547af2e721e8fc1a60f17acbb01cf6b65a6fa2022d885746b776e2d867adc2b1"
ACTUAL_SHA="$(sha256sum "${ARCHIVE}" | awk '{print $1}')"
if [[ "${ACTUAL_SHA}" != "${EXPECTED_SHA}" ]]; then
    echo "Unexpected SDL source archive fingerprint: ${ACTUAL_SHA}" >&2
    exit 1
fi

if [[ ! -d "${SOURCE}" ]]; then
    "${PYTHON}" -c "import zipfile, sys; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "${ARCHIVE}" "${LOCAL_DIR}"
fi

# Apply all SDL3 patches (D3D12 sources are unused on Linux, Vulkan/common sources are patched identically).
for patch in \
    patch_sdl_timing.py \
    patch_sdl_hdr.py \
    patch_sdl_live_display.py \
    patch_sdl_dlss.py \
    patch_sdl_descriptors.py \
    patch_sdl_tracking.py \
    patch_sdl_audio.py \
    patch_sdl_frame_generation.py; do
    "${PYTHON}" "${SCRIPT_DIR}/${patch}" "${SOURCE}"
done

cmake --fresh -S "${SOURCE}" -B "${BUILD}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DSDL_TESTS=OFF \
    -DSDL_TEST_LIBRARY=OFF \
    -DSDL_SHARED=OFF \
    -DSDL_STATIC=ON \
    -DSDL_VULKAN=ON \
    -DSDL_GPU=ON \
    -DSDL_X11=ON \
    -DSDL_WAYLAND=ON \
    -DSDL_PIPEWIRE=ON \
    -DSDL_PULSEAUDIO=ON \
    -DSDL_ALSA=ON \
    -DSDL_HIDAPI=ON \
    -DSDL_HIDAPI_LIBUSB=OFF \
    "-DCMAKE_INSTALL_PREFIX=${INSTALL}"

cmake --build "${BUILD}" --parallel "$(nproc)"
cmake --install "${BUILD}"
