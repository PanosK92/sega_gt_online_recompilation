"""Verify US and Japanese loader metadata from unmodified retail XBEs. Pass --write to regenerate."""

import argparse
import hashlib
import struct
from collections import defaultdict
from pathlib import Path
from typing import NamedTuple


TABLES = Path(__file__).resolve().parents[1] / 'src/xbox'
EU = '612a55b9a7ed8e5c06490562f423dfafc19956ec4978be0a67d3c9dd18f0f237'
US = '5be11442d61efbea94b4e5cf19d44dcc7af4771203208fa2d7fe86a2a03ac7e4'
JP = '0dfc75333e053f7b506a8bbdab328fd836ab12fc680d02495d6ff2a99c91608e'

US_DELTAS = (0x18e0, 0x18c0, 0x18d0, 0x18b0, 0x18f0, 0x18c4, 0x10, -0x1900)
JP_DELTAS = (0x1d60, 0x1d40, 0x1d38, 0x1d20, 0x1d18, 0x1d70, 0x1d1c, 0x1d80, 0x1d54, 0x20, 0x10, -0x1d80)


class Section(NamedTuple):
    address: int
    size: int
    offset: int
    data: bytes
    name_offset: int


def word(data, i):
    return struct.unpack_from('<I', data, i)[0]


def read_xbe(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'Unexpected XBE revision in {path}')
    base = word(data, 0x104)
    sections = {}
    for i in range(word(data, 0x11c)):
        p = word(data, 0x120) - base + i * 56
        address, size, offset, length, name = struct.unpack_from('<IIIII', data, p + 4)
        key = data[name - base:data.index(b'\0', name - base)].decode()
        sections[key] = Section(address, size, offset, data[offset:offset + length], name - base)
    return data, sections


def prepare_data(raw, sections, output):
    # Reorder read-only tables at the boundaries where the two layouts diverge.
    # Destinations are relative to .rdata, sources are US file offsets.
    base = sections['.rdata'].offset
    pieces = [(0, base, 0x19bb0), (0x19bb0, base + 0x19c8c, 4),
              (0x19bb4, base + 0x19bb0, 0xdc), (0x19c90, base + 0x19c90, 0x58c),
              (0x1a21c, base + 0x1a238, 0x24c), (0x1a468, base + 0x1a488, 0x34d4),
              (0x1d93c, base + 0x1d96c, 0x311c), (0x20a58, base + 0x20a8c, 4),
              (0x20a60, base + 0x20a90, 0x5a40), (0x264d0, base + 0x264e0, 0x126f4)]
    for i, key in enumerate(('langus', 'langit', 'langsp', 'langfr', 'langdu', 'langjp')):
        pieces.append((0x264a0 + 8 * i, sections[key].name_offset, 7))
    rdata = bytearray(0x38bc4)
    output.append('constexpr DataCopy rdata_pieces[] =\n{')
    for dest, src, length in sorted(pieces):
        rdata[dest:dest + length] = raw[src:src + length]
        output.append(f'    {{{dest:#07x}, {src:#08x}, {length:#07x}}},')
    output.append('};\n')
    return rdata


def sdk_fields(us, eu, deltas):
    # SDK operands can start at any byte. A -0x1900 displacement leaves
    # its first byte unchanged, so its first visible difference is at +1.
    i = 0
    while i + 4 <= len(eu):
        if us[i] == eu[i]:
            i += 1
            continue
        delta = word(eu, i) - word(us, i)
        if delta == -0x19:
            i -= 1
            delta = -0x1900
        if delta not in deltas:
            raise ValueError(f'Unexpected SDK relocation at {i:#x}')
        yield i, delta
        i += 4


def data_fields(us, eu):
    for i in range(0, len(eu) - 3, 4):
        delta = word(eu, i) - word(us, i)
        if delta == 0x18e00000 and 0x1d6c58 <= i <= 0x1d6e5c:
            # Four packed records with unaligned pointers.
            yield i + 2, 0x18e0
        elif delta:
            yield i, delta


def check_target(sections, name, data, offset, relative):
    target = word(data, offset)
    if relative:
        if data[offset - 1] not in (0xe8, 0xe9):
            raise ValueError(f'Expected relative call or jump at {name}+{offset:#x}')
        target = (sections[name].address + offset + 4 + target) & 0xffffffff
    if not any(s.address <= target < s.address + s.size for s in sections.values()):
        raise ValueError(f'Unmapped target {target:#x} at {name}+{offset:#x}')


def group_fields(raw, fields, step):
    # Combine fields with the same displacement while excluding unchanged
    # values and fields with other displacements in the intervening gaps.
    groups = defaultdict(list)
    for i, delta in fields:
        groups[delta, i % step].append((i, word(raw, i)))
    for (delta, _), items in groups.items():
        low = min(value for _, value in items)
        high = max(value for _, value in items)
        start = last = items[0][0]
        lo = hi = items[0][1]
        gaps = set()
        for i, value in items[1:]:
            for j in range(last + step, i, step):
                other = word(raw, j)
                if low <= other <= high:
                    gaps.add(other)
            if any(min(lo, value) <= other <= max(hi, value) for other in gaps):
                yield start, last, lo, hi, delta
                start = i
                lo = hi = value
                gaps.clear()
            else:
                lo, hi = min(lo, value), max(hi, value)
            last = i
        yield start, last, lo, hi, delta


def generate_us(eu_path, us_path):
    _, europe = read_xbe(eu_path, EU)
    raw, america = read_xbe(us_path, US)
    lines = ['// Generated by tools/region_data.py from the supported retail layouts.']
    rdata = prepare_data(raw, america, lines)
    lines.append('constexpr Relocation relocations[] =\n{')
    for index, (name, section) in enumerate(america.items()):
        offset = section.offset
        us = rdata if name == '.rdata' else section.data
        eu = europe[name].data
        if name == '.text' or eu == us:
            continue
        if name == '.data':
            # No corresponding US-only menu entry in the translated layout.
            us = bytearray(us)
            us[0x152dc8:0x152dcc] = bytes(4)
            # Leave the US controller defaults consumed by 0x98660 intact.
            eu = bytearray(eu)
            eu[0x1523b8:0x1523c0] = us[0x1523b8:0x1523c0]
        step = 1 if index <= 12 else 4
        fields = list(sdk_fields(us, eu, US_DELTAS) if step == 1 else data_fields(us, eu))
        for i, delta in fields:
            relative = step == 1 and delta in (0x10, -0x1900)
            check_target(america, name, us, i, relative)
            check_target(europe, name, eu, i, relative)
        lines.append('    // ' + name)
        actual = []
        result = bytearray(us)
        for start, end, lo, hi, delta in sorted(group_fields(us, fields, step)):
            lines.append(f'    {{{offset + start:#08x}, {offset + end:#08x}, '
                         f'{lo:#010x}, {hi:#010x}, {delta:#x}, {step}}},')
            for i in range(start, end + 1, step):
                value = word(us, i)
                if lo <= value <= hi:
                    actual.append((i, delta))
                    struct.pack_into('<I', result, i, (value + delta) & 0xffffffff)
        if sorted(actual) != sorted(fields) or result != eu:
            raise ValueError(f'Relocation mismatch in {name}')
    return '\n'.join(lines + ['};', ''])


def find_section(sections, value):
    return next((k for k, s in sections.items() if s.address <= value < s.address + s.size), None)


def copy_pieces(raw, target):
    # Express target as the longest runs already present in the player's executable.
    i = 0
    while i < len(target):
        length, source = 0, -1
        step = len(target) - i
        while step:
            if length + step <= len(target) - i:
                found = raw.find(target[i:i + length + step])
                if found >= 0:
                    length, source = length + step, found
                    continue
            step //= 2
        if not length:
            raise ValueError('European byte missing from the source executable')
        yield i, source, length
        i += length


def align_rdata(raw, japan, europe):
    # String pools have a different order and size. Everything between them
    # lines up once pointers into the same section are treated as equal.
    jp, eu, base = japan['.rdata'].data, europe['.rdata'].data, japan['.rdata'].offset
    known = {}

    def matches(i, j):
        a, b = word(jp, i), word(eu, j)
        if a == b:
            return True
        if (a, b) not in known:
            section = find_section(japan, a)
            known[a, b] = section is not None and section == find_section(europe, b)
        return known[a, b]

    def resume(i, j):
        for total in range(4, 0x800, 4):
            for skip in range(0, total + 4, 4):
                a, b = i + skip, j + total - skip
                if (a + 32 <= len(jp) and b + 32 <= len(eu) and all(matches(a + k, b + k) for k in range(0, 32, 4))
                        and sum(word(jp, a + k) != 0 for k in range(0, 32, 4)) > 2):
                    return a, b
        return len(jp), len(eu)

    i = j = 0
    pieces = []
    while j < len(eu):
        start = j
        while j + 4 <= len(eu) and i + 4 <= len(jp) and matches(i, j):
            i += 4
            j += 4
        if j > start:
            pieces.append((start, base + i - (j - start), j - start))
        if j < len(eu):
            next_i, next_j = resume(i, j)
            pieces += [(j + at, source, size) for at, source, size in copy_pieces(raw, eu[j:next_j])]
            i, j = next_i, next_j
    return pieces


def dealer_pieces(raw, japan, europe):
    # Dealer order, car names and their label indices differ between the releases.
    jp, eu, base = japan['.data'].data, europe['.data'].data, japan['.data'].offset
    spans = []
    for i in range(0, len(eu) - 3, 4):
        a, b = word(jp, i), word(eu, i)
        section = find_section(japan, a)
        if a == b or section is not None and section == find_section(europe, b):
            continue
        if spans and i - spans[-1][1] <= 8:
            spans[-1][1] = i + 4
        else:
            spans.append([i, i + 4])
    return [(base + start + at, source, size)
            for start, end in spans for at, source, size in copy_pieces(raw, eu[start:end])]


def generate_japan(eu_path, jp_path):
    _, europe = read_xbe(eu_path, EU)
    raw, japan = read_xbe(jp_path, JP)
    lines = ['// Generated by tools/region_data.py from the supported retail layouts.']
    rdata_base = japan['.rdata'].offset
    tables = (('rdata_pieces', align_rdata(raw, japan, europe)), ('data_pieces', dealer_pieces(raw, japan, europe)))
    moved = bytearray(raw)
    for name, pieces in tables:
        base = rdata_base if name == 'rdata_pieces' else 0
        lines.append(f'constexpr DataCopy {name}[] =\n{{')
        for dest, source, size in pieces:
            moved[base + dest:base + dest + size] = raw[source:source + size]
            lines.append(f'    {{{dest:#07x}, {source:#08x}, {size:#07x}}},')
        lines.append('};\n')
    lines.append('constexpr Relocation relocations[] =\n{')
    for index, (name, section) in enumerate(japan.items()):
        offset, eu = section.offset, europe[name].data
        jp = bytes(moved[offset:offset + len(eu)])
        if name == '.text' or eu == jp:
            continue
        step = 1 if index <= 12 else 4
        fields = list(sdk_fields(jp, eu, JP_DELTAS) if step == 1 else data_fields(jp, eu))
        lines.append('    // ' + name)
        actual = []
        result = bytearray(jp)
        for start, end, lo, hi, delta in sorted(group_fields(jp, fields, step)):
            lines.append(f'    {{{offset + start:#08x}, {offset + end:#08x}, '
                         f'{lo:#010x}, {hi:#010x}, {delta:#x}, {step}}},')
            for i in range(start, end + 1, step):
                value = word(jp, i)
                if lo <= value <= hi:
                    actual.append((i, delta))
                    struct.pack_into('<I', result, i, (value + delta) & 0xffffffff)
        if sorted(actual) != sorted(fields) or result != eu:
            raise ValueError(f'Relocation mismatch in {name}')
    return '\n'.join(lines + ['};', ''])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('eu_xbe', type=Path)
    parser.add_argument('--us', type=Path, help='US default.xbe')
    parser.add_argument('--jp', type=Path, help='Japanese default.xbe')
    parser.add_argument('--write', action='store_true')
    args = parser.parse_args()
    if not args.us and not args.jp:
        parser.error('supply --us, --jp or both')
    for path, generate, name in ((args.us, generate_us, 'us_data.inc'), (args.jp, generate_japan, 'jp_data.inc')):
        if not path:
            continue
        table = generate(args.eu_xbe, path)
        if args.write:
            (TABLES / name).write_text(table, encoding='ascii', newline='\n')
        elif (TABLES / name).read_text(encoding='ascii') != table:
            raise SystemExit(f'Stale {name}, rerun with --write')
        print(f'{name} verified.')


if __name__ == '__main__':
    main()
