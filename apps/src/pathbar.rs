//! 文件管理器地址栏的编辑状态与路径解析（纯逻辑，宿主机用例直接编译这一份）。
//!
//! 地址栏以前只是一块画出来的文字：点进去、打字、回车，什么都不发生，想
//! 进某个目录只能靠侧栏、双击或「上级」一级一级走。它长着输入框的样子
//! （白底、圆角边框、里面一行路径），所以每台机器上第一个反馈都是「地址
//! 栏打不了字」。这里把它做成真的可编辑：点进去等于全选（和浏览器地址栏
//! 一样的语义，第一个字符替换旧路径），退格删一个字符而不是「返回上级」，
//! 回车把输入的路径交给文件系统、Esc 放弃。
//!
//! 解析规则只有三条：去掉两端空白；`/` 开头是绝对路径，否则相对当前目录
//! 拼接；重斜杠折叠成一个，末尾的斜杠去掉（根除外）。路径本身不做点段折
//! 叠——`..` 交给文件系统，这里不发明一套第二套规则。

/// 地址栏能装下的最长路径（与 fileman 的 PATH_CAP 一致，含结尾不用的空间）。
pub const CAP: usize = 128;

/// 打印字符：不是 ASCII 控制符，也不是 DEL。路径里可以有中文，所以只拦这些。
fn printable(s: &str) -> bool {
    s.as_bytes().iter().all(|&b| b >= 0x20 && b != 0x7f)
}

/// 一行可编辑的路径。
#[derive(Clone, Copy)]
pub struct Bar {
    buf: [u8; CAP],
    len: usize,
    all: bool,
}

impl Bar {
    pub const fn new() -> Bar {
        Bar { buf: [0u8; CAP], len: 0, all: false }
    }

    /// 点进地址栏：用当前路径填满，并置为「全选」。装不下时截到最后一个
    /// 完整的字符——宁可从根往后少几个字节，也不要留下半个 UTF-8 字符。
    pub fn start(&mut self, cur: &str) {
        let mut n = cur.len().min(CAP - 1);
        while n > 0 && !cur.is_char_boundary(n) {
            n -= 1;
        }
        self.buf[..n].copy_from_slice(&cur.as_bytes()[..n]);
        self.buf[n..].fill(0);
        self.len = n;
        self.all = n > 0;
    }

    pub fn text(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// 是否处于「全选」：此时第一个字符整行替换、退格清空整行。
    pub fn select_all(&self) -> bool {
        self.all
    }

    pub fn clear(&mut self) {
        self.len = 0;
        self.all = false;
        self.buf.fill(0);
    }

    /// 追加一段文字（全选时先替换）。装不下、含控制符或空串返回 false，
    /// 且不改动已有内容：半截路径会把用户带到另一个目录，不如不进去。
    pub fn insert(&mut self, s: &str) -> bool {
        if s.is_empty() || !printable(s) {
            return false;
        }
        if self.all {
            self.len = 0;
            self.all = false;
        }
        if self.len + s.len() > CAP - 1 {
            return false;
        }
        self.buf[self.len..self.len + s.len()].copy_from_slice(s.as_bytes());
        self.len += s.len();
        true
    }

    /// 退格：删掉最后一个字符（中文按一个字符算）；全选时清空整行。
    pub fn back(&mut self) -> bool {
        if self.all {
            let had = self.len > 0;
            self.clear();
            return had;
        }
        if self.len == 0 {
            return false;
        }
        let mut n = self.len - 1;
        while n > 0 && self.buf[n] & 0xc0 == 0x80 {
            n -= 1;
        }
        self.len = n;
        self.buf[n..].fill(0);
        true
    }

    /// Delete：没有光标，视觉上和退格一样删行尾那个字符。
    pub fn del(&mut self) -> bool {
        self.back()
    }
}

/// 把地址栏输入解析成一条绝对路径，写进 `out`，返回长度。
///
/// `cur` 是当前目录（空的、或不是 `/` 开头时按根处理）。空输入、控制符、
/// 装不下都返回 None——调用方报「路径为空」而不是把一个截断的路径拿去查。
pub fn resolve(cur: &str, typed: &str, out: &mut [u8; CAP]) -> Option<usize> {
    let typed = typed.trim_matches(|c| c == ' ' || c == '\t');
    if typed.is_empty() || !printable(typed) {
        return None;
    }
    let mut raw = [0u8; CAP * 2];
    let mut rn = 0usize;

    if !typed.starts_with('/') {
        let base = if cur.starts_with('/') { cur } else { "/" };
        /* 当前目录末尾的斜杠不重复：下面还会再补一个分隔符。 */
        let mut bn = base.len();
        while bn > 1 && base.as_bytes()[bn - 1] == b'/' {
            bn -= 1;
        }
        if bn * 2 > raw.len() {
            return None;
        }
        raw[..bn].copy_from_slice(&base.as_bytes()[..bn]);
        rn = bn;
        raw[rn] = b'/';
        rn += 1;
    }
    if rn + typed.len() > raw.len() {
        return None;
    }
    raw[rn..rn + typed.len()].copy_from_slice(typed.as_bytes());
    rn += typed.len();

    /* 折叠重斜杠、去掉末尾斜杠，但保底一个 '/'。 */
    out[0] = b'/';
    let mut n = 1usize;
    for &b in &raw[..rn] {
        if b == b'/' {
            if out[n - 1] != b'/' {
                if n == CAP - 1 {
                    return None;
                }
                out[n] = b;
                n += 1;
            }
            continue;
        }
        if n == CAP - 1 {
            return None;
        }
        out[n] = b;
        n += 1;
    }
    if n > 1 && out[n - 1] == b'/' {
        n -= 1;
    }
    Some(n)
}
