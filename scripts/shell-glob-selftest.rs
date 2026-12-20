//! 宿主机用例：shell 的 glob 匹配（`*` / `?` / `[…]`）。
//!
//! 直接编译 `apps/src/shell/path.rs`（`ls`/`cp`/`rm` 的展开与 `find -name`
//! 共用的同一份代码），把 `scripts/shell-glob-cases.tsv` 里的每一条喂进去。
//! 期望列不是手写的：它由 `scripts/shell-glob-oracle.py` 用 Python 的
//! `fnmatch.fnmatchcase()` 现算，等于拿一份独立实现对表。
//!
//! 表里最要紧的是方括号集合：旧实现只认 `*` 和 `?`，`[ab]*` 这样的模式会被
//! 当成以 `[` 开头的字面名字，于是 `ls [abc]*`、`find . -name '*.[ch]'`
//! 一律「没有匹配」。
//!
//! 编译方式见 scripts/shell-glob-selftest.sh。

#[path = "../apps/src/shell/path.rs"]
#[allow(dead_code)]
mod path;

use path::{glob_match, glob_match_ci};

fn main() {
    let mut checks = 0u32;
    let mut fails = 0u32;

    for line in include_str!("shell-glob-cases.tsv").lines() {
        if line.starts_with('#') || line.is_empty() {
            continue;
        }
        let mut cols = line.split('\t');
        let pattern = cols.next().unwrap_or("");
        let name = cols.next().unwrap_or("");
        let want = cols.next().unwrap_or("") == "1";
        checks += 1;
        let got = glob_match(pattern.as_bytes(), name.as_bytes());
        if got != want {
            fails += 1;
            println!(
                "FAIL pattern={:?} name={:?} want={} got={}",
                pattern, name, want, got
            );
        }
    }

    // `find -iname` folds ASCII case; the table only covers sensitive matches.
    let folded: &[(&str, &str, bool)] = &[
        ("*.TXT", "a.txt", true),
        ("README*", "readme.md", true),
        ("[A-C]?.log", "b1.log", true),
        ("[!a]?", "Ab", true),
    ];
    for &(pattern, name, want) in folded {
        checks += 1;
        let got = glob_match_ci(pattern.as_bytes(), name.as_bytes(), true);
        if got != want {
            fails += 1;
            println!(
                "FAIL (insensitive) pattern={:?} name={:?} want={} got={}",
                pattern, name, want, got
            );
        }
    }

    // A `?` is one codepoint, not one byte: a three-byte name must not need
    // three `?`. The table covers this through the 中 rows, keep an explicit
    // one so the intent survives the table being regenerated.
    checks += 1;
    if !glob_match("?.txt".as_bytes(), "中.txt".as_bytes()) {
        fails += 1;
        println!("FAIL: '?' must consume a whole UTF-8 codepoint");
    }
    checks += 1;
    if glob_match("??.txt".as_bytes(), "中.txt".as_bytes()) {
        fails += 1;
        println!("FAIL: '?' must not match one byte of a multibyte codepoint");
    }

    println!("shell-glob-selftest: {} cases, {} failures", checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}
