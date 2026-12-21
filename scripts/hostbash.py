"""Locate the POSIX shell the host test cases are run under.

A bare "bash" is not portable on Windows. ``bash.exe`` in
``C:\\Windows\\System32`` is the Windows Subsystem for Linux launcher: on a
machine with no distro installed it prints a UTF-16 "install a distro" advert
and exits 1 without ever running the script it was handed. Anything that
spells the interpreter ``"bash"`` therefore records a failure that comes from
the launcher instead of the code - ``check_time.py``'s four suites each wrote
that advert as their entire log, so section 2.4 produced no evidence at all
while looking like it had run, and ``ci_host.host_bash()`` handed the same
stub to every shell case whenever the suite was started from PowerShell
instead of from MSYS bash.

Every host-test entry point asks this module for the interpreter instead of
naming one. The order is: ``NOVUS_HOST_BASH``, then the first real bash on
PATH, then the usual MSYS2 / Git for Windows installs. "bash" is returned as
a last resort so a machine with none of those behaves exactly as before
instead of crashing.
"""

from __future__ import annotations

import os
import re
import shutil

# Explicit override. A machine with bash somewhere unusual sets this once
# instead of depending on PATH order or on where MSYS happens to live.
OVERRIDE_ENV = "NOVUS_HOST_BASH"

# Installs that carry a real POSIX bash. MSYS2 is what the build and the CI
# harness use; Git for Windows ships the same MSYS runtime.
#
# Both spellings of each install are listed because the answer has to be a
# path the interpreter that asked can actually spawn: MSYS Python
# (/usr/bin/python3) cannot exec "C:\\msys64\\usr\\bin\\bash.exe" - it sees a
# POSIX tree and treats that string as a filename - while Windows Python
# cannot see "/usr/bin/bash" at all. The first entry that exists wins.
WINDOWS_CANDIDATES = (
    "/usr/bin/bash",
    "/bin/bash",
    r"C:\msys64\usr\bin\bash.exe",
    "/c/msys64/usr/bin/bash.exe",
    "/c/msys64/usr/bin/bash",
    r"C:\msys32\usr\bin\bash.exe",
    "/c/msys32/usr/bin/bash",
    r"C:\Program Files\Git\bin\bash.exe",
    "/c/Program Files/Git/bin/bash.exe",
    r"C:\Program Files\Git\usr\bin\bash.exe",
    r"C:\Program Files (x86)\Git\bin\bash.exe",
)


def normalize(path: str) -> str:
    """Reduce the spellings of one executable to a comparable form.

    The same launcher is reported as ``C:\\WINDOWS\\system32\\bash.exe`` by
    Windows Python and as ``/c/WINDOWS/system32/bash`` by MSYS Python, and
    comparing the raw strings makes a stub look like an ordinary bash.
    """
    text = str(path).replace("/", "\\").lower()
    if text.startswith("\\\\?\\"):
        text = text[4:]
    # MSYS / Cygwin drive spelling: \c\Windows\... is C:\Windows\...
    if re.match(r"^\\[a-z]\\", text):
        text = text[1] + ":" + text[2:]
    if text.endswith(".exe"):
        text = text[:-4]
    return text.rstrip("\\")


def stub_paths(environ=None) -> set:
    """The WSL launcher aliases: neither runs a POSIX script."""
    environ = os.environ if environ is None else environ
    root = (environ.get("SystemRoot") or environ.get("WINDIR") or "C:\\Windows")
    root = root.rstrip("\\/")
    return {normalize(root + r"\System32\bash.exe"),
            normalize(root + r"\SysWOW64\bash.exe")}


def is_stub(path, environ=None) -> bool:
    """True when `path` is really the WSL launcher rather than a bash."""
    if not path:
        return False
    name = normalize(path)
    if name in stub_paths(environ):
        return True
    # The Store alias for the same launcher.
    return name.endswith(r"\windowsapps\bash")


def resolve(environ=None, which=shutil.which, isfile=os.path.isfile) -> str:
    """The interpreter to run host cases with.

    `which`, `isfile` and `environ` are parameters so the tests can pin the
    decision without depending on what this machine happens to have.
    """
    environ = os.environ if environ is None else environ

    chosen = environ.get(OVERRIDE_ENV)
    if chosen:
        return chosen

    found = which("bash")
    if found and not is_stub(found, environ):
        return found

    # PATH pointed at the launcher (or at nothing). Try the installs that
    # ship a real one before giving up on the name.
    for candidate in WINDOWS_CANDIDATES:
        if isfile(candidate):
            return candidate

    return found or "bash"


def build_root(root, getcwd=os.getcwd, samefile=os.path.samefile) -> "os.PathLike":
    """The spelling of `root` a native case should build in.

    mingw ld cannot open an output path containing non-ASCII characters, so a
    checkout living under C:\\Users\\<name> only compiles when it is reached
    through an ASCII junction (the build itself runs from C:\\novusb for the
    same reason). ROOT is always fully resolved - and `python scripts/x.py`
    even puts the resolved script directory on sys.path - so the resolved path
    is the *non*-ASCII one. When the process was started from that directory,
    its own getcwd() still carries the operator's spelling; use it.
    """
    from pathlib import Path

    try:
        if samefile(str(root), getcwd()):
            return Path(getcwd())
    except OSError:
        pass
    return Path(root)


def host_bash() -> str:
    """`resolve()` with this machine's environment."""
    return resolve()


def dirname(path: str) -> str:
    """`os.path.dirname` for either spelling.

    MSYS Python implements the POSIX rules, where a backslash is an ordinary
    character: it answers "" for `C:\\msys64\\usr\\bin\\bash.exe`. Every path
    this module is handed may arrive in either form, so both separators count.
    """
    cut = max(str(path).rfind("/"), str(path).rfind("\\"))
    if cut <= 0:
        return ""
    return str(path)[:cut]


def msys_prefix(shell) -> str:
    """The install root of an MSYS bash, or "" when `shell` is not one.

    `.../usr/bin/bash` -> `...`, `/usr/bin/bash` -> `""` (the root is `/`).
    """
    folder = dirname(shell) if shell else ""
    for sep in ("/", "\\"):
        tail = sep + "usr" + sep + "bin"
        if folder.replace("/", sep).endswith(tail):
            return folder[: len(folder) - len(tail)]
    return ""


def tool_dirs(shell, isdir=os.path.isdir) -> list:
    """The directories the C self-tests need ahead of everything else.

    Resolving bash is only half of it. The cases compile a test program with
    `cc`, and an MSYS gcc loads its own DLLs and starts `cc1.exe` through
    PATH: with the sandbox's own PATH inherited from a non-MSYS parent,
    cc1 exited 127 (could not start) and the driver reported a bare exit 1
    with nothing on stderr, which reads as "the test failed" rather than
    "the toolchain was unreachable". `.../usr/bin` and the `mingw64/bin`
    beside it are exactly what an MSYS install puts in front itself.
    """
    folder = dirname(shell) if shell else ""
    found = []
    if folder and isdir(folder):
        found.append(folder)
        prefix = msys_prefix(shell)
        if prefix or folder.replace("\\", "/") == "/usr/bin":
            sep = "\\" if "\\" in folder else "/"
            # A root install has "" for a prefix, so the separator leads.
            head = prefix + sep if prefix else sep
            mingw = head + "mingw64" + sep + "bin"
            if isdir(mingw):
                found.append(mingw)
    return found


def msys_tmp(shell, isdir=os.path.isdir) -> str:
    """The MSYS temp directory, or "" when the shell is not an MSYS one.

    gcc's assembler was told to write `C:\\Users\\张辰宇\\AppData\\Local\\Temp\\
    ccXXXX.o` - the inherited Windows TMP, under a name the MSYS toolchain
    turns into replacement characters - and answered "can't create ... No
    such file or directory" for every self-test. The install's own /tmp is
    ASCII by construction, which is the same reason the build runs from a
    junction instead of the Chinese checkout path.
    """
    prefix = msys_prefix(shell)
    if not prefix and not (shell or "").replace("\\", "/").startswith("/usr/"):
        return ""
    for sep in ("/", "\\"):
        candidate = (prefix + sep if prefix else "/") + "tmp"
        if isdir(candidate):
            return candidate
    return ""


def child_env(environ=None, shell=None, isdir=os.path.isdir) -> dict:
    """The environment host cases are spawned with.

    Two PATH problems, both seen from a non-MSYS parent (PowerShell):

    - The cases call one another by bare name - irq-selftest.sh's last line is
      `bash scripts/sched-selftest.sh`, and several suites chain the same way -
      so a PATH that puts System32 first hands the *nested* call back to the
      WSL launcher even when the outer case was started correctly.
    - The C self-tests compile with `cc`, whose `cc1.exe` could not start at
      all with the inherited PATH.

    Prefixing the interpreter's own directories fixes both, which is also why
    the scripts themselves are left alone. The temp directory is redirected for
    the same class of reason (see msys_tmp).
    """
    base = os.environ if environ is None else environ
    env = dict(base)
    shell = shell or resolve(env)
    dirs = tool_dirs(shell, isdir=isdir)
    if dirs:
        current = env.get("PATH", "")
        prefix = os.pathsep.join(dirs)
        env["PATH"] = prefix + os.pathsep + current if current else prefix
    tmp = msys_tmp(shell, isdir=isdir)
    if tmp:
        # TMP/TEMP are what MinGW gcc's driver reads; TMPDIR is the POSIX name
        # the MSYS tools use.
        env["TMP"] = env["TEMP"] = env["TMPDIR"] = tmp
    return env


def case_command(root: str, argv: list, ) -> list:
    """`argv` (a bash case) re-launched from `root`, with root's spelling kept.

    The build runs from an ASCII junction (`C:\\novusb`) into a checkout whose
    real path contains a non-ASCII user name. Letting the parent set the cwd
    hands the *resolved* path down - MSYS Python's chdir and the Win32 cwd both
    expand the junction - and then mingw ld cannot open
    `C:/Users/<mangled>/.../build/tests/x.exe` ("No such file or directory"),
    which is why 28 ext4 cases failed whenever the suite was started from a
    Windows shell. `cd` inside the child keeps the junction spelling, so the
    case's own `ROOT="$(cd "$(dirname "$0")/.." && pwd)"` stays ASCII.
    """
    shell, *rest = argv
    # Re-run the script *through* the shell instead of exec'ing the file, so
    # the case does not need the POSIX execute bit: a checkout made on a
    # filesystem without modes (or a clone whose index says 100644) leaves
    # scripts/*.sh at 0644, and `exec scripts/x.sh` then answers 126 and the
    # case reads as a failure with no log. MSYS hides this - it execs a
    # script by its shebang regardless of the mode - so the whole suite was
    # green on Windows and six cases died the first time it ran on Linux.
    return [shell, "-c", 'cd "$1" || exit 1; shift; exec "$@"',
            "novus-host-case", str(root), shell, *rest]


def spawn(root: str, argv: list) -> tuple:
    """(argv, cwd) for one case.

    Shell cases are re-launched with `cd` inside the child so the checkout
    keeps the spelling the operator started in (see case_command); everything
    else - the Python suites - simply runs in `root`.
    """
    if os.path.basename(str(argv[0])).lower().startswith("bash"):
        return case_command(str(root), argv), None
    return list(argv), str(root)
