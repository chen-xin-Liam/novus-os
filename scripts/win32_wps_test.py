"""Host-side checks for the WPS Office Win32 compatibility block.

Verifies that the Win32 API table, ABI count and dispatch switch agree with
the new WPS block, that the new built-in DLL names are registered, and that
every import of the native wpsdemo.exe sample resolves to a supported API.
"""

from pathlib import Path
import re
import struct
import unittest


ROOT = Path(__file__).resolve().parent.parent
WIN32_C = ROOT / "kernel" / "win32.c"
WIN32_H = ROOT / "kernel" / "win32.h"
WPSDEMO = ROOT / "out" / "win32" / "wpsdemo.exe"

WPS_APIS = [
    ("kernel32.dll", "GetUserDefaultUILanguage"),
    ("kernel32.dll", "GetSystemDefaultUILanguage"),
    ("kernel32.dll", "GetSystemDefaultLangID"),
    ("kernel32.dll", "GetLocaleInfoW"),
    ("kernel32.dll", "GetLocaleInfoA"),
    ("kernel32.dll", "GetStringTypeW"),
    ("kernel32.dll", "IsValidLocale"),
    ("user32.dll", "RegisterWindowMessageW"),
    ("user32.dll", "RegisterClassExW"),
    ("user32.dll", "CreateWindowExW"),
    ("user32.dll", "MessageBoxW"),
    ("user32.dll", "FindWindowA"),
    ("user32.dll", "FindWindowW"),
    ("user32.dll", "GetClassNameA"),
    ("user32.dll", "GetClassNameW"),
    ("user32.dll", "GetWindowThreadProcessId"),
    ("user32.dll", "IsWindow"),
    ("user32.dll", "GetActiveWindow"),
    ("user32.dll", "GetForegroundWindow"),
    ("user32.dll", "GetSysColor"),
    ("user32.dll", "LoadCursorW"),
    ("user32.dll", "LoadIconW"),
    ("user32.dll", "SetWindowTextW"),
    ("user32.dll", "GetWindowTextW"),
    ("user32.dll", "GetWindowTextLengthW"),
    ("user32.dll", "DrawTextW"),
    ("user32.dll", "GetMessageW"),
    ("user32.dll", "PeekMessageW"),
    ("user32.dll", "DispatchMessageW"),
    ("user32.dll", "DefWindowProcW"),
    ("user32.dll", "PostMessageW"),
    ("user32.dll", "SendMessageW"),
    ("user32.dll", "CharUpperW"),
    ("user32.dll", "CharLowerW"),
    ("user32.dll", "CharUpperBuffW"),
    ("user32.dll", "CharLowerBuffW"),
    ("gdi32.dll", "CreateFontW"),
    ("gdi32.dll", "CreateFontIndirectW"),
    ("gdi32.dll", "GetObjectW"),
    ("gdi32.dll", "GetDeviceCaps"),
    ("gdi32.dll", "CreateCompatibleDC"),
    ("gdi32.dll", "CreateCompatibleBitmap"),
    ("gdi32.dll", "DeleteDC"),
    ("gdi32.dll", "BitBlt"),
    ("gdi32.dll", "GetTextFaceW"),
    ("gdi32.dll", "TextOutW"),
    ("gdi32.dll", "GetTextExtentPoint32W"),
    ("shell32.dll", "SHGetKnownFolderPath"),
    ("shell32.dll", "SHGetSpecialFolderPathW"),
    ("shell32.dll", "IsUserAnAdmin"),
    ("ole32.dll", "OleInitialize"),
    ("ole32.dll", "OleUninitialize"),
    ("ole32.dll", "CoCreateInstance"),
    ("imm32.dll", "ImmGetContext"),
    ("imm32.dll", "ImmReleaseContext"),
    ("imm32.dll", "ImmGetOpenStatus"),
    ("imm32.dll", "ImmSetOpenStatus"),
    ("imm32.dll", "ImmGetDefaultIMEWnd"),
    ("imm32.dll", "ImmNotifyIME"),
    ("imm32.dll", "ImmAssociateContext"),
    ("imm32.dll", "ImmGetConversionStatus"),
    ("imm32.dll", "ImmSetConversionStatus"),
    ("uxtheme.dll", "IsAppThemed"),
    ("uxtheme.dll", "IsThemeActive"),
    ("uxtheme.dll", "OpenThemeData"),
    ("uxtheme.dll", "CloseThemeData"),
    ("dwmapi.dll", "DwmIsCompositionEnabled"),
    ("dwmapi.dll", "DwmExtendFrameIntoClientArea"),
    ("dwmapi.dll", "DwmSetWindowAttribute"),
    ("winmm.dll", "timeGetTime"),
    ("winmm.dll", "PlaySoundW"),
]


def parse_pe_imports(path):
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise AssertionError("not a PE image")
    coff = pe + 4
    machine, nsec, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", data, coff)
    if machine != 0x8664:
        raise AssertionError("not a PE32+ x86_64 image")
    opt = coff + 20
    if struct.unpack_from("<H", data, opt)[0] != 0x20B:
        raise AssertionError("not a PE32+ optional header")
    sections = []
    sec_off = opt + optsz
    for i in range(nsec):
        off = sec_off + i * 40
        vsize, va, rawsize, rawptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((va, max(vsize, rawsize), rawptr))

    def rva_to_off(rva):
        for va, size, rawptr in sections:
            if va <= rva < va + size:
                return rawptr + (rva - va)
        raise AssertionError("RVA not mapped: 0x%x" % rva)

    dd = opt + 112
    import_rva, import_size = struct.unpack_from("<II", data, dd + 8)
    if import_rva == 0:
        return {}
    off = rva_to_off(import_rva)
    out = {}
    while True:
        desc = struct.unpack_from("<IIIII", data, off)
        if not any(desc):
            break
        orig_thunk, _, _, name_rva, first_thunk = desc
        dll_off = rva_to_off(name_rva)
        end = data.index(b"\0", dll_off)
        dll = data[dll_off:end].decode("ascii")
        thunk_rva = orig_thunk or first_thunk
        thunk_off = rva_to_off(thunk_rva)
        names = []
        while True:
            entry = struct.unpack_from("<Q", data, thunk_off)[0]
            if entry == 0:
                break
            if (entry >> 63) != 0:
                names.append("#%d" % (entry & 0xFFFF))
            else:
                hint_off = rva_to_off(entry & 0x7FFFFFFF)
                nend = data.index(b"\0", hint_off + 2)
                names.append(data[hint_off + 2:nend].decode("ascii"))
            thunk_off += 8
        out[dll.lower()] = names
        off += 20
    return out


class Win32WpsTableTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.c = WIN32_C.read_text(encoding="utf-8").replace("\r\n", "\n")
        cls.h = WIN32_H.read_text(encoding="utf-8").replace("\r\n", "\n")

    def test_api_count_matches_enum_and_table(self):
        m = re.search(r"#define WIN32_API_COUNT (\d+)u", self.h)
        self.assertIsNotNone(m)
        count = int(m.group(1))
        self.assertEqual(count, 452)
        start = self.c.index("enum {\n")
        end = self.c.index("typedef struct", start)
        enum_block = self.c[start:end]
        ids = [ln.strip().rstrip(",").split("=")[0].strip()
               for ln in enum_block.splitlines()
               if ln.strip().startswith("WIN32_API_")]
        self.assertEqual(len(ids), count)
        self.assertEqual(len(set(ids)), count)
        table_start = self.c.index("static const win32_api_t g_api[]")
        table_end = self.c.index("\n};", table_start)
        table = self.c[table_start:table_end]
        rows = re.findall(
            r'\{"([^"]+)", "([^"]+)", (WIN32_API_[A-Z0-9_]+)\}', table)
        self.assertGreaterEqual(len(rows), count)
        table_ids = {r[2] for r in rows}
        self.assertTrue(table_ids.issubset(set(ids)))
        for enum_name in table_ids:
            self.assertIn(enum_name, ids)
        for dll, fn in WPS_APIS:
            row = [r for r in rows if r[1] == fn]
            self.assertTrue(row, "missing API row %s" % fn)
            self.assertTrue(any(r[0].lower() == dll for r in row),
                            "%s registered under wrong DLL" % fn)

    def test_wps_dispatch_cases_and_builtin_dlls(self):
        rows = re.findall(
            r'\{"([^"]+)", "([^"]+)", (WIN32_API_[A-Z0-9_]+)\}',
            self.c[self.c.index("static const win32_api_t g_api[]"):
                   self.c.index("\n};", self.c.index("static const win32_api_t g_api[]"))])
        fn_to_enum = {r[1]: r[2] for r in rows}
        # Every new export must be dispatched by the WPS switch (by enum id).
        start = self.c.index("static int win32_api_wps(")
        end = self.c.index("static void win32_api_ext(", start)
        switch = self.c[start:end]
        for _, fn in WPS_APIS:
            self.assertIn(fn_to_enum[fn], switch)
        for dll in ("imm32.dll", "uxtheme.dll", "dwmapi.dll", "winmm.dll"):
            self.assertIn('"%s"' % dll, self.c)

    def test_wpsdemo_imports_resolve(self):
        if not WPSDEMO.is_file():
            self.skipTest("out/win32/wpsdemo.exe not built")
        table_start = self.c.index("static const win32_api_t g_api[]")
        table_end = self.c.index("\n};", table_start)
        table = self.c[table_start:table_end]
        supported = set(re.findall(r'\{"[^"]+", "([^"]+)", WIN32_API_', table))
        imports = parse_pe_imports(WPSDEMO)
        self.assertTrue(imports)
        total = 0
        for dll, names in imports.items():
            self.assertIn('"%s"' % dll, self.c)
            for name in names:
                self.assertIn(name, supported, "unresolved import %s!%s" % (dll, name))
                total += 1
        self.assertGreaterEqual(total, 40)
        # New W variants actually pulled in by the native sample.
        user32 = set(imports.get("user32.dll", []))
        for fn in ("RegisterClassExW", "CreateWindowExW", "DispatchMessageW",
                   "PeekMessageW", "PostMessageW", "DrawTextW",
                   "GetClassNameW", "GetWindowTextW", "CharUpperW"):
            self.assertIn(fn, user32)
        self.assertIn("TextOutW", imports.get("gdi32.dll", []))
        self.assertIn("SHGetKnownFolderPath", imports.get("shell32.dll", []))
        self.assertIn("DwmIsCompositionEnabled", imports.get("dwmapi.dll", []))
        self.assertIn("ImmGetContext", imports.get("imm32.dll", []))
        self.assertIn("OpenThemeData", imports.get("uxtheme.dll", []))


if __name__ == "__main__":
    unittest.main()
