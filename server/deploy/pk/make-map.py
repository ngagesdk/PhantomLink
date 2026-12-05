#!/usr/bin/env python3
"""Generate a local schematic map manifest from a supported game executable."""
import argparse
import json
import os
import struct
import tempfile
from pathlib import Path

AREA_COUNT = 42
LINK_COUNT = 44
CODE_BASE = 0x10000000
AREA_TABLE = 0x10096338
LINK_TABLE = 0x100965D8


def make_map(executable, area_data=None):
    data = executable.read_bytes()
    if len(data) < 0x7c:
        raise ValueError('Executable is too short')
    def u32(offset):
        return struct.unpack_from('<I', data, offset)[0]
    if (u32(0x10), u32(0x08), u32(0x18), u32(0x4c)) != (0x434f5045, 0x101fd3dd, 0x19024f41, CODE_BASE):
        raise ValueError('Unsupported 6RAH.APP; expected uncompressed Pocket Kingdom v. 110804')
    code_size, code_offset = u32(0x30), u32(0x64)
    if code_offset > len(data) or code_size > len(data) - code_offset:
        raise ValueError('Invalid executable code section')

    def table(address, count, fields):
        offset = address - CODE_BASE
        size = count * fields * 4
        if offset < 0 or offset > code_size or size > code_size - offset:
            raise ValueError('Map table is outside the executable code section')
        return list(struct.iter_unpack('<' + 'i' * fields, data[code_offset + offset:code_offset + offset + size]))

    names = None
    if area_data is not None:
        raw = area_data.read_bytes()
        if len(raw) < (AREA_COUNT - 1) * 5 * 48 + 48:
            raise ValueError('area.dat is too short')
        names = []
        for i in range(AREA_COUNT):
            record = raw[i * 5 * 48:i * 5 * 48 + 48]
            units = struct.unpack('<24H', record)
            units = units[:next((j for j, c in enumerate(units) if c in (0, 0x1b)), len(units))]
            names.append(''.join(chr(c) if not 0xd800 <= c < 0xe000 else '?' for c in units))

    areas = []
    for i, (page, x, y, _cost) in enumerate(table(AREA_TABLE, AREA_COUNT, 4)):
        if not (0 <= page < 9 and 0 <= x < 528 and 0 <= y < 624 and page == x // 176 + 3 * (y // 208)):
            raise ValueError('Invalid map position for area %d' % i)
        areas.append({'id': i, 'page': page, 'x': x, 'y': y, 'name': names[i] if names and names[i] else 'Area %d' % i})
    links = []
    for a, b in table(LINK_TABLE, LINK_COUNT, 2):
        if not (0 <= a < AREA_COUNT and 0 <= b < AREA_COUNT and a != b):
            raise ValueError('Invalid map road: %d, %d' % (a, b))
        links.append([a, b])
    return {'version': 1, 'width': 528, 'height': 624, 'areas': areas, 'links': links}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path, help='path to the original 6RAH.APP')
    parser.add_argument('output', type=Path, help='map.json in the deployed pk_web_root')
    parser.add_argument('--area-data', type=Path, help='optional language-specific area.dat')
    args = parser.parse_args()
    try:
        inputs = [args.executable.resolve()]
        if args.area_data is not None:
            inputs.append(args.area_data.resolve())
        if args.output.resolve() in inputs:
            raise ValueError('Output must not replace a game data file')
        result = make_map(args.executable, args.area_data)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(mode='w', encoding='utf-8', dir=args.output.parent, delete=False) as file:
                temporary = Path(file.name)
                json.dump(result, file, ensure_ascii=True, separators=(',', ':'))
                file.write('\n')
            os.replace(temporary, args.output)
            temporary = None
        finally:
            if temporary is not None:
                temporary.unlink()
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, 'Cannot generate map: %s\n' % error)


if __name__ == '__main__':
    main()
