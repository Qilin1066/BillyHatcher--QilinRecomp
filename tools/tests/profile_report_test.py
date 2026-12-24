"""profile_report.py's naming of lifted functions in a Windows build without a PDB."""
from pathlib import Path
import tempfile
import unittest


TOOL = Path(__file__).resolve().parents[1] / "analysis" / "profile_report.py"


class ProfileReportTest(unittest.TestCase):
    def test_lifted_functions_named_from_the_executables_table_without_a_pdb(self):
        # A PE image with the lifted code's table ({guest, 0, host} entries, guest addresses rising) in .rdata
        # and the host functions' extents in .pdata: each extent is named by the function it starts, a part
        # split off a function (its unwind information chained to the function's) by that function, a leaf
        # function (no .pdata entry) up to the next known start, and folded functions by the lowest guest
        # address with the others counted. A runtime function placed after a lifted one, and an extent past
        # the last function, are named by none.
        import ast
        import bisect
        import struct
        tree = ast.parse(TOOL.read_text(encoding="utf-8"))
        function = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "lifted_functions")
        namespace = {"bisect": bisect}
        exec(compile(ast.Module(body=[function], type_ignores=[]), str(TOOL), "exec"), namespace)
        image_base, count = 0x140000000, 20
        pe, optional = 0x80, 0xF0
        headers = pe + 24 + optional + 2 * 40
        rdata_raw, pdata_raw, rdata_rva = 0x400, 0x800, 0x10400
        host = [0x1000 + 0x40 * i for i in range(count)]
        host[10] = host[9]  # folded together with the function before it
        table = b"".join(struct.pack("<IIQ", 0x80003000 + 0x10 * i, 0, image_base + host[i]) for i in range(count))
        plain, chained = rdata_rva + 0x200, rdata_rva + 0x210
        unwind = bytes((0x01, 0, 0, 0)) + bytes(12) + bytes((0x01 | 0x4 << 3, 0, 0, 0)) + struct.pack("<III", 0x10C0, 0x10F0, plain)
        extents = [(0x1000 + 0x40 * i, 0x1000 + 0x40 * i + 0x30, plain) for i in range(count) if i != 7]
        extents += [(0x10F0, 0x1100, chained),             # split off function 3
                    (0x1170, 0x1180, plain),               # a runtime function after function 5
                    (0x1000 + 0x40 * (count - 1) + 0x30000, 0x31000 + 0x40 * count, plain)]
        pdata = b"".join(struct.pack("<III", begin, end, info) for begin, end, info in extents)
        data = bytearray(pdata_raw + len(pdata))
        data[0:2] = b"MZ"
        struct.pack_into("<I", data, 0x3C, pe)
        data[pe:pe + 4] = b"PE\0\0"
        struct.pack_into("<HH", data, pe + 4, 0x8664, 2)
        struct.pack_into("<H", data, pe + 20, optional)
        struct.pack_into("<Q", data, pe + 24 + 24, image_base)
        for i, (name, raw, size) in enumerate(((b".rdata", rdata_raw, 0x300), (b".pdata", pdata_raw, len(pdata)))):
            h = pe + 24 + optional + 40 * i
            data[h:h + 8] = name.ljust(8, b"\0")
            struct.pack_into("<IIII", data, h + 8, size, raw + 0x10000, size, raw)
        self.assertLess(headers, rdata_raw)
        data[rdata_raw + 0x20:rdata_raw + 0x20 + len(table)] = table
        data[rdata_raw + 0x200:rdata_raw + 0x200 + len(unwind)] = unwind
        data[pdata_raw:] = pdata
        with tempfile.TemporaryDirectory() as temporary:
            image = Path(temporary) / "game.exe"
            image.write_bytes(bytes(data))
            found = namespace["lifted_functions"](str(image))
            (Path(temporary) / "other.exe").write_bytes(b"MZ" + bytes(0x100))
            self.assertEqual(namespace["lifted_functions"](str(Path(temporary) / "other.exe")), [])
        self.assertEqual(len(found), count)
        self.assertIn((0x1000, 0x1030, 0x80003000, 0), found)
        self.assertIn((0x10F0, 0x1100, 0x80003030, 0), found)
        self.assertIn((0x11C0, 0x1200, 0x80003070, 0), found)
        self.assertIn((0x1240, 0x1270, 0x80003090, 1), found)
        begins = [begin for begin, _, _, _ in found]
        self.assertEqual(begins, sorted(begins))
        for runtime in (0x1170, 0x1280, 0x1000 + 0x40 * (count - 1) + 0x30000):
            self.assertNotIn(runtime, begins)


if __name__ == "__main__":
    unittest.main()
