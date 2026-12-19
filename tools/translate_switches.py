"""Emit the inline switch dispatch used by Sega GT Online's shared x86 translation.

The translated indirect branches still read their destinations through guest memory.
A US disc has different code addresses, so compile the switch destinations as relative
branches and sparse case maps as runs. No guest instruction stream is needed at runtime.
"""

from itertools import groupby
from pathlib import Path
import re
import struct
import sys


def translate(image):
    def word(offset):
        return struct.unpack_from("<I", image, offset)[0]

    section = word(0x120) - word(0x104)
    base, _, offset, size = struct.unpack_from("<4I", image, section + 4)
    code = image[offset:offset + size]
    end = base + len(code)

    def references(pattern):
        for match in re.finditer(pattern, code):
            address = word(offset + match.end())
            if base <= address < end:
                yield address

    # jmp [index*4 + table] and movzx reg, byte ptr [index + selector].
    # Only a selector adjoining a destination table belongs to that switch.
    switches = set(references(rb"\xff\x24[\x85\x8d\x95\x9d\xad\xb5\xbd]"))
    selectors = set(references(rb"\x0f\xb6[\x80-\xbf]"))
    # The CRT's forward/backward copy tails use biased indices, including
    # negative indices into the end of an existing destination table.
    biased = {0x1f0b30: 0x1f0b34, 0x1f0c2c: 0x1f0c1c, 0x1f0cbc: 0x1f0cc0, 0x1f0d68: 0x1f0d4c}
    branches, cases = {}, {}
    for table in sorted(switches):
        start = biased.get(table, table)
        cursor = start
        while cursor + 4 <= end and cursor not in selectors:
            target = word(offset + cursor - base)
            if not base <= target < end:
                break
            branches[cursor] = target - cursor
            cursor += 4
        if cursor == start:
            raise ValueError(f"Empty switch at {table:#x}")
        if cursor in selectors:
            count = (cursor - start) // 4
            while cursor < end and cursor not in switches and code[cursor - base] < count:
                cases[cursor] = code[cursor - base]
                cursor += 1

    yield "constexpr Branch branches[] = {"
    for address, delta in sorted(branches.items()):
        yield f"    {{{address - base:#x}, {delta}}},"
    yield "};"
    yield "constexpr Selection selections[] = {"
    # Adjacent identical cases select one destination, even in large sparse switches.
    for _, run in groupby(enumerate(sorted(cases)), lambda pair: (pair[1] - pair[0], cases[pair[1]])):
        addresses = [address for _, address in run]
        yield f"    {{{addresses[0] - base:#x}, {len(addresses)}, {cases[addresses[0]]}}},"
    yield "};"


if __name__ == "__main__":
    source, output = map(Path, sys.argv[1:])
    output.write_text("\n".join(translate(source.read_bytes())) + "\n", encoding="ascii")
