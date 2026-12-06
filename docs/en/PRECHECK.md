# Precheck workflow

`make precheck` is the local gate before a commit. The GitHub Actions **Precheck**
workflow (`.github/workflows/precheck.yml`) runs the same script
(`scripts/precheck.py`) with the same flags, so local and CI verdicts cannot
diverge: there is only one implementation of every check.

```sh
make precheck                       # default: changed files (working tree vs HEAD)
make precheck-all                   # whole tracked tree
PRECHECK_BASE=<sha> make precheck   # reproduce a CI run exactly
make precheck-env precheck-changes precheck-static precheck-files precheck-summary
                                    # one stage per target (what CI runs)
```

Chinese original: [`docs/预检查工作流.md`](../预检查工作流.md).

## 1. Triggers

| Trigger | Behaviour |
|---|---|
| `push` | any branch/tag; diff base is `github.event.before` (the branch head before the push) |
| `workflow_dispatch` | manual; optional inputs `scope` (`changed`/`all`) and `base` (diff revision) |

If `before` is missing, all zeros or unreachable (new branch, force push), the
base falls back to `HEAD~1` and the report says so. `workflow_dispatch` without
`base` falls back to `HEAD~1` as well.

## 2. Stages, scope and pass criteria

Stages run strictly in order. A failing stage stops the rest; the remaining
stages are recorded as `BLOCKED`. The summary stage always runs
(`if: always()`), reports the failed stage and affected files, and fails the job.

| # | Stage | Scope | Pass criteria |
|---|---|---|---|
| 1 | environment | the runner itself | Python ≥ 3.10; `git` and `make` available; cwd is the repository root. Missing `cargo`, mingw or `xxd` are notes, not failures |
| 2 | changes | the diff set (CI: `base..HEAD`; local: working tree incl. untracked) | `git` succeeds; every path is listed with state, type and line counts |
| 3 | static-analysis | `.c`/`.h` in the change set (every tracked C/H file with `--scope all`) | no *provable* out-of-bounds access (see §3) |
| 4 | file-integrity | build manifests (3 makefiles) plus `#include`s of the analysed files | every path the build system names exists; every `APPS_NAMES` entry has a source; every `-I` directory and quoted `#include` resolves |
| 5 | summary | the four stage JSON files | all four `PASS`; a missing stage counts as `BLOCKED`, i.e. failed |

## 3. Static analysis (pointer/array bounds)

`scripts/precheck_static.py`, standard library only and deterministic: it reports
only violations that are provable from constants, never compiler warnings, so a
local run and a CI run agree exactly.

| Rule | Detects |
|---|---|
| `array-index-bound` | `T a[N]` accessed as `a[K]` with constant `K < 0` or `K >= N` |
| `array-index-sizeof` | `a[sizeof(a)/sizeof(a[0])]` (one past the end) |
| `pointer-arith-oob` | `*(a + K)` / `(a + K)[i]` with `K > N` |
| `loop-off-by-one` | `for (...; i <= N; ...)` reading `a[i]` of `a[N]` |
| `memcpy-overflow` | `memcpy/memmove/memset/strncpy/strncat/snprintf` (and `__builtin_` forms) writing more than `N` bytes into `T dst[N]` |
| `string-initializer-overflow` | `char a[N] = "..."` whose literal (with terminator) does not fit |

Conservative by design: declarations are keyed by enclosing function scope,
same-name declarations use the largest capacity (miss rather than false
positive), and only explicit type specifiers introduce an array. Macro-sized
arrays, casts and anything needing type inference are out of scope, as is Rust
(covered by `make check` / `make check-lint`).

## 4. File integrity

`scripts/precheck_files.py` checks, in order: `manifest-path` (every
source/resource path referenced by `Makefile`, `tools/tools.mk`, `tools/ci.mk`;
recipes, `out/`/`build/`/`esp/` artefacts, `$(...)` variables, `%` patterns and
the optional `user/mochi/`/`user/cppcc/` trees excluded), `app-source`
(`APPS_NAMES` → `apps/src/bin/<name>.rs`, `novusd` excepted), `include-dir`
(every `-I` directory of every makefile exists), `header-include` (quoted
includes resolve next to the file, on the `INC` path, in `build/`, or as a
tracked header of the same name) and `required-file` (repository entry points,
including the precheck scripts and this workflow).

## 5. Output and exit codes

Console output is one `[PASS]`/`[FAIL] <stage> - <detail>` line per stage, then
per-finding lines `file:line: rule: message`, then the summary table with the
failed stage(s) and affected file(s). On GitHub Actions each finding also
produces a `::error file=...,line=...` annotation, the step summary is appended
to `$GITHUB_STEP_SUMMARY`, and the report is uploaded as the
`precheck-report` artifact.

| Path | Content |
|---|---|
| `out/ci/precheck/run.json` | run identity (`id`, `started`); stage results only count within the same id |
| `out/ci/precheck/<stage>.json` | per-stage result: status, detail, findings, files, duration, run |
| `out/ci/precheck/report.txt` | aggregate summary (human) |
| `out/ci/precheck/report.json` | aggregate summary (machine): verdict, run, stages, failed stages, affected files |

If the report directory is not writable (for example when `out/ci` was created by
another user such as `root`), precheck does not abort: stages, verdict and exit
code are unchanged, and only `precheck: warning:` lines with a fix hint go to
stderr. Within one run the summary uses the in-memory results instead of the
files. Fix with `sudo chown -R "$(id -un)" out/ci` or by deleting
`out/ci/precheck`.

| Exit code | Meaning |
|---|---|
| `0` | every check stage passed |
| `1` | a stage failed, or was blocked by one (the job fails with `make`) |
| `2` | invalid command line (`argparse`); an exception inside a stage is that stage's `FAIL` and still exits `1` |

`--stage <name>` runs a single stage; `--keep-going` runs every stage locally
even after a failure (CI keeps fail-fast so the first problem is obvious).

## 6. Limits

- `--scope changed` only inspects changed files; run `make precheck-all`
  periodically or before a release to cover the whole tree.
- Only the three top-level makefiles (and each makefile's `-I` list) are parsed
  for manifest checks; independent sub-project builds own their own scripts.
- Precheck does not replace building: `make`, `make iso`, `make check-rootfs`
  and `make smoke` still follow the change matrix in `CONTRIBUTING.md` §4.1.
