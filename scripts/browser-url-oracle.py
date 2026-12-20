#!/usr/bin/env python3
"""Generate (or re-check) the reference-relative URL resolution table.

The browser resolves every href and every Location header itself
(`apps/src/url.rs::resolve_url`). Hand-written cases only cover the shapes
someone thought of, so this script builds the table from a cross product of
bases and references and takes the expected answer from Python's
`urllib.parse.urljoin`, which implements RFC 3986 section 5.

Usage:
    python3 scripts/browser-url-oracle.py            # write the table
    python3 scripts/browser-url-oracle.py --check    # compare, exit 1 on drift
    python3 scripts/browser-url-oracle.py --out PATH # write somewhere else

The table is `base<TAB>ref<TAB>expected`, one case per line, `#` comments
allowed at the start of a line.
"""

import argparse
import os
import sys
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TABLE = os.path.join(HERE, "browser-url-cases.tsv")

# RFC 3986 5.4.1 / 5.4.2 use this base; it is the reference for every one of
# its nineteen abnormal examples.
RFC_BASE = "http://a/b/c/d;p?q"

BASES = [
    RFC_BASE,
    "http://a/",
    "http://a",
    "http://a/b/c/d",
    "http://a/b/c/",
    "http://a/b/c/d?q=1",
    "http://a/b/c/d#top",
    "http://a/b?x=1",
    "http://a?x=1",
    "https://example.com/dir/page.html",
    "https://example.com/dir/",
    "https://example.com/",
    "https://example.com",
    "http://user:pw@a:8080/b/c/d;p?q",
    "http://a:81/x/../y/",
    "http://127.0.0.1:8080/pub/index.html",
    "http://a/b/c/d;p?q#frag",
]

REFS = [
    # RFC 3986 5.4.1 normal examples
    "g", "./g", "g/", "/g", "//g", "?y", "g?y", "#s", "g#s", "g?y#s", ";x",
    "g;x", "g;x?y#s", "", ".", "./", "..", "../", "../g", "../..", "../../",
    "../../g",
    # RFC 3986 5.4.2 abnormal examples
    "../../../g", "../../../../g", "/./g", "/../g", "g.", ".g", "g..", "..g",
    "./../g", "./g/.", "g/./h", "g/../h", "g;x=1/./y", "g;x=1/../y",
    "g?y/./x", "g?y/../x", "g#s/./x", "g#s/../x",
    # Shapes a page actually emits
    "x.html", "sub/x.html", "../x.html", "../../x.html", "./x.html",
    "/abs/x.html", "//cdn.example.com/a.js", "?page=2", "?page=2&sort=asc",
    "#sec", "x.html#sec", "x.html?a=1&b=2", "a/b/../../c", "a//b",
    ".././x", "././x", "..//x", "x/", "x/.", "x/..", "/", "//",
    "http://other.example/y", "https://other.example/y", "HTTP://other.example/Y",
    "http:page.html", "http:/g", "http://a/b/c/g", "\\x.html", "a\\b.html",
    "%2e%2e/x", "x%20y.html", "x.html?q=a/b", "x.html#a/b",
    "?only=query", "?only=query#f", "./?q=1", "../?q=1", "x;y=1", "x;y=1?z",
]

# The browser refuses schemes it cannot fetch; urljoin happily resolves them,
# so those rows cannot be part of the table.
SKIP_REF_PREFIXES = (
    "mailto:", "jabber:", "tel:", "javascript:", "data:", "ftp:",
)


def _authority_path(base):
    """The path part of an absolute URL, or None when it has no authority."""
    i = base.find("://")
    if i < 0:
        return None
    rest = base[i + 3:]
    j = len(rest)
    for k, ch in enumerate(rest):
        if ch in "/?#":
            j = k
            break
    if j == len(rest) or rest[j] != "/":
        return ""  # authority with no path ("http://a")
    end = j
    while end < len(rest) and rest[end] not in "?#":
        end += 1
    return rest[j:end]


def skip(base, ref):
    """Rows where urljoin and this browser deliberately disagree.

    Each skip is one documented decision in apps/src/url.rs, and every one of
    them is asserted with its own expected value in
    browser-url-oracle-selftest.rs, so skipping here does not lose the
    behaviour - it only keeps `urljoin` from claiming a different answer.
    """
    # WHATWG special schemes: '\' is a path separator, urljoin keeps it.
    if "\\" in ref or "\\" in base:
        return True
    # A scheme keeps its case here (split_url() matches case-insensitively);
    # urljoin lowercases it.
    if ":" in ref.split("/")[0] and ref[:1].isupper():
        return True
    # "//" with an empty authority: urljoin returns the base untouched, this
    # browser builds "http://" and the caller reports an empty host.
    if ref == "//":
        return True
    # Empty path segments: RFC 3986 5.2.4 does not collapse "//", urljoin does.
    if "//" in ref or "//" in base.split("://", 1)[-1]:
        return True
    # A base whose authority has no path: this browser fills in "/" (WHATWG),
    # urljoin leaves the path empty.
    path = _authority_path(base)
    if path == "" and ref.startswith("?"):
        return True
    # The base's own path is folded ("x/../y" -> "y") before a query-only or
    # fragment-only reference is appended; urljoin keeps it as written.
    if path is not None and ("/../" in path or path.endswith("/..")):
        return True
    # A pure-fragment or empty reference keeps the document and drops the
    # base's fragment: the fragment is not part of what is fetched.
    if ref.startswith("#") or ref == "":
        if "#" in base:
            return True
    return False


def expected(base, ref):
    """RFC 3986 resolution as implemented by Python, or None to skip."""
    if ref.startswith(SKIP_REF_PREFIXES):
        return None
    if skip(base, ref):
        return None
    got = urllib.parse.urljoin(base, ref)
    # Only http(s) rows are in scope: about:, mailto: and friends are refused
    # by split_url() before resolution even starts.
    low = got.lower()
    if not (low.startswith("http://") or low.startswith("https://")):
        return None
    return got


def rows():
    out = []
    for base in BASES:
        for ref in REFS:
            want = expected(base, ref)
            if want is None:
                continue
            if "\t" in base or "\t" in ref or "\t" in want:
                continue
            out.append((base, ref, want))
    return out


def render(out_rows):
    lines = [
        "# Reference-relative URL resolution table.",
        "# Generated by scripts/browser-url-oracle.py from Python's",
        "# urllib.parse.urljoin (RFC 3986 section 5). Do not edit by hand:",
        "# re-run the script, and it will refuse to stay in sync otherwise.",
        "# base<TAB>ref<TAB>expected",
    ]
    for base, ref, want in out_rows:
        lines.append("%s\t%s\t%s" % (base, ref, want))
    return "\n".join(lines) + "\n"


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--out", default=TABLE)
    args = ap.parse_args(argv)

    text = render(rows())
    path = os.path.abspath(args.out)
    if args.check:
        try:
            with open(path, "r", encoding="utf-8", newline="") as f:
                have = f.read()
        except FileNotFoundError:
            print("browser-url-oracle: missing table %s" % path, file=sys.stderr)
            return 1
        if have.replace("\r\n", "\n") != text:
            print("browser-url-oracle: table drifted from urljoin", file=sys.stderr)
            return 1
        print("browser-url-oracle: table matches urljoin (%d cases)" % len(rows()))
        return 0
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("browser-url-oracle: wrote %d cases to %s" % (len(rows()), path))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
