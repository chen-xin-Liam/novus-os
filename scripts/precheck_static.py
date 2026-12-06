#!/usr/bin/env python3
"""Pointer / array out-of-bounds static analysis for the C sources.

This module is stage 3 (`static-analysis`) of `make precheck` and of the
GitHub Actions "Precheck" workflow. It is standard-library only and reports
*definite* violations only: every finding is a source location where a constant
(or `sizeof`-derived) index is provably outside the object it indexes, so the
verdict never depends on the compiler, the host or the CPU count and a local
run and a CI run agree exactly.

Rules
-----
array-index-bound
    ``T a[N]`` used as ``a[K]`` with a constant ``K < 0`` or ``K >= N``.
array-index-sizeof
    ``a[sizeof(a)/sizeof(a[0])]`` - exactly one element past the end.
pointer-arith-oob
    ``*(a + K)`` or ``(a + K)[i]`` with ``K > N`` on ``T a[N]``.
loop-off-by-one
    ``for (...; i <= N; ...)`` whose body reads ``a[i]`` while ``a[N]``.
memcpy-overflow
    ``memcpy``/``memmove``/``memset``/``strncpy``/``strncat``/``snprintf``
    asked to move more than ``N`` bytes into a ``T dst[N]``.
string-initializer-overflow
    ``char a[N] = "..."`` whose literal needs ``>= N`` bytes (no room for the
    terminator).

Scope model: declarations are keyed by the enclosing function body (or file
scope). A use is matched against declarations in its own function first, then
against file-scope globals - never against an array of the same name that only
exists in another function. When a name is declared twice in the same scope the
larger capacity wins, so a shadowed name can hide a bug but can never invent
one. Names that are never declared as fixed-size arrays (plain pointers, for
example) are not checked at all.

Deliberately out of scope: macro-sized arrays, casts, variadic argument
mismatches and anything needing real type inference. Those are the compiler's
job; this stage must stay deterministic and fast.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE_SUFFIXES = {".c", ".h"}

RULES = {
    "array-index-bound": "constant array index outside the declared object",
    "array-index-sizeof": "sizeof-derived index is one past the end",
    "pointer-arith-oob": "pointer arithmetic past the declared object",
    "loop-off-by-one": "loop bound <= element count indexes one past the end",
    "memcpy-overflow": "copy length exceeds the destination array capacity",
    "string-initializer-overflow": "string literal does not fit the array",
}

# Statements that start with these words are never declarations, even though
# the word is followed by something that looks like a declared name.
STATEMENT_KEYWORDS = {
    "return", "if", "else", "while", "for", "do", "switch", "case", "default",
    "goto", "break", "continue", "sizeof", "typeof", "offsetof", "asm",
    "__asm__", "static_assert", "_Static_assert", "typedef",
}

# Type specifiers and storage classes that may precede a declarator. Anything
# else in that position (a variable, an operator) means the ``name[size]``
# token is an expression, not a declaration.
TYPE_KEYWORDS = {
    "char", "short", "int", "long", "float", "double", "void", "signed",
    "unsigned", "const", "volatile", "static", "extern", "register", "auto",
    "inline", "restrict", "__restrict", "struct", "union", "enum", "_Bool",
    "bool", "size_t", "ssize_t", "wchar_t", "va_list", "auto",
}

# Characters that may not appear between the statement boundary and a declared
# name. Operators and argument lists mean the ``name[size]`` token is a use.
NON_DECLARATORS = set("=(),+-/<>!&|;:?[]{}\\\"'")

# Declaration contexts: a statement start, a block brace, a parameter list or a
# comma continuing the current declaration. In a call argument such as
# ``f(a, buf[3])`` the name is not preceded by a type token, so the pattern
# cannot match; the prefix filter below re-checks that.
DECL_RE = re.compile(
    r"(?:^|[;{}(,])[ \t\n]*((?:[A-Za-z_]\w*[\s*]+)+)([A-Za-z_]\w*)\s*\[\s*(\d+)\s*\]",
    re.MULTILINE,
)
# ``char a[4], b[8];`` - the type is inherited by the later declarators.
INHERITED_DECL_RE = re.compile(
    r",[ \t\n]*\*?[ \t\n]*([A-Za-z_]\w*)\s*\[\s*(\d+)\s*\]"
)

LOOP_RE = re.compile(
    r"\bfor\s*\(\s*(?:[A-Za-z_]\w*[\s*]+)?([A-Za-z_]\w*)\s*=\s*[^;()]*;"
    r"\s*\1\s*<=\s*([^;()]+?)\s*;"
)
COPY_RE = re.compile(
    r"\b((?:__builtin_)?(?:memcpy|memmove|memset|strncpy|strncat|snprintf|vsnprintf))\s*\("
    r"\s*([A-Za-z_]\w*)\s*,[^,;]*?,\s*(0[xX][0-9a-fA-F]+|\d+)\s*[,)]"
)
STRING_INIT_RE = re.compile(
    r"\bchar\s+([A-Za-z_]\w*)\s*\[\s*(\d+)\s*\]\s*=\s*"
    r"(?:L|u8|u|U)?\"((?:[^\"\\\n]|\\.)*)\""
)


@dataclass(frozen=True)
class Finding:
    """One definite out-of-bounds access."""

    file: str
    line: int
    column: int
    rule: str
    message: str

    def key(self) -> str:
        return f"{self.file}:{self.line}:{self.rule}"


@dataclass(frozen=True)
class Array:
    """A fixed-size array ``T name[size]`` in one scope."""

    name: str
    size: int
    line: int
    scope: int = -1  # -1 = file scope, >= 0 = index of the enclosing function
    declarators: tuple[tuple[int, int], ...] = ()


def mask_comments_and_literals(text: str) -> str:
    """Blank comments and string/char literals, keeping offsets and newlines."""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        char = text[i]
        if char == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                out[i] = " "
                i += 1
        elif char == "/" and i + 1 < n and text[i + 1] == "*":
            out[i] = out[i + 1] = " "
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                if text[i] != "\n":
                    out[i] = " "
                i += 1
            if i < n:
                out[i] = " "
                if i + 1 < n:
                    out[i + 1] = " "
                i += 2
        elif char in "\"'":
            quote = char
            out[i] = " "
            i += 1
            while i < n:
                if text[i] == "\\":
                    out[i] = " "
                    i += 1
                    if i < n:
                        if text[i] != "\n":
                            out[i] = " "
                        i += 1
                    continue
                if text[i] == quote:
                    out[i] = " "
                    i += 1
                    break
                if text[i] != "\n":
                    out[i] = " "
                i += 1
        else:
            i += 1
    return "".join(out)


def line_of(text: str, offset: int) -> tuple[int, int]:
    line = text.count("\n", 0, offset) + 1
    column = offset - (text.rfind("\n", 0, offset) + 1) + 1
    return line, column


def parse_int(token: str) -> int:
    return int(token, 0)


def function_bodies(code: str) -> list[tuple[int, int]]:
    """Return the ``{ ... }`` spans of top-level function definitions."""
    bodies: list[tuple[int, int]] = []
    depth = 0
    start = -1
    for offset, char in enumerate(code):
        if char == "{":
            if depth == 0:
                start = offset
            depth += 1
        elif char == "}":
            if depth > 0:
                depth -= 1
            if depth == 0 and start >= 0:
                # A function body follows its parameter list, so the text
                # before the brace ends with ')'. File-scope struct and array
                # initialisers do not.
                if code[max(0, start - 400):start].rstrip().endswith(")"):
                    bodies.append((start, offset + 1))
                start = -1
    return bodies


def scope_at(bodies: list[tuple[int, int]], offset: int) -> int:
    for index, (start, end) in enumerate(bodies):
        if start <= offset < end:
            return index
    return -1


def is_declaration_match(code: str, match: re.Match) -> bool:
    """True when a DECL_RE match is a declaration, not a call/expression.

    The prefix must consist of type specifiers only: a storage class, a
    qualifier, a built-in type, a ``*_t`` type, an upper-case type name (the
    project's ``UINT32``/``Value`` convention) or the tag of a
    ``struct``/``union``/``enum``. In ``(b0 * p[0])`` the prefix is ``b0 *``,
    which fails this test, so an expression cannot pose as a declarator.
    """
    prefix = match.group(1)
    tokens = re.findall(r"[A-Za-z_]\w*", prefix)
    if not tokens or any(char in NON_DECLARATORS for char in prefix):
        return False
    previous = ""
    for token in tokens:
        if token in TYPE_KEYWORDS or token.endswith("_t") or token[0].isupper():
            previous = token
            continue
        if previous in {"struct", "union", "enum"}:
            previous = token
            continue
        return False
    return True


def statement_start(code: str, offset: int) -> int:
    index = offset
    while index > 0:
        index -= 1
        if code[index] in ";{}":
            return index + 1
    return 0


def depth_in(code: str, start: int, end: int) -> int:
    depth = 0
    for char in code[start:end]:
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
    return depth


def declarations(code: str) -> list[Array]:
    """Collect fixed-size array declarations, with every declarator span."""
    bodies = function_bodies(code)
    spans: dict[tuple[str, int], list[tuple[int, int]]] = {}
    widest: dict[tuple[str, int], Array] = {}

    def record(name: str, size: int, start: int, end: int) -> None:
        scope = scope_at(bodies, start)
        key = (name, scope)
        spans.setdefault(key, []).append((start, end))
        previous = widest.get(key)
        if previous is None or size > previous.size:
            widest[key] = Array(name, size, line_of(code, start)[0], scope)

    typed: list[re.Match] = [
        match for match in DECL_RE.finditer(code) if is_declaration_match(code, match)
    ]
    for match in typed:
        record(match.group(2), int(match.group(3)), match.start(2), match.end())

    # ``char a[4], b[8];``: the comma-separated declarators inherit the type.
    # Only accept such a match when (a) the enclosing statement already
    # contains an explicit typed declarator and (b) the comma sits at the
    # statement's own nesting level, so call arguments such as
    # ``printf("%s", argv[1])`` and initialiser lists cannot be mistaken for
    # declarations.
    for match in INHERITED_DECL_RE.finditer(code):
        start = statement_start(code, match.start())
        if depth_in(code, start, match.start()) != 0:
            continue
        if not any(start <= typed_match.start() < match.start() for typed_match in typed):
            continue
        record(match.group(1), int(match.group(2)), match.start(1), match.end())

    return [
        Array(array.name, array.size, array.line, array.scope, tuple(spans[key]))
        for key, array in widest.items()
    ]


def is_declarator(array: Array, offset: int) -> bool:
    return any(start <= offset < end for start, end in array.declarators)


def resolve(arrays: dict[str, list[Array]], name: str, scope: int) -> Array | None:
    """Pick the declaration a use of `name` refers to, or None if unknown."""
    candidates = arrays.get(name)
    if not candidates:
        return None
    local = [item for item in candidates if item.scope == scope]
    if local:
        return max(local, key=lambda item: item.size)
    if scope != -1:
        globals_ = [item for item in candidates if item.scope == -1]
        if globals_:
            return max(globals_, key=lambda item: item.size)
    return None


def index_findings(
    code: str, rel: str, arrays: dict[str, list[Array]], bodies: list[tuple[int, int]]
) -> list[Finding]:
    findings: list[Finding] = []
    seen: set[tuple[str, int, str]] = set()

    for name, declarations_of_name in arrays.items():
        escaped = re.escape(name)
        # sizeof-derived index: the closing bracket of the inner sizeof() would
        # cut the generic ``name[...]`` pattern short, so it gets its own scan.
        sizeof_pattern = (
            rf"(?<![\w.>]){escaped}\s*\[\s*sizeof\s*\(\s*{escaped}\s*\)\s*/\s*"
            rf"sizeof\s*\(\s*(?:\*\s*{escaped}|{escaped}\s*(?:\[\s*0\s*\])?)\s*\)\s*\]"
        )
        for match in re.finditer(sizeof_pattern, code):
            if any(is_declarator(item, match.start()) for item in declarations_of_name):
                continue
            array = resolve(arrays, name, scope_at(bodies, match.start()))
            if array is None:
                continue
            line, column = line_of(code, match.start())
            findings.append(Finding(
                rel, line, column, "array-index-sizeof",
                f"'{array.name}[sizeof({array.name})/sizeof({array.name}[0])]' is "
                f"one past the end of '{array.name}[{array.size}]'; subtract one "
                f"or use '< size'",
            ))

        for match in re.finditer(rf"(?<![\w.>]){escaped}\s*\[\s*(-?\d+|0[xX][0-9a-fA-F]+)\s*\]", code):
            if any(is_declarator(item, match.start()) for item in declarations_of_name):
                continue
            array = resolve(arrays, name, scope_at(bodies, match.start()))
            if array is None:
                continue
            index = match.group(1)
            value = parse_int(index)
            if 0 <= value < array.size:
                continue
            line, column = line_of(code, match.start())
            dedupe = ("array-index-bound", line, index)
            if dedupe in seen:
                continue
            seen.add(dedupe)
            findings.append(Finding(
                rel, line, column, "array-index-bound",
                f"'{array.name}[{index}]' indexes outside "
                f"'{array.name}[{array.size}]' declared at line {array.line}",
            ))
    return findings


def pointer_arith_findings(
    code: str, rel: str, arrays: dict[str, list[Array]], bodies: list[tuple[int, int]]
) -> list[Finding]:
    findings: list[Finding] = []
    for name in arrays:
        patterns = (
            rf"\*\s*\(\s*{re.escape(name)}\s*\+\s*(\d+|0[xX][0-9a-fA-F]+)\s*\)",
            rf"{re.escape(name)}\s*\+\s*(\d+|0[xX][0-9a-fA-F]+)\s*\)\s*\[",
        )
        for pattern in patterns:
            for match in re.finditer(pattern, code):
                offset = parse_int(match.group(1))
                array = resolve(arrays, name, scope_at(bodies, match.start()))
                if array is None or offset <= array.size:
                    continue
                line, column = line_of(code, match.start())
                findings.append(Finding(
                    rel, line, column, "pointer-arith-oob",
                    f"pointer arithmetic by {match.group(1)} leaves "
                    f"'{array.name}[{array.size}]' declared at line {array.line}",
                ))
    return findings


def block_after(code: str, offset: int) -> tuple[int, int]:
    """Return the [start, end) span of the statement/block following offset."""
    i = offset
    while i < len(code) and code[i].isspace():
        i += 1
    if i < len(code) and code[i] == "{":
        depth = 0
        for j in range(i, len(code)):
            if code[j] == "{":
                depth += 1
            elif code[j] == "}":
                depth -= 1
                if depth == 0:
                    return i, j + 1
        return i, len(code)
    end = code.find(";", i)
    return i, len(code) if end < 0 else end + 1


def loop_findings(
    code: str, rel: str, arrays: dict[str, list[Array]], bodies: list[tuple[int, int]]
) -> list[Finding]:
    findings: list[Finding] = []
    for header in LOOP_RE.finditer(code):
        variable, bound_text = header.group(1), " ".join(header.group(2).split())
        body = code[slice(*block_after(code, header.end()))]
        line, column = line_of(code, header.start())
        for name in arrays:
            if not re.search(
                rf"(?<![\w.>]){re.escape(name)}\s*\[\s*{re.escape(variable)}\s*\]", body
            ):
                continue
            array = resolve(arrays, name, scope_at(bodies, header.start()))
            if array is None:
                continue
            limit = None
            if re.fullmatch(r"\d+|0[xX][0-9a-fA-F]+", bound_text):
                limit = parse_int(bound_text)
            elif re.fullmatch(
                rf"sizeof\s*\(\s*{re.escape(name)}\s*\)\s*/"
                rf"\s*sizeof\s*\(\s*(\*?\s*{re.escape(name)}\s*(\[\s*0\s*\])?)\s*\)",
                bound_text,
            ):
                limit = array.size
            if limit is not None and limit >= array.size:
                findings.append(Finding(
                    rel, line, column, "loop-off-by-one",
                    f"loop runs while '{variable} <= {bound_text}' but reads "
                    f"'{array.name}[{variable}]' of '{array.name}[{array.size}]' "
                    f"declared at line {array.line}",
                ))
    return findings


def copy_findings(
    code: str, rel: str, arrays: dict[str, list[Array]], bodies: list[tuple[int, int]]
) -> list[Finding]:
    findings: list[Finding] = []
    for match in COPY_RE.finditer(code):
        function, name, length_text = match.group(1), match.group(2), match.group(3)
        array = resolve(arrays, name, scope_at(bodies, match.start()))
        if array is None:
            continue
        length = parse_int(length_text)
        if length <= array.size:
            continue
        line, column = line_of(code, match.start(1))
        findings.append(Finding(
            rel, line, column, "memcpy-overflow",
            f"{function}() writes {length} bytes into '{name}[{array.size}]' "
            f"declared at line {array.line}",
        ))
    return findings


def escape_length(literal: str) -> int:
    """Length in bytes of a C string literal body, as the compiler sees it."""
    length = 0
    i = 0
    while i < len(literal):
        if literal[i] != "\\":
            length += 1
            i += 1
            continue
        i += 1
        if i >= len(literal):
            break
        if literal[i] in "01234567":
            digits = 1
            while digits < 3 and i + 1 < len(literal) and literal[i + 1] in "01234567":
                i += 1
                digits += 1
            length += 1
        elif literal[i] == "x":
            while i + 1 < len(literal) and literal[i + 1] in "0123456789abcdefABCDEF":
                i += 1
            length += 1
        else:
            length += 1
        i += 1
    return length


def string_findings(raw: str, rel: str) -> list[Finding]:
    findings: list[Finding] = []
    for match in STRING_INIT_RE.finditer(raw):
        name, size_text, literal = match.group(1), match.group(2), match.group(3)
        size = int(size_text)
        needed = escape_length(literal) + 1  # + '\0'
        if needed > size:
            line, column = line_of(raw, match.start(1))
            findings.append(Finding(
                rel, line, column, "string-initializer-overflow",
                f"'{name}[{size}]' cannot hold the {needed}-byte literal "
                f"(including the terminator)",
            ))
    return findings


def analyze_text(text: str, rel: str) -> list[Finding]:
    """Run every rule over one translation unit."""
    code = mask_comments_and_literals(text)
    bodies = function_bodies(code)
    arrays: dict[str, list[Array]] = {}
    for array in declarations(code):
        arrays.setdefault(array.name, []).append(array)
    findings: list[Finding] = []
    findings += index_findings(code, rel, arrays, bodies)
    findings += pointer_arith_findings(code, rel, arrays, bodies)
    findings += loop_findings(code, rel, arrays, bodies)
    findings += copy_findings(code, rel, arrays, bodies)
    findings += string_findings(text, rel)
    unique = {finding.key(): finding for finding in findings}
    return sorted(unique.values(), key=lambda item: (item.file, item.line, item.rule))


def analyze_file(path: Path, relative_to: Path = ROOT) -> list[Finding]:
    try:
        rel = str(path.resolve().relative_to(relative_to))
    except ValueError:
        rel = str(path)
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        return [Finding(rel, 0, 0, "read-error", f"cannot read file: {exc}")]
    return analyze_text(text, rel)


def analyze(paths: list[Path], relative_to: Path = ROOT) -> list[Finding]:
    findings: list[Finding] = []
    for path in paths:
        findings += analyze_file(path, relative_to)
    return sorted(findings, key=lambda item: (item.file, item.line, item.rule))


def tracked_sources() -> list[Path]:
    result = subprocess.run(
        ["git", "ls-files", "-z", "*.c", "*.h"],
        cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        return []
    return [ROOT / item for item in result.stdout.split("\0") if item]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Definite out-of-bounds access check for the Novus C sources."
    )
    parser.add_argument("paths", nargs="*", help="files to analyze (default: tracked *.c/*.h)")
    parser.add_argument("--json", action="store_true", help="print findings as JSON")
    args = parser.parse_args(argv)

    paths = [Path(item) for item in args.paths] or tracked_sources()
    paths = [path for path in paths if path.suffix in SOURCE_SUFFIXES and path.is_file()]
    findings = analyze(paths)

    if args.json:
        print(json.dumps([asdict(item) for item in findings], indent=2, ensure_ascii=False))
    else:
        for item in findings:
            print(f"{item.file}:{item.line}:{item.column}: {item.rule}: {item.message}")
    print(f"static-analysis: {len(findings)} finding(s) in {len(paths)} file(s)", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    raise SystemExit(main())
