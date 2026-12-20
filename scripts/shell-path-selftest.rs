//! 宿主机用例：shell 的路径折叠（`apps/src/shell/path.rs::normalize`）。
//!
//! `normalize` 是 nsh 里每一条命令共用的那一层：`cd`、`ls`、`cp`、`mv`、
//! `rm`、`cat` 都先把参数交给它变成绝对路径，再下发给内核。它错了，错的
//! 不是一个命令，而是全部命令。
//!
//! 本轮钉住的是 `~` 的展开规则：只有 `~` 和 `~/...` 是 home，`~name` 是
//! 别人的 home。这个系统没有用户库可以查，所以 `~name` 只能当普通相对名。
//! 以前 `~name` 被当成 home 再拼上 name：home 为 `/Users/alice` 时
//! `~bob` 变成 `/Users/alice/bob`（这一份实现拼之前去掉了 `~`），而
//! `Shell::abs_path()` 那一份是同一种错误的另一个版本 —— 它不去掉分隔符，
//! `~bob` 变成 `/Users/alicebob`。用户打了一个不存在的用户名，shell 却把
//! 他送进另一个目录，还一声不响。
//!
//! 编译方式见 scripts/shell-path-selftest.sh。

#[path = "../apps/src/shell/path.rs"]
mod path;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    /// 折叠一次并和期望串比较。`want == None` 表示「应当拒绝（返回 0）」。
    fn case(&mut self, cwd: &str, input: &str, want: Option<&str>) {
        let mut out = [0u8; path::PATH_MAX];
        let n = path::normalize(cwd.as_bytes(), input.as_bytes(), &mut out);
        self.checks += 1;
        match want {
            Some(w) => {
                let got = core::str::from_utf8(&out[..n]).unwrap_or("");
                if n == 0 || got != w {
                    self.fails += 1;
                    println!(
                        "FAIL cwd={:?} in={:?} want={:?} got={:?} (n={})",
                        cwd, input, w, got, n
                    );
                }
            }
            None => {
                if n != 0 {
                    self.fails += 1;
                    let got = core::str::from_utf8(&out[..n]).unwrap_or("");
                    println!("FAIL cwd={:?} in={:?} want=refused got={:?}", cwd, input, got);
                }
            }
        }
    }

    /// `~name` 不许被拼成 home 加名字 —— 两种拼法都不许，所以这里不看
    /// 具体结果，只要求「不等于任何一个被 home 污染的版本」。
    fn not_home_glued(&mut self, cwd: &str, input: &str, bad: &[&str]) {
        let mut out = [0u8; path::PATH_MAX];
        let n = path::normalize(cwd.as_bytes(), input.as_bytes(), &mut out);
        self.checks += 1;
        let got = core::str::from_utf8(&out[..n]).unwrap_or("");
        if bad.contains(&got) {
            self.fails += 1;
            println!("FAIL cwd={:?} in={:?} produced home-glued {:?}", cwd, input, got);
        }
    }

    fn done(&self, name: &str) {
        println!("[{}] {} checks, {} failures", name, self.checks, self.fails);
        if self.fails != 0 {
            std::process::exit(1);
        }
    }
}

fn main() {
    const HOME: &str = "/Users/alice";
    let mut r = Runner::new();

    /* ---- `~` 的三种合法形状 ---- */
    r.case(HOME, "~", Some(HOME));
    r.case(HOME, "~/", Some(HOME));
    r.case("/", "~", Some(HOME));
    r.case(HOME, "~/docs", Some("/Users/alice/docs"));
    r.case(HOME, "~/docs/../x", Some("/Users/alice/x"));
    r.case("//", "~", Some(HOME));
    r.case("/Users/alice/docs", "~/a/b", Some("/Users/alice/a/b"));

    /* ---- `~name` 不是 home：当成普通相对名，让文件系统去说「没有这个
     * 目录」，而不是把它折叠进 home ---- */
    r.case(HOME, "~bob", Some("/Users/alice/~bob"));
    r.case(HOME, "~bob/x", Some("/Users/alice/~bob/x"));
    r.case("/", "~root", Some("/~root"));
    r.case(HOME, "~alice/x", Some("/Users/alice/~alice/x"));
    /* 回归断言：`~bob` 既不许变成 `/Users/alicebob`（abs_path 那种拼法），
     * 也不许变成 `/Users/alice/bob`（去掉 `~` 的那种拼法）。 */
    r.not_home_glued(HOME, "~bob", &["/Users/alicebob", "/Users/alice/bob"]);
    r.not_home_glued(HOME, "~bob/x", &["/Users/alicebob/x", "/Users/alice/bob/x"]);
    r.not_home_glued("/", "~root", &["/root"]);

    /* ---- 普通的相对与绝对路径（防止改动带坏折叠本身） ---- */
    r.case("/", "/", Some("/"));
    r.case("/", "//", Some("/"));
    r.case("/a/b", "..", Some("/a"));
    r.case("/a/b", "../..", Some("/"));
    r.case("/a/b", "../../..", Some("/"));
    r.case("/x/y/z", "../../..", Some("/"));
    r.case("/x/y/z", ".././c", Some("/x/y/c"));
    r.case("/x", "a//b/./c/", Some("/x/a/b/c"));
    r.case("/x", "a/b/", Some("/x/a/b"));
    r.case("/", "a", Some("/a"));
    r.case("/a/b", "/c/../d", Some("/d"));
    r.case("/a", "", Some("/a"));
    r.case("/a", ".", Some("/a"));
    r.case("/a", "./", Some("/a"));
    r.case("/a/b", "c/../../d", Some("/a/d"));

    /* ---- 缓冲区不够时拒绝，而不是给一个前缀 ---- */
    let mut small = [0u8; 4];
    let n = path::normalize(b"/", b"/abcdef", &mut small);
    r.checks += 1;
    if n != 0 {
        r.fails += 1;
        println!("FAIL short out buffer accepted, n={}", n);
    }
    let mut empty: [u8; 0] = [];
    let n = path::normalize(b"/", b"/a", &mut empty);
    r.checks += 1;
    if n != 0 {
        r.fails += 1;
        println!("FAIL empty out buffer accepted, n={}", n);
    }

    r.done("SHELL-PATH");
}
