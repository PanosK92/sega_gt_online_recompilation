"""Extract and verify default.xbe from a European Sega GT Online Xbox ISO."""

import hashlib
from pathlib import Path
import struct
import sys

SECTOR_SIZE = 2048
DESCRIPTOR_OFFSET = 32 * SECTOR_SIZE
PARTITION_OFFSETS = (0, 0x18300000, 0x0FD90000, 0x02080000)
XBOX_MAGIC = b"MICROSOFT*XBOX*MEDIA"

EXPECTED_XBE_SIZE = 8065024
RETAIL_EU_SHA256 = "612a55b9a7ed8e5c06490562f423dfafc19956ec4978be0a67d3c9dd18f0f237"
CANONICAL_EU_SHA256 = "51ce274cdbf8c7b2d98df07f40daccfd140c867bebb436c1d68231b5380b31bd"
MEDIA_CHECK_OFFSET = 0x17BE46
MEDIA_CHECK_RETAIL = 0x7D
MEDIA_CHECK_PATCHED = 0xEB


def canonical_xbe_sha256(data: bytes) -> str:
    buf = bytearray(data)
    buf[0x0004:0x0104] = bytes(0x100)
    buf[0x0220:0x0228] = bytes(8)
    buf[0x0394:0x03A8] = bytes(20)
    if buf[MEDIA_CHECK_OFFSET] == MEDIA_CHECK_PATCHED:
        buf[MEDIA_CHECK_OFFSET] = MEDIA_CHECK_RETAIL
    return hashlib.sha256(buf).hexdigest()


def verify_xbe_bytes(data: bytes) -> tuple[bool, str]:
    raw_hash = hashlib.sha256(data).hexdigest()
    if len(data) != EXPECTED_XBE_SIZE:
        return False, f"unexpected size {len(data)} (expected {EXPECTED_XBE_SIZE})"
    if raw_hash == RETAIL_EU_SHA256:
        return True, raw_hash
    if data[MEDIA_CHECK_OFFSET] in (MEDIA_CHECK_RETAIL, MEDIA_CHECK_PATCHED):
        if canonical_xbe_sha256(data) == CANONICAL_EU_SHA256:
            return True, raw_hash
    return False, f"SHA-256 mismatch: {raw_hash}"


def extract_default_xbe(iso_path: Path) -> bytes:
    size = iso_path.stat().st_size
    with iso_path.open("rb") as f:
        partition_offset = None
        descriptor = b""
        for offset in PARTITION_OFFSETS:
            if offset + DESCRIPTOR_OFFSET + SECTOR_SIZE > size:
                continue
            f.seek(offset + DESCRIPTOR_OFFSET)
            block = f.read(SECTOR_SIZE)
            if len(block) == SECTOR_SIZE and block[:20] == XBOX_MAGIC and block[2028:2048] == XBOX_MAGIC:
                partition_offset = offset
                descriptor = block
                break
        if partition_offset is None:
            raise RuntimeError("No Xbox game partition found (select a standard .iso or .xiso.iso image).")

        root_sector, root_size = struct.unpack_from("<II", descriptor, 20)
        f.seek(partition_offset + root_sector * SECTOR_SIZE)
        tree = f.read(root_size)
        if len(tree) != root_size:
            raise RuntimeError("Truncated Xbox root directory table.")

        pending = [0]
        visited = set()
        while pending:
            off = pending.pop()
            if off in visited or off + 14 > len(tree):
                continue
            visited.add(off)
            left, right, sector, file_size, attrs, name_len = struct.unpack_from("<HHIIBB", tree, off)
            if left:
                pending.append(left * 4)
            if right:
                pending.append(right * 4)
            if name_len and off + 14 + name_len <= len(tree):
                name = tree[off + 14 : off + 14 + name_len].decode("ascii", errors="ignore")
                if name.lower() == "default.xbe" and not (attrs & 0x10):
                    f.seek(partition_offset + sector * SECTOR_SIZE)
                    data = f.read(file_size)
                    if len(data) != file_size:
                        raise RuntimeError("Truncated default.xbe in Xbox disc image.")
                    return data

    raise RuntimeError("default.xbe not found in Xbox disc root directory.")


def main() -> int:
    if len(sys.argv) < 2 or len(sys.argv) > 3:
        print(f"Usage: {Path(sys.argv[0]).name} <sega_gt_online_eu.iso> [output/default.xbe]", file=sys.stderr)
        print(f"       {Path(sys.argv[0]).name} --verify <path/to/default.xbe>", file=sys.stderr)
        return 2

    if sys.argv[1] == "--verify":
        if len(sys.argv) != 3:
            print("Expected path to default.xbe after --verify.", file=sys.stderr)
            return 2
        xbe_path = Path(sys.argv[2])
        if not xbe_path.is_file():
            print(f"File not found: {xbe_path}", file=sys.stderr)
            return 1
        ok, detail = verify_xbe_bytes(xbe_path.read_bytes())
        if not ok:
            print(f"Unsupported default.xbe ({detail}). Expected the European Sega GT Online retail XBE.", file=sys.stderr)
            return 1
        return 0

    iso_path = Path(sys.argv[1])
    if not iso_path.is_file():
        print(f"ISO not found: {iso_path}", file=sys.stderr)
        return 1

    repo_root = Path(__file__).resolve().parents[1]
    out_path = Path(sys.argv[2]) if len(sys.argv) == 3 else (repo_root / "original" / "default.xbe")

    data = extract_default_xbe(iso_path)
    ok, detail = verify_xbe_bytes(data)
    if not ok:
        print(f"Unsupported default.xbe ({detail}). Expected the European Sega GT Online Xbox ISO.", file=sys.stderr)
        return 1

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(data)
    print(f"Extracted verified European default.xbe ({len(data):,} bytes, SHA-256: {detail}) -> {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
