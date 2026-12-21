"""Unit tests for scripts/hostbash.py (the host-case interpreter resolver).

The decision is pinned through the injected `which` / `isfile` / `environ`
arguments, so these cases answer the same way on a machine that has MSYS2,
one that has only the WSL launcher, and one that is not Windows at all.
"""

from __future__ import annotations

import unittest

import hostbash

WINDOWS_ENV = {"SystemRoot": r"C:\WINDOWS"}
STUB_WINDOWS = r"C:\WINDOWS\system32\bash.exe"
STUB_MSYS = "/c/WINDOWS/system32/bash"
REAL_MSYS = r"C:\msys64\usr\bin\bash.exe"


def _resolve(which, isfile=lambda path: False, environ=WINDOWS_ENV):
    return hostbash.resolve(environ=environ, which=which, isfile=isfile)


class NormalizeTest(unittest.TestCase):
    def test_msys_and_windows_spellings_meet(self):
        self.assertEqual(hostbash.normalize(STUB_WINDOWS),
                         hostbash.normalize(STUB_MSYS))

    def test_exe_suffix_and_case_are_not_significant(self):
        self.assertEqual(hostbash.normalize(r"C:\MSYS64\usr\bin\BASH.EXE"),
                         hostbash.normalize(r"c:\msys64\usr\bin\bash"))


class StubTest(unittest.TestCase):
    def test_system32_bash_is_the_launcher(self):
        self.assertTrue(hostbash.is_stub(STUB_WINDOWS, WINDOWS_ENV))

    def test_store_alias_is_the_launcher(self):
        alias = r"C:\Users\someone\AppData\Local\Microsoft\WindowsApps\bash.exe"
        self.assertTrue(hostbash.is_stub(alias, WINDOWS_ENV))

    def test_msys_bash_is_not_the_launcher(self):
        self.assertFalse(hostbash.is_stub(REAL_MSYS, WINDOWS_ENV))

    def test_empty_path_is_not_a_stub(self):
        self.assertFalse(hostbash.is_stub("", WINDOWS_ENV))
        self.assertFalse(hostbash.is_stub(None, WINDOWS_ENV))


class ResolveTest(unittest.TestCase):
    def test_override_wins_over_path(self):
        env = dict(WINDOWS_ENV)
        env[hostbash.OVERRIDE_ENV] = "/opt/bash/bin/bash"
        self.assertEqual(_resolve(lambda name: STUB_WINDOWS, environ=env),
                         "/opt/bash/bin/bash")

    def test_override_is_taken_even_when_it_looks_like_the_launcher(self):
        env = dict(WINDOWS_ENV)
        env[hostbash.OVERRIDE_ENV] = STUB_WINDOWS
        self.assertEqual(_resolve(lambda name: None, environ=env), STUB_WINDOWS)

    def test_a_real_bash_on_path_is_used_as_is(self):
        self.assertEqual(_resolve(lambda name: REAL_MSYS), REAL_MSYS)

    def test_launcher_on_path_falls_back_to_a_real_install(self):
        resolved = _resolve(lambda name: STUB_MSYS,
                            isfile=lambda path: path == REAL_MSYS)
        self.assertEqual(resolved, REAL_MSYS)

    def test_launcher_spelled_the_msys_way_is_still_rejected(self):
        # shutil.which() under MSYS Python answers with this spelling; the
        # comparison has to see through it, which is the bug this pins.
        self.assertTrue(hostbash.is_stub(STUB_MSYS, WINDOWS_ENV))
        resolved = _resolve(lambda name: STUB_MSYS,
                            isfile=lambda path: path == REAL_MSYS)
        self.assertNotEqual(resolved, STUB_MSYS)

    def test_nothing_found_keeps_the_old_behaviour(self):
        self.assertEqual(_resolve(lambda name: None), "bash")

    def test_path_before_installs(self):
        # A real bash earlier on PATH wins over the fixed install list.
        self.assertEqual(_resolve(lambda name: "/usr/bin/bash",
                                  isfile=lambda path: True),
                         "/usr/bin/bash")


class ChildEnvTest(unittest.TestCase):
    """The environment the cases are actually spawned with."""

    def _dirs(self, paths):
        return lambda path: path in paths

    def test_toolchain_dirs_come_before_everything(self):
        env = hostbash.child_env(environ={"PATH": "/program files:/stuff"},
                                 shell="/usr/bin/bash",
                                 isdir=self._dirs({"/usr/bin", "/mingw64/bin"}))
        self.assertEqual(env["PATH"], "/usr/bin:/mingw64/bin:/program files:/stuff")

    def test_windows_spelling_of_the_same_install(self):
        shell = r"C:\msys64\usr\bin\bash.exe"
        dirs = hostbash.tool_dirs(
            shell, isdir=self._dirs({r"C:\msys64\usr\bin",
                                     r"C:\msys64\mingw64\bin"}))
        self.assertEqual(dirs, [r"C:\msys64\usr\bin", r"C:\msys64\mingw64\bin"])

    def test_a_msys_spelling_from_elsewhere(self):
        shell = "/c/msys64/usr/bin/bash"
        dirs = hostbash.tool_dirs(
            shell, isdir=self._dirs({"/c/msys64/usr/bin",
                                     "/c/msys64/mingw64/bin"}))
        self.assertEqual(dirs, ["/c/msys64/usr/bin", "/c/msys64/mingw64/bin"])

    def test_temp_moves_out_of_a_profile_path(self):
        # The assembler was handed C:\Users\<non-ASCII>\AppData\Local\Temp
        # and could not create its object file there.
        env = hostbash.child_env(environ={"PATH": "", "TMP": "/profile/Temp"},
                                 shell="/usr/bin/bash",
                                 isdir=self._dirs({"/usr/bin", "/tmp"}))
        self.assertEqual(env["TMP"], "/tmp")
        self.assertEqual(env["TEMP"], "/tmp")
        self.assertEqual(env["TMPDIR"], "/tmp")

    def test_temp_of_a_non_msys_shell_is_left_alone(self):
        env = hostbash.child_env(environ={"PATH": "", "TMP": "/keep"},
                                 shell="/bin/bash",
                                 isdir=self._dirs({"/bin", "/tmp"}))
        self.assertEqual(env["TMP"], "/keep")
        self.assertEqual(env["PATH"], "/bin")

    def test_nothing_known_leaves_the_path_alone(self):
        env = hostbash.child_env(environ={"PATH": "/only"}, shell="bash",
                                 isdir=lambda path: False)
        self.assertEqual(env["PATH"], "/only")
        self.assertEqual(env.get("TMP"), None)


class BuildRootTest(unittest.TestCase):
    def test_the_operators_spelling_wins(self):
        # `python scripts/ci_host.py` puts the resolved (non-ASCII) script
        # directory on sys.path, so ROOT alone would hand mingw ld a path it
        # cannot open. The process' own cwd still has the ASCII junction.
        root = hostbash.build_root("/c/Users/me/Downloads/novus-os-main",
                                   getcwd=lambda: "/c/novusb",
                                   samefile=lambda a, b: True)
        self.assertEqual(str(root), "/c/novusb")

    def test_an_unrelated_cwd_is_ignored(self):
        root = hostbash.build_root("/c/Users/me/Downloads/novus-os-main",
                                   getcwd=lambda: "/c/other",
                                   samefile=lambda a, b: False)
        self.assertEqual(str(root), "/c/Users/me/Downloads/novus-os-main")

    def test_a_missing_checkout_falls_back_to_root(self):
        def boom(a, b):
            raise FileNotFoundError(a)

        root = hostbash.build_root("/c/gone", getcwd=lambda: "/c/novusb",
                                   samefile=boom)
        self.assertEqual(str(root), "/c/gone")


class CaseCommandTest(unittest.TestCase):
    def test_the_case_still_sees_its_own_name(self):
        # The wrapper must not become $0 for the case: several suites compute
        # ROOT from $(dirname "$0"). The script is handed back to the same
        # shell rather than exec'd as a file (see case_command), so $0 is still
        # `scripts/x.sh` inside it.
        argv = hostbash.case_command("/c/novusb", ["/usr/bin/bash", "scripts/x.sh"])
        self.assertEqual(argv[:2], ["/usr/bin/bash", "-c"])
        self.assertEqual(argv[3], "novus-host-case")
        self.assertEqual(argv[4], "/c/novusb")
        self.assertEqual(argv[5:], ["/usr/bin/bash", "scripts/x.sh"])

    def test_the_script_is_fed_to_the_shell_not_exec_d(self):
        # exec'ing the file needs the POSIX execute bit; a 0644 checkout made
        # on a mode-less filesystem answers 126 and the case fails with an
        # empty log. Keeping the shell in argv means `bash scripts/x.sh`, which
        # only needs read access - the same thing MSYS does either way, so the
        # suite behaves the same on Windows and on Linux.
        argv = hostbash.case_command("/c/novusb", ["/usr/bin/bash", "scripts/x.sh"])
        self.assertIn('exec "$@"', argv[2])
        self.assertEqual(argv[5], argv[0])

    def test_the_cd_runs_before_the_case(self):
        argv = hostbash.case_command("/c/novusb", ["/usr/bin/bash", "scripts/x.sh"])
        self.assertIn('cd "$1" || exit 1', argv[2])


class SpawnTest(unittest.TestCase):
    def test_shell_cases_are_relaunched_from_root(self):
        argv, cwd = hostbash.spawn("/c/novusb",
                                   ["/usr/bin/bash", "scripts/x.sh"])
        self.assertIsNone(cwd)
        self.assertEqual(argv[4], "/c/novusb")

    def test_python_cases_just_run_in_root(self):
        command = ["/usr/bin/python3", "-m", "unittest", "discover", "-s", "scripts"]
        argv, cwd = hostbash.spawn("/c/novusb", command)
        self.assertEqual(argv, command)
        self.assertEqual(cwd, "/c/novusb")


if __name__ == "__main__":
    unittest.main()
