//! 单个标签内部的属性读取，以及「不画出来的元素」怎么占位。
//!
//! 两件事以前分散在浏览器的字节循环里，都出过真实的错：
//!
//! * 窗口标题直接抄 `<title>` 里的字节，`<title>C&amp;J 商店</title>` 于是
//!   在标题栏写成 "C&amp;J 商店"——字符引用成了可见文本。正文早就解码引用，
//!   标题却不解，同一个页面里两处对同一串字节给出两种结果。
//! * `<img>` 和 `<input>` 被整段丢掉，什么都不留：图片站是一页空白，登录页
//!   只剩 "用户名 密码 登录" 几个字，看不出哪里可以输入。丢掉标签是对的，
//!   丢掉「这里原本有个东西」是错的——所以现在换成一行方括号占位，不猜内容，
//!   只是不再假装页面上什么都没有。
//!
//! 纯字节逻辑，不碰窗口和分配器：宿主机用例 scripts/browser-tag-selftest.rs
//! 直接编译这份文件，和浏览器里跑的是同一段代码。

use crate::html_entity;

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c + 32
    } else {
        c
    }
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| lower(*x) == lower(*y))
}

fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len() && eq_ci(&hay[..needle.len()], needle)
}

fn is_space(c: u8) -> bool {
    c == b' ' || c == b'\t' || c == b'\r' || c == b'\n'
}

/* HTML 4 的属性名是 ASCII，且不区分大小写；把 name 的宽度圈在 16 字节内，
 * 一个超长的「名字」不可能是我们要找的那个属性，直接不认。 */
fn is_attr_name(s: &[u8]) -> bool {
    !s.is_empty() && s.len() <= 16 && s.iter().all(|c| c.is_ascii_alphanumeric() || *c == b'-' || *c == b'_')
}

/* `&…;` 在属性值里的那一小段。名字超过 10 字节的引用不存在（见
 * html_entity::decode 的上限），所以扫描窗口只开 12 字节。 */
fn entity_at(src: &[u8]) -> Option<(char, usize)> {
    if src.first() != Some(&b'&') {
        return None;
    }
    let semi = src.iter().take(12).position(|c| *c == b';')?;
    if semi < 2 {
        return None;
    }
    html_entity::decode(&src[1..semi]).map(|c| (c, semi + 1))
}

fn push_byte(out: &mut [u8], n: &mut usize, b: u8) -> bool {
    if *n + 1 > out.len() {
        return false;
    }
    out[*n] = b;
    *n += 1;
    true
}

fn push_char(out: &mut [u8], n: &mut usize, c: char) -> bool {
    let mut enc = [0u8; 4];
    let bytes = c.encode_utf8(&mut enc).as_bytes();
    if *n + bytes.len() > out.len() {
        return false;
    }
    out[*n..*n + bytes.len()].copy_from_slice(bytes);
    *n += bytes.len();
    true
}

/// 属性值原样（已解码字符引用、去掉换行与制表符、裁掉两端空白）。
///
/// `tag` 是标签名之后的字节，到 `>` 之前；`out` 不够长时返回 `None`——
/// 截断的属性值是一个页面上并不存在的地址或文案，不如当作没有。
pub fn attr(tag: &[u8], name: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;

    while i < tag.len() {
        while i < tag.len() && (is_space(tag[i]) || tag[i] == b'/') {
            i += 1;
        }
        if i >= tag.len() {
            break;
        }
        let ns = i;
        while i < tag.len() && !is_space(tag[i]) && tag[i] != b'=' && tag[i] != b'/' && tag[i] != b'>' {
            i += 1;
        }
        let hit = is_attr_name(&tag[ns..i]) && eq_ci(&tag[ns..i], name);
        while i < tag.len() && is_space(tag[i]) {
            i += 1;
        }
        let mut value: &[u8] = &[];
        if i < tag.len() && tag[i] == b'=' {
            i += 1;
            while i < tag.len() && is_space(tag[i]) {
                i += 1;
            }
            if i < tag.len() && (tag[i] == b'"' || tag[i] == b'\'') {
                let q = tag[i];
                i += 1;
                let vs = i;
                while i < tag.len() && tag[i] != q {
                    i += 1;
                }
                value = &tag[vs..i];
                if i < tag.len() {
                    i += 1; /* 关引号；没有也继续，页面写坏了不该丢整个标签 */
                }
            } else {
                let vs = i;
                while i < tag.len() && !is_space(tag[i]) && tag[i] != b'>' {
                    i += 1;
                }
                value = &tag[vs..i];
            }
        }
        if hit {
            return decode_value(value, out);
        }
    }
    None
}

/// 属性值里的 `&amp;`、`&#39;`：**必须**解码。`<a href="?a=1&amp;b=2">` 的
/// 地址不解码会向服务器要 "amp;b=2"，`alt="C&amp;J"` 不解码会把引用当文案。
fn decode_value(value: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut n = 0usize;
    let mut i = 0usize;

    while i < value.len() {
        let b = value[i];
        if b == b'&' {
            if let Some((c, used)) = entity_at(&value[i..]) {
                if !push_char(out, &mut n, c) {
                    return None;
                }
                i += used;
                continue;
            }
        }
        if b == b'\t' || b == b'\r' || b == b'\n' {
            i += 1;
            continue;
        }
        if !push_byte(out, &mut n, b) {
            return None;
        }
        i += 1;
    }
    while n > 0 && out[n - 1] == b' ' {
        n -= 1;
    }
    Some(n)
}

/// `<title>` 的内容：标签里的子标签丢掉，连续空白压成一个空格，字符引用
/// 解码，最后退到字符边界（中文标题三个字节一个字，32 字节的缓冲通常切在
/// 序列中间）。
pub fn title(html: &[u8], out: &mut [u8]) -> usize {
    /* `<titlex>` 不是 title：名字后面要么是空白、要么直接是 '>'。遇到这种
     * 前缀要接着往后找，而不是当作「这页没有标题」——页面里先出现一个
     * 名字长得像 title 的别的标签是合法的。 */
    let mut from = 0usize;
    let mut at;
    loop {
        let Some(rel) = find_ci(&html[from..], b"<title") else { return 0 };
        at = from + rel;
        from = at + 6;
        if from >= html.len() || is_space(html[from]) || html[from] == b'>' {
            break;
        }
    }
    let mut i = at + 6;
    while i < html.len() && html[i] != b'>' {
        i += 1;
    }
    if i >= html.len() {
        return 0;
    }
    i += 1;
    let end = find_ci(&html[i..], b"</title").map(|e| i + e).unwrap_or(html.len());
    let src = &html[i..end];
    let mut n = 0usize;
    let mut in_tag = false;
    let mut j = 0usize;

    while j < src.len() {
        let b = src[j];
        if b == b'<' {
            in_tag = true;
            j += 1;
            continue;
        }
        if b == b'>' {
            in_tag = false;
            j += 1;
            continue;
        }
        if in_tag {
            j += 1;
            continue;
        }
        if b == b'&' {
            if let Some((c, used)) = entity_at(&src[j..]) {
                if !push_char(out, &mut n, c) {
                    break;
                }
                j += used;
                continue;
            }
        }
        let c = if b == b'\n' || b == b'\r' || b == b'\t' { b' ' } else { b };
        if c == b' ' && (n == 0 || out[n - 1] == b' ') {
            j += 1;
            continue;
        }
        if n + 1 >= out.len() {
            break;
        }
        out[n] = c;
        n += 1;
        j += 1;
    }
    while n > 0 && out[n - 1] == b' ' {
        n -= 1;
    }
    for k in (1..=n).rev() {
        if core::str::from_utf8(&out[..k]).is_ok() {
            return k;
        }
    }
    0
}

fn find_ci(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || hay.len() < needle.len() {
        return None;
    }
    for i in 0..=hay.len() - needle.len() {
        if starts_ci(&hay[i..], needle) {
            return Some(i);
        }
    }
    None
}

/* 文案是 UTF-8：Rust 的 b"…" 只收 ASCII，中文标签得走 str::as_bytes。 */
const IMG: &[u8] = "[图片]".as_bytes();
const IMG_ALT: &[u8] = "[图片: ".as_bytes();
const BTN: &[u8] = "[按钮]".as_bytes();
const BTN_VAL: &[u8] = "[按钮: ".as_bytes();
const OPT: &[u8] = "[选项]".as_bytes();
const FIELD: &[u8] = "[输入框]".as_bytes();
const CLOSE: &[u8] = "]".as_bytes();

fn copy_lit(out: &mut [u8], n: &mut usize, s: &[u8]) -> bool {
    if *n + s.len() > out.len() {
        return false;
    }
    out[*n..*n + s.len()].copy_from_slice(s);
    *n += s.len();
    true
}

/* 占位文案最长的一点：`[按钮: ` + 40 字节的 value + `]`。 */
const LABEL_CAP: usize = 56;

/// 一个不渲染的元素该在正文里留下什么，0 表示什么都不留。
///
/// * `<img>`：`[图片]`，有 alt 时写成 `[图片: alt]`。alt 是作者给这张图写的
///   替代文字，正是这个位置该显示的东西。
/// * `<input>`：按 type 分开。`hidden` 是表单机器用的字段，页面上本来就没有
///   它，不能留占位；提交按钮用 value 的文案（"登录" "搜索"）；勾选框和
///   单选框一个 `[选项]`；其余（默认的 text，以及 password/search/email…）
///   一个 `[输入框]`。
/// * 别的标签：0。
pub fn placeholder(name: &[u8], attrs: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0usize;

    if eq_ci(name, b"img") {
        let mut alt = [0u8; 48];
        let an = attr(attrs, b"alt", &mut alt).unwrap_or(0);
        if an > 0 {
            if !copy_lit(out, &mut n, IMG_ALT) || !copy_lit(out, &mut n, &alt[..trim_utf8(&alt[..an])])
                || !copy_lit(out, &mut n, CLOSE)
            {
                return 0;
            }
        } else if !copy_lit(out, &mut n, IMG) {
            return 0;
        }
        return n;
    }

    if !eq_ci(name, b"input") {
        return 0;
    }

    let mut kind = [0u8; 16];
    let kn = attr(attrs, b"type", &mut kind).unwrap_or(0);
    let kind = &kind[..kn];

    if eq_ci(kind, b"hidden") {
        return 0;
    }
    if eq_ci(kind, b"submit") || eq_ci(kind, b"button") || eq_ci(kind, b"reset") {
        let mut value = [0u8; 40];
        let vn = attr(attrs, b"value", &mut value).unwrap_or(0);
        if vn > 0 {
            if !copy_lit(out, &mut n, BTN_VAL) || !copy_lit(out, &mut n, &value[..trim_utf8(&value[..vn])])
                || !copy_lit(out, &mut n, CLOSE)
            {
                return 0;
            }
        } else if !copy_lit(out, &mut n, BTN) {
            return 0;
        }
        return n;
    }
    if eq_ci(kind, b"checkbox") || eq_ci(kind, b"radio") {
        return if copy_lit(out, &mut n, OPT) { n } else { 0 };
    }
    if copy_lit(out, &mut n, FIELD) {
        n
    } else {
        0
    }
}

/* 文案的截断必须落在字符边界上：alt 里常有中文，按字节切会写出半个字。 */
fn trim_utf8(s: &[u8]) -> usize {
    for k in (0..=s.len().min(LABEL_CAP)).rev() {
        if core::str::from_utf8(&s[..k]).is_ok() {
            return k;
        }
    }
    0
}

/// 一个开始标签声明的页内锚点名字，0 表示没有。
///
/// 任意元素的 `id` 都是锚点（HTML 5 允许 `<h2 id="part2">` 直接当目标），
/// `<a name>` 是 HTML 4 那套旧写法，两者都要认。空白不是合法名字的一部分：
/// 属性里夹了空白说明页面写坏了，宁可当作没有锚点，也不要拿一个页面上
/// 永远不会出现的字符串去比——那样链接看起来是死的。名字超长同样返回 0。
pub fn anchor_name(tag: &[u8], attrs: &[u8], out: &mut [u8]) -> usize {
    if out.is_empty() {
        return 0;
    }
    let mut n = attr(attrs, b"id", out).unwrap_or(0);

    if n == 0 && eq_ci(tag, b"a") {
        n = attr(attrs, b"name", out).unwrap_or(0);
    }
    if n == 0 || out[..n].iter().any(|c| is_space(*c) || *c < 0x20) {
        return 0;
    }
    n
}

/// 页面在 `<base href>` 里声明的相对链接根，0 表示没有。
///
/// 站点把同一份模板发在不同深度的目录下（`/b/` 与 `/deep/sub/`），模板里的
/// `<a href="a.html">` 只有配合 `<base href="/deep/sub/">` 才指向正确的文件；
/// 不看 base 的浏览器会把它解析到页面自己那一级，链接整批落空。
///
/// 只认第一个带 `href` 的 `<base>`：规范里后面的 base 一律忽略，而
/// `<base target="_blank">` 这种没有 href 的声明不能让后面的真声明失效。
/// 注释与 `<script>`/`<style>` 里的文字不是标签，扫过去不算——否则一段
/// 讲解 base 的示例代码就能改掉整页的链接根。
pub fn base_href(html: &[u8], out: &mut [u8]) -> usize {
    if out.is_empty() {
        return 0;
    }
    let mut i = 0usize;

    while i < html.len() {
        let Some(k) = html[i..].iter().position(|c| *c == b'<') else {
            return 0;
        };
        let mut p = i + k + 1;

        if html[p..].starts_with(b"!--") {
            /* 注释直到 `-->`；没有收尾的注释吃掉后面全部字节。 */
            let mut j = p + 3;
            while j + 2 < html.len() && !(html[j] == b'-' && html[j + 1] == b'-' && html[j + 2] == b'>') {
                j += 1;
            }
            i = if j + 2 < html.len() { j + 3 } else { html.len() };
            continue;
        }
        let closing = html.get(p) == Some(&b'/');
        if closing {
            p += 1;
        }
        let ns = p;
        while p < html.len() && (html[p].is_ascii_alphanumeric() || html[p] == b'-') {
            p += 1;
        }
        let name = &html[ns..p];
        let mut end = p;
        while end < html.len() && html[end] != b'>' {
            end += 1;
        }
        if !closing && eq_ci(name, b"base") {
            if let Some(n) = attr(&html[p..end], b"href", out) {
                return n;
            }
        }
        if !closing && (eq_ci(name, b"script") || eq_ci(name, b"style")) {
            let close: &[u8] = if eq_ci(name, b"script") { b"</script" } else { b"</style" };
            let body_from = (end + 1).min(html.len());
            i = match find_ci(&html[body_from..], close) {
                Some(off) => body_from + off,
                None => html.len(),
            };
        } else {
            i = (end + 1).min(html.len());
        }
    }
    0
}
