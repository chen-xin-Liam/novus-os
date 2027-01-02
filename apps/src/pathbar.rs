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

/// 一行可编辑的路径。`caret` 是插入点（0..=len，且总落在 UTF-8 边界上），
/// 方向键 / Home / End 移动它，插入和删除发生在它那里。
#[derive(Clone, Copy)]
pub struct Bar {
    buf: [u8; CAP],
    len: usize,
    caret: usize,
    all: bool,
}

impl Bar {
    pub const fn new() -> Bar {
        Bar { buf: [0u8; CAP], len: 0, caret: 0, all: false }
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
        self.caret = n;
        self.all = n > 0;
    }

    pub fn text(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }

    /// 插入点前面的那段文字：画光标时要按它的宽度定位。
    pub fn head(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.caret]).unwrap_or("")
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn caret(&self) -> usize {
        self.caret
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
        self.caret = 0;
        self.all = false;
        self.buf.fill(0);
    }

    /// 插入一段文字（全选时先替换），插在插入点处。装不下、含控制符或空串
    /// 返回 false，且不改动已有内容：半截路径会把用户带到另一个目录。
    ///
    /// 「不改动」也包括全选状态：以前先清掉整行再判容量，于是全选之后粘一段
    /// 超长的路径，容量检查失败返回 false，行里的路径却已经被清空——用户看到
    /// 的是「粘贴没反应」加一个空地址栏，回退也救不回来。容量先算，放不下就
    /// 原样保留选中和文字。
    pub fn insert(&mut self, s: &str) -> bool {
        if s.is_empty() || !printable(s) {
            return false;
        }
        let base = if self.all { 0 } else { self.len };
        if base + s.len() > CAP - 1 {
            return false;
        }
        if self.all {
            self.len = 0;
            self.caret = 0;
            self.all = false;
        }
        let at = self.caret;
        let tail = self.len - at;
        self.buf.copy_within(at..at + tail, at + s.len());
        self.buf[at..at + s.len()].copy_from_slice(s.as_bytes());
        self.len += s.len();
        self.caret += s.len();
        true
    }

    /// 退格：删掉插入点前面那个字符（中文按一个字符算）；全选时清空整行。
    pub fn back(&mut self) -> bool {
        if self.all {
            let had = self.len > 0;
            self.clear();
            return had;
        }
        if self.caret == 0 {
            return false;
        }
        let d = drop_last(&self.buf, self.caret);
        let n = self.caret - d;
        let tail = self.len - self.caret;
        self.buf.copy_within(self.caret..self.caret + tail, n);
        self.len -= d;
        self.caret = n;
        self.buf[self.len..].fill(0);
        true
    }

    /// Delete：删掉插入点后面的那个字符；全选时清空整行。
    pub fn del(&mut self) -> bool {
        if self.all {
            let had = self.len > 0;
            self.clear();
            return had;
        }
        if self.caret >= self.len {
            return false;
        }
        let mut end = self.caret + 1;
        while end < self.len && self.buf[end] & 0xc0 == 0x80 {
            end += 1;
        }
        let d = end - self.caret;
        let tail = self.len - end;
        self.buf.copy_within(end..end + tail, self.caret);
        self.len -= d;
        self.buf[self.len..].fill(0);
        true
    }

    /// 左箭头：全选时收起选择、插入点落到行首，否则往前挪一个字符。
    pub fn left(&mut self) -> bool {
        if self.all {
            self.all = false;
            self.caret = 0;
            return true;
        }
        if self.caret == 0 {
            return false;
        }
        let mut n = self.caret - 1;
        while n > 0 && self.buf[n] & 0xc0 == 0x80 {
            n -= 1;
        }
        self.caret = n;
        true
    }

    /// 右箭头：全选时收起选择、插入点落到行尾，否则往后挪一个字符。
    pub fn right(&mut self) -> bool {
        if self.all {
            self.all = false;
            self.caret = self.len;
            return true;
        }
        if self.caret >= self.len {
            return false;
        }
        let mut n = self.caret + 1;
        while n < self.len && self.buf[n] & 0xc0 == 0x80 {
            n += 1;
        }
        self.caret = n;
        true
    }

    /// Home：插入点移到行首（选择同时收起）。
    pub fn home(&mut self) -> bool {
        if !self.all && self.caret == 0 {
            return false;
        }
        self.all = false;
        self.caret = 0;
        true
    }

    /// End：插入点移到行尾（选择同时收起）。
    pub fn end(&mut self) -> bool {
        if !self.all && self.caret == self.len {
            return false;
        }
        self.all = false;
        self.caret = self.len;
        true
    }
}

/// `buf[..len]` 末尾那个字符占多少字节：1，加上它前面连续的续字节。
///
/// 退格一次删掉的应该是**一个字符**，不是一个字节。键盘送来的是 Unicode
/// 标量值，中文、emoji 都占多个字节；按字节删会在中间留下半个字符，后面
/// 的 `from_utf8` 失败，搜索框、地址栏都会出现「看着是空的、其实还剩几个
/// 匹配不到任何东西的字节」的状态。这里把「删多少」收成一处，地址栏和
/// 搜索框共用同一条规则。
pub fn drop_last(buf: &[u8], len: usize) -> usize {
    if len == 0 || len > buf.len() {
        return 0;
    }
    let mut n = len - 1;
    while n > 0 && buf[n] & 0xc0 == 0x80 {
        n -= 1;
    }
    len - n
}

/// 生成「name (n)」这一编号名字写进 `out`，返回长度；装不下返回 None。
///
/// 复制粘贴到同名文件已经存在的地方时要自动编号（和桌面系统一样），以前
/// 这段是 fileman 内联手写的，按**字节**把整个名字剪到 64 字节：名字里带
/// 中文时剪口可能落在字符中间，`from_utf8` 于是读出空串，候选名变成空名、
/// `join` 给出目录自己——`stat` 当然命中，于是 2..100 全被跳过，最后报
/// 「目标名称过长」，一次复制都做不成。这里只用 `out` 的容量作上限，并
/// 只在字符边界上截断，保证输出永远是合法 UTF-8。
///
/// 编号写在扩展名前面（`报告 (2).pdf`），不是挂在末尾（`报告.pdf (2)`）：
/// 后者在名字被截短的时候会先把 `.pdf` 剪掉，副本于是没有后缀——文件管理器
/// 靠后缀挑打开方式，一个没有后缀的副本双击就是「没有程序能打开」。罗马
/// 数字/字母编号用不到这里，`n` 永远是十进制。
pub fn numbered(name: &str, n: u32, out: &mut [u8]) -> Option<usize> {
    if n == 0 {
        return None;
    }
    let mut suffix = [0u8; 14];
    let mut sn = 0usize;
    suffix[sn] = b' ';
    sn += 1;
    suffix[sn] = b'(';
    sn += 1;
    let mut digits = [0u8; 10];
    let mut dn = 0usize;
    let mut v = n;

    loop {
        digits[dn] = b'0' + (v % 10) as u8;
        dn += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while dn > 0 {
        dn -= 1;
        suffix[sn] = digits[dn];
        sn += 1;
    }
    suffix[sn] = b')';
    sn += 1;
    if sn >= out.len() {
        return None;
    }
    let nb = name.as_bytes();
    /* 最后一个点分出的后缀。开头是点（`.bashrc`）和结尾是点（`名字.`）
     * 都不算扩展名：前者是隐藏文件，后者是空后缀。 */
    let mut ext_at = nb.len();
    let mut k = nb.len();
    while k > 0 {
        k -= 1;
        if nb[k] == b'.' {
            if k > 0 && k + 1 < nb.len() {
                ext_at = k;
            }
            break;
        }
    }
    /* 扩展名要留够位置，但主名至少留一个字节，否则会造出「 (2).pdf」
     * 这种整条名字只剩编号的东西。 */
    let mut keep_ext = 0usize;
    if ext_at < nb.len() && (nb.len() - ext_at) + sn + 1 <= out.len() {
        keep_ext = nb.len() - ext_at;
    }
    let mut stem_len = nb.len() - keep_ext;
    let mut room = out.len() - sn - keep_ext;
    let mut cut = stem_len.min(room);
    while cut > 0 && cut < stem_len && nb[cut] & 0xc0 == 0x80 {
        cut -= 1;
    }
    if cut == 0 && keep_ext > 0 {
        /* 只剩一个多字节字符的首字节位置：连主名的第一个字符都放不进去。
         * 这时宁可丢掉后缀，也不要留下「 (2).txt」这种整条名字只剩编号的
         * 东西——调用方拿它去 stat 会建出一个谁都不认识的空名文件。 */
        keep_ext = 0;
        stem_len = nb.len();
        room = out.len() - sn;
        cut = stem_len.min(room);
        while cut > 0 && cut < stem_len && nb[cut] & 0xc0 == 0x80 {
            cut -= 1;
        }
    }
    out[..cut].copy_from_slice(&nb[..cut]);
    out[cut..cut + sn].copy_from_slice(&suffix[..sn]);
    out[cut + sn..cut + sn + keep_ext].copy_from_slice(&nb[stem_len..]);
    Some(cut + sn + keep_ext)
}

/// Breadcrumb prefix lengths for an absolute path. The first entry is the
/// root (`1`, i.e. `/`), followed by the end offset of every path segment.
/// Example: `/Users/alice/Docs` -> `[1, 6, 12, 17]`. Returns the entry count.
pub const MAX_CRUMBS: usize = 16;

pub fn crumbs(path: &str, out: &mut [usize; MAX_CRUMBS]) -> usize {
    let b = path.as_bytes();
    if b.is_empty() || b[0] != b'/' {
        return 0;
    }
    let mut n = 0usize;
    out[n] = 1;
    n += 1;
    let mut i = 1usize;
    while i < b.len() && n < MAX_CRUMBS {
        while i < b.len() && b[i] == b'/' {
            i += 1;
        }
        if i >= b.len() {
            break;
        }
        let start = i;
        while i < b.len() && b[i] != b'/' {
            i += 1;
        }
        if i > start {
            out[n] = i;
            n += 1;
        }
    }
    n
}

/// The visible label of a breadcrumb ending at `prefix_len`.
pub fn crumb_label(path: &str, prefix_len: usize) -> &str {
    let mut end = prefix_len.min(path.len());
    while end > 1 && !path.is_char_boundary(end) {
        end -= 1;
    }
    if end <= 1 {
        return "/";
    }
    let head = &path[..end];
    let start = head.rfind('/').map(|i| i + 1).unwrap_or(0);
    &path[start..end]
}

/// `child` 是否落在 `parent` 目录的里面（严格包含，不含它自己）。
///
/// 复制/移动文件夹到它自己的子孙路径时，目标路径就长这样。以前没有这道
/// 检查：粘贴会把新目录先建在源目录里，再枚举源目录时把刚建的这个也算成
/// 待拷项，于是一层套一层直到深度上限——一次粘贴在源目录里留下 8 层嵌套
/// 目录和 8 份文件副本，只能靠删掉整棵子树才收得干净。`/Temp/AB` 不是
/// `/Temp/A` 的子路径，所以前缀之后那一个字节必须是分隔符 `/`。
pub fn inside(parent: &str, child: &str) -> bool {
    let pb = parent.as_bytes();
    let cb = child.as_bytes();
    /* 两端的末尾斜杠都不算名字的一部分："/Temp/A/" 和 "/Temp/A" 是同一个
     * 目录，一个不能算进另一个的里面。 */
    let trimmed = |b: &[u8]| {
        let mut n = b.len();
        while n > 0 && b[n - 1] == b'/' {
            n -= 1;
        }
        n
    };
    let pn = trimmed(pb);
    let cn = trimmed(cb);

    if parent.is_empty() {
        return false; /* 没有父目录，谈不上「在里面」 */
    }
    if pn == 0 {
        /* 根目录：任何以 '/' 开头、且不是根自己（"/" 或空串）的路径。 */
        return cn > 1 && cb[0] == b'/';
    }
    if cn <= pn || &cb[..pn] != &pb[..pn] {
        return false;
    }
    cb[pn] == b'/'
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

    /* 重斜杠、`.` 和 `..` 都在这里折掉，末尾不加斜杠，但保底一个 '/'。
     *
     * `.` / `..` 必须在这一层解决，不能指望后端：`/disk0/..` 只在该文件系统
     * 恰好存着一条 `..` 记录时才解析得出来。NovusFS、ext4、NTFS 都存，所以
     * 系统盘上一直看不出问题；FAT / exFAT 的根目录没有 `..`，在 U 盘上打
     * `..` 就报「没有这个目录」——同一个地址，两个文件系统两种结果，那就不
     * 是地址。根目录上的 `..` 停在根：`/../x` 是 `/x`，不是错误。
     *
     * 逐段重建而不是就地改 `raw`：`..` 要把已经写出去的那一段回退掉，而
     * `raw` 里可能还夹着重复斜杠。`out` 同时也是回退用的栈。 */
    out[0] = b'/';
    let mut n = 1usize;
    let mut i = 0usize;
    while i < rn {
        while i < rn && raw[i] == b'/' {
            i += 1;
        }
        let start = i;
        while i < rn && raw[i] != b'/' {
            i += 1;
        }
        let seg = &raw[start..i];
        if seg.is_empty() || seg == b"." {
            continue;
        }
        if seg == b".." {
            /* 退一段：回到上一层的分隔符，再把它自己也退掉。 */
            while n > 1 && out[n - 1] != b'/' {
                n -= 1;
            }
            if n > 1 {
                n -= 1;
            }
            continue;
        }
        if n > 1 {
            if n == CAP - 1 {
                return None;
            }
            out[n] = b'/';
            n += 1;
        }
        for &b in seg {
            if n == CAP - 1 {
                return None;
            }
            out[n] = b;
            n += 1;
        }
    }
    Some(n)
}
