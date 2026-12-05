import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('make_map', Path(__file__).with_name('make-map.py'))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def executable():
    code_offset = 0x80
    code_size = module.LINK_TABLE - module.CODE_BASE + module.LINK_COUNT * 8
    data = bytearray(code_offset + code_size)
    for offset, value in ((0x08, 0x101fd3dd), (0x10, 0x434f5045), (0x18, 0x19024f41),
                          (0x30, code_size), (0x4c, module.CODE_BASE), (0x64, code_offset)):
        struct.pack_into('<I', data, offset, value)
    for i in range(module.AREA_COUNT):
        struct.pack_into('<4i', data, code_offset + module.AREA_TABLE - module.CODE_BASE + i * 16,
                         i * 10 // 176 + 3 * (i * 10 // 208), i * 10, i * 10, 100)
    for i in range(module.LINK_COUNT):
        struct.pack_into('<2i', data, code_offset + module.LINK_TABLE - module.CODE_BASE + i * 8,
                         i % 42, (i + 1) % 42)
    return data


class MapGeneratorTest(unittest.TestCase):
    def test_extracts_positions_roads_and_names(self):
        with tempfile.TemporaryDirectory() as directory:
            app = Path(directory) / '6RAH.APP'
            areas = Path(directory) / 'area.dat'
            app.write_bytes(executable())
            record = 'Example\0'.encode('utf-16le').ljust(48, b'\0')
            areas.write_bytes(record * (42 * 5))
            result = module.make_map(app, areas)
            self.assertEqual(len(result['areas']), 42)
            self.assertEqual(len(result['links']), 44)
            self.assertEqual(result['areas'][17], {'id': 17, 'page': 0, 'x': 170, 'y': 170, 'name': 'Example'})
            self.assertEqual(result['links'][0], [0, 1])
            self.assertLess(len(json.dumps(result).encode()), 65536)
            self.assertEqual(module.make_map(app)['areas'][17]['name'], 'Area 17')

    def test_rejects_bad_executable_and_tables(self):
        with tempfile.TemporaryDirectory() as directory:
            app = Path(directory) / '6RAH.APP'
            for kind in ('short', 'version', 'truncated', 'position', 'road'):
                data = executable()
                if kind == 'short':
                    data = data[:10]
                elif kind == 'version':
                    struct.pack_into('<I', data, 0x18, 0)
                elif kind == 'truncated':
                    data = data[:-1]
                elif kind == 'position':
                    struct.pack_into('<i', data, 0x80 + module.AREA_TABLE - module.CODE_BASE + 4, 528)
                else:
                    struct.pack_into('<i', data, 0x80 + module.LINK_TABLE - module.CODE_BASE, 42)
                app.write_bytes(data)
                with self.subTest(kind=kind), self.assertRaises(ValueError):
                    module.make_map(app)

    def test_rejects_short_names(self):
        with tempfile.TemporaryDirectory() as directory:
            app = Path(directory) / '6RAH.APP'
            names = Path(directory) / 'area.dat'
            app.write_bytes(executable())
            names.write_bytes(b'')
            with self.assertRaises(ValueError):
                module.make_map(app, names)

    def test_cli_writes_manifest_and_rejects_input_as_output(self):
        with tempfile.TemporaryDirectory() as directory:
            app = Path(directory) / '6RAH.APP'
            output = Path(directory) / 'map.json'
            original = executable()
            app.write_bytes(original)
            command = [sys.executable, str(Path(__file__).with_name('make-map.py')), str(app)]
            subprocess.run(command + [str(output)], check=True)
            self.assertEqual(len(json.loads(output.read_text())['areas']), 42)
            failure = subprocess.run(command + [str(app)], capture_output=True, text=True)
            self.assertNotEqual(failure.returncode, 0)
            self.assertIn('must not replace', failure.stderr)
            self.assertEqual(app.read_bytes(), original)


if __name__ == '__main__':
    unittest.main()
