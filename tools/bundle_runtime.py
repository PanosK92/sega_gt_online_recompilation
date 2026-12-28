"""Pack standalone runtime files, compiled shaders, and third-party notices into an embedded binary resource."""

import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

root = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1]).resolve()
shader_list = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
is_windows = sys.platform == "win32"

if shader_list is not None:
    shader_paths = [
        Path(line.strip())
        for line in shader_list.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
else:
    exts = (".dxil", ".spv") if is_windows else (".spv",)
    shader_paths = [
        p for p in (build / "shaders").iterdir() if p.suffix in exts
    ]

files = [("shaders/" + p.name, p) for p in shader_paths]

if is_windows:
    sdl_root = root / ".local/SDL3-3.4.16"
    sdl_license = sdl_root / "LICENSE.txt"
    if not sdl_license.is_file():
        sdl_license = sdl_root / "licenses/SDL3/LICENSE.txt"

    dlss = root / ".local/dlss-sdk"
    fsr = root / ".local/fsr-sdk"
    xess = root / ".local/xess-sdk"
    streamline = root / ".local/streamline-sdk"

    files += [
        ("SDL3.dll", sdl_root / "bin/SDL3.dll"),
        ("licenses/sdl/LICENSE.txt", sdl_license),
        ("nvngx_dlss.dll", dlss / "lib/Windows_x86_64/rel/nvngx_dlss.dll"),
        ("nvngx_dlssd.dll", dlss / "lib/Windows_x86_64/rel/nvngx_dlssd.dll"),
        ("licenses/nvidia-dlss/LICENSE.txt", dlss / "LICENSE.txt"),
        ("amd_fidelityfx_upscaler_dx12.dll", fsr / "amd_fidelityfx_upscaler_dx12.dll"),
        ("licenses/amd-fsr/LICENSE.md", fsr / "docs/license.md"),
        ("amd_fidelityfx_framegeneration_dx12.dll", fsr / "amd_fidelityfx_framegeneration_dx12.dll"),
        ("libxess.dll", xess / "bin/libxess.dll"),
        ("libxess_fg.dll", xess / "bin/libxess_fg.dll"),
        ("libxell.dll", xess / "bin/libxell.dll"),
        ("licenses/intel-xess/LICENSE.txt", xess / "LICENSE.txt"),
        ("licenses/nvidia-streamline/license.txt", streamline / "license.txt"),
        ("licenses/nvidia-streamline/3rd-party-licenses.md", streamline / "3rd-party-licenses.md"),
        ("licenses/nvidia-streamline/reflex.license.txt", streamline / "bin/reflex.license.txt"),
        ("licenses/nvidia-streamline/nvngx_dlss.license.txt", streamline / "bin/nvngx_dlss.license.txt"),
    ]
    files += [
        (name, streamline / "bin" / name)
        for name in ("nvngx_dlssg.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.interposer.dll", "sl.pcl.dll", "sl.reflex.dll")
    ]
else:
    sdl_license_candidates = [
        root / ".local/SDL3-3.4.16-linux/share/licenses/SDL3/LICENSE.txt",
        root / ".local/SDL3-3.4.16-linux/LICENSE.txt",
        root / ".local/SDL-release-3.4.16/LICENSE.txt",
    ]
    for cand in sdl_license_candidates:
        if cand.is_file():
            files.append(("licenses/sdl/LICENSE.txt", cand))
            break

files += [
    ("assets/sssr-blue-noise.bin", root / "third_party/fidelityfx/blue_noise.bin"),
    ("assets/cortao-occluder-lut.bin", root / "third_party/cortao/occluder_lut_24x24x16_16_rays.bin"),
    ("assets/cortao-bent-normal-lut.bin", root / "third_party/cortao/bent_normal_lut_16_rays.bin"),
    ("licenses/cortao/LICENSE", root / "third_party/cortao/LICENSE"),
    ("licenses/audio-decoders/LICENSE.txt", root / "third_party/audio_decoders/LICENSE.txt"),
    ("licenses/spartan/LICENSE.md", root / "third_party/spartan/LICENSE.md"),
    ("licenses/spartan/rtgi.md", root / "src/render/shaders/spartan/license.md"),
]
files += [
    ("licenses/bend/" + p.name, p)
    for p in (root / "third_party/bend").iterdir()
    if p.is_file()
]
files += [
    ("licenses/fidelityfx/" + p.name, p)
    for p in (root / "third_party/fidelityfx").iterdir()
    if p.suffix == ".txt"
]

bundle = build / "runtime.bundle"
digest = hashlib.sha256()
pending = None

try:
    with tempfile.NamedTemporaryFile(
        dir=build, prefix="runtime-", suffix=".pending", delete=False
    ) as output:
        pending = Path(output.name)
        output.write(b"SGTRUN02" + bytes(32) + struct.pack("<I", len(files)))
        for name, path in sorted(files):
            data = path.read_bytes()
            encoded = name.encode("utf-8")
            digest.update(encoded)
            digest.update(data)
            if not data:
                output.write(struct.pack("<III", len(encoded), 0, 0))
                output.write(encoded)
                continue
            compressed = zlib.compress(data, level=6)
            output.write(struct.pack("<III", len(encoded), len(data), len(compressed)))
            output.write(encoded)
            output.write(compressed)
        output.seek(8)
        output.write(digest.digest())
    os.replace(pending, bundle)
finally:
    if pending is not None:
        pending.unlink(missing_ok=True)

if is_windows:
    (build / "runtime_bundle.rc").write_text(
        '102 RCDATA "' + bundle.as_posix() + '"\n', encoding="utf-8"
    )
else:
    asm = (
        '.section .rodata\n'
        '.balign 16\n'
        '.global sgt_runtime_bundle_begin\n'
        'sgt_runtime_bundle_begin:\n'
        f'.incbin "{bundle.as_posix()}"\n'
        '.global sgt_runtime_bundle_end\n'
        'sgt_runtime_bundle_end:\n'
        '.section .note.GNU-stack,"",@progbits\n'
    )
    (build / "runtime_bundle_embed.S").write_text(asm, encoding="utf-8")

print(f"Embedded {len(files)} support files: {bundle.stat().st_size:,} bytes.")
