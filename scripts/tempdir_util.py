"""Filesystem helpers whose results hold on MSYS.

Two platform behaviours break the host tests and the smoke drivers here, both
in the same place: removing a file.

* ``os.remove`` / ``Path.unlink`` report success and leave the file in place.
  A five line reproducer (create "a.txt", os.remove it, listdir the directory)
  still shows "a.txt" both under /c/msys64/tmp and under the repository, and
  it does so whether the interpreter is started from bash or straight from
  PowerShell. ``os.replace`` onto a new name in the same directory does work.

* CPython 3.14's TemporaryDirectory cleans up through
  ``shutil.rmtree(dir_fd=...)`` with an onexc hook, and ``ignore_cleanup_errors``
  does not cover that path, so a directory that still has an entry makes
  teardown raise after the assertions had already passed.

So: make_absent() removes what it can and otherwise renames the name away,
which is enough for the smoke drivers, where a stale result.json that survives
would be read back as this run's verdict; CleanTempDir() drops leftover test
fixtures best-effort instead of failing a green assertion.
"""

import os
import pathlib
import shutil
import tempfile


class CleanTempDir(tempfile.TemporaryDirectory):
    """TemporaryDirectory that removes what it can and ignores the rest."""

    def cleanup(self):
        shutil.rmtree(self.name, ignore_errors=True)


def make_absent(path):
    """Remove path, or at least make its name stop resolving. Returns success."""
    path = pathlib.Path(path)
    try:
        path.unlink()
    except FileNotFoundError:
        return True
    except OSError:
        pass
    if not path.exists():
        return True
    # The platform's delete did not land (see the module docstring). Renaming
    # in place still keeps the old name from being read back as current state.
    try:
        os.replace(path, path.with_name(path.name + ".removed"))
    except OSError:
        return False
    return not path.exists()