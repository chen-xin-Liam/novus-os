//! CSS 颜色值解析：把一条 `color:` / `background-color:` 的右值变成 `0xRRGGBB`。
//!
//! 这里收的是「页面里真会写、而以前会整条被丢掉」的写法。浏览器认不出颜色值
//! 时是**静默丢弃整条声明**——不报错、不破图，只是那处该红的地方变成正文色。
//! 每漏一种写法，作者都只能怀疑自己写错了。
//!
//! 支持的写法：
//! - 颜色名 65 个（表在 `html_color`，大小写不敏感）
//! - `#rgb` / `#rgba` / `#rrggbb` / `#rrggbbaa`（`#` 可省略）
//! - `rgb(r,g,b)` / `rgb(r g b)` / `rgba(r,g,b,a)`，通道可用百分数
//! - `hsl(h,s%,l%)` / `hsl(h s% l%)` / `hsla(...)`，h 可带 `deg` 后缀、可为负
//! - `transparent`：不是颜色，而是「不画」，返回 `Some(0)`
//!
//! 不支持（返回 `None`，与以前行为一致）：`hwb()`、`lab()`/`lch()`/`oklab()`/
//! `oklch()`、`color()`、`currentColor`、`var()`。
//!
//! `#rrggbbaa` 与 `rgba()` 的 alpha 通道被丢弃——画布没有合成层，做不了半透明；
//! 但把颜色本身画对，比整条丢掉强得多。
//!
//! 纯字节逻辑、无分配、无浮点，宿主机用例 `scripts/browser-css-color-selftest.rs`
//! 编译的就是这份。

/// 解析一条颜色值；失败返回 `None`（调用方据此保住旧样式）。
pub fn parse(v: &[u8]) -> Option<u32> {
    let v = trim(v);
    if v.is_empty() {
        return None;
    }
    if eq_ci(v, b"transparent") {
        /* 「不画」：`0` 在画布上等于透明，与「无底色」同义。 */
        return Some(0);
    }
    if v[0] == b'#' {
        return hex(&v[1..]);
    }
    if is_hex(v) {
        return hex(v);
    }
    if starts_ci(v, b"rgb") {
        return rgb(v);
    }
    if starts_ci(v, b"hsl") {
        return hsl(v);
    }
    crate::html_color::rgb(v)
}

/// `background:` 简写里找颜色：`#fff url(x.png) no-repeat`、`transparent
/// linear-gradient(...)` 这类值整串不是颜色，但第一个顶层记号往往就是。
/// 只扫描括号外的记号，渐变/图片函数里的颜色不会冒充纯色底。
pub fn parse_shorthand(v: &[u8]) -> Option<u32> {
    let v = trim(v);
    if let Some(c) = parse(v) {
        return Some(c);
    }
    let mut i = 0usize;
    while i < v.len() {
        while i < v.len() && (v[i].is_ascii_whitespace() || v[i] == b',') {
            i += 1;
        }
        let start = i;
        let mut depth = 0i32;
        while i < v.len() {
            let c = v[i];
            if c == b'(' {
                depth += 1;
            } else if c == b')' && depth > 0 {
                depth -= 1;
            } else if depth == 0 && (c.is_ascii_whitespace() || c == b',') {
                break;
            }
            i += 1;
        }
        if i > start {
            if let Some(c) = parse(&v[start..i]) {
                return Some(c);
            }
        }
    }
    None
}

pub fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b.iter())
            .all(|(x, y)| x.to_ascii_lowercase() == y.to_ascii_lowercase())
}

fn starts_ci(s: &[u8], pre: &[u8]) -> bool {
    s.len() >= pre.len() && eq_ci(&s[..pre.len()], pre)
}

fn trim(mut s: &[u8]) -> &[u8] {
    while let Some((&c, rest)) = s.split_first() {
        if !c.is_ascii_whitespace() {
            break;
        }
        s = rest;
    }
    while let Some((&c, rest)) = s.split_last() {
        if !c.is_ascii_whitespace() {
            break;
        }
        s = rest;
    }
    s
}

/// 不带 `#` 的十六进制颜色（`color: ff0000`）。只有长度与字符全对才算，
/// 否则 `beef`、`cafe` 这类词会被当成颜色。
fn is_hex(s: &[u8]) -> bool {
    matches!(s.len(), 3 | 4 | 6 | 8) && s.iter().all(|c| c.is_ascii_hexdigit())
}

fn hex(h: &[u8]) -> Option<u32> {
    if !matches!(h.len(), 3 | 4 | 6 | 8) {
        return None;
    }
    let mut v = 0u32;
    for &c in h {
        v = (v << 4) | (c as char).to_digit(16)?;
    }
    match h.len() {
        /* `#rgb` / `#rgba`：每位重复一次（`f` -> `ff`）。 */
        3 => {
            let (r, g, b) = ((v >> 8) & 0xF, (v >> 4) & 0xF, v & 0xF);
            Some((r * 17) << 16 | (g * 17) << 8 | (b * 17))
        }
        4 => {
            let (r, g, b) = ((v >> 12) & 0xF, (v >> 8) & 0xF, (v >> 4) & 0xF);
            Some((r * 17) << 16 | (g * 17) << 8 | (b * 17))
        }
        /* 8 位：末尾两字节是 alpha，丢弃。 */
        8 => Some((v >> 8) & 0xFFFFFF),
        _ => Some(v & 0xFFFFFF),
    }
}

/// 取 `fn(...)` 括号里的字节。
fn inside(v: &[u8]) -> Option<&[u8]> {
    let l = v.iter().position(|c| *c == b'(')?;
    let r = l + v[l..].iter().position(|c| *c == b')')?;
    Some(&v[l + 1..r])
}

/// 一个通道值：`128`、`50%`，支持小数（截断）。`full` 是这个通道的满量程
/// （R/G/B 是 255，饱和度和亮度是 100），百分数按它换算，结果夹到 `full`。
fn channel(tok: &[u8], full: u32) -> Option<u32> {
    if tok.is_empty() {
        return None;
    }
    let is_pct = tok[tok.len() - 1] == b'%';
    let digits = if is_pct { &tok[..tok.len() - 1] } else { tok };
    /* 小数部分直接截断：alpha 反正要丢，`127.5%` 截成 `127%` 与浏览器的
     * 取整差不到一个色阶。`0.5` 这种整数位为空的写法当 0。 */
    let int_part = match digits.iter().position(|c| *c == b'.') {
        Some(0) => &digits[..0],
        Some(d) => &digits[..d],
        None => digits,
    };
    let val: u32 = if int_part.is_empty() {
        0
    } else {
        core::str::from_utf8(int_part).ok()?.parse().ok()?
    };
    let raw = if is_pct {
        /* `100%` -> `full`，四舍五入。 */
        (val.saturating_mul(full) + 50) / 100
    } else {
        val
    };
    Some(if raw > full { full } else { raw })
}

fn rgb(v: &[u8]) -> Option<u32> {
    let body = inside(v)?;
    let mut parts = [0u32; 3];
    let mut n = 0usize;
    for tok in body.split(|c| *c == b',' || *c == b'/' || c.is_ascii_whitespace()) {
        if tok.is_empty() {
            continue;
        }
        if n == 3 {
            /* 第四个是 alpha，二进制里没有合成，跳过。 */
            break;
        }
        parts[n] = channel(tok, 255)?;
        n += 1;
    }
    if n < 3 {
        return None;
    }
    Some((parts[0] << 16) | (parts[1] << 8) | parts[2])
}

/// `hsl(h,s%,l%)` -> RGB。整数运算（色相 1/1000 度、通道 1/1000），避免浮点
/// 在不同目标上取整不一致。
fn hsl(v: &[u8]) -> Option<u32> {
    let body = inside(v)?;
    let mut vals = [0u32; 3];
    let mut n = 0usize;
    for tok in body.split(|c| *c == b',' || *c == b'/' || c.is_ascii_whitespace()) {
        if tok.is_empty() {
            continue;
        }
        if n == 3 {
            break; /* alpha，丢弃 */
        }
        vals[n] = if n == 0 { hue(tok)? } else { channel(tok, 100)? };
        n += 1;
    }
    if n < 3 {
        return None;
    }
    let (h, s, l) = (vals[0], vals[1], vals[2]);
    let l1000 = l * 10;
    let s1000 = s * 10;
    /* C = (1 - |2L - 1|) * S，全是千分之一单位。 */
    let l2 = l1000 * 2;
    let abs = if l2 > 1000 { l2 - 1000 } else { 1000 - l2 };
    let c = (1000 - abs) * s1000 / 1000;
    /* 扇区内的斜坡 X = C * (1 - |(H/60) mod 2 - 1|)：偶数扇区（0/2/4）
     * 由 0 升到 C，奇数扇区（1/3/5）由 C 落回 0。 */
    let seg = h / 60;
    let rem = h % 60;
    let x = if seg % 2 == 0 {
        c * rem / 60
    } else {
        c * (60 - rem) / 60
    };
    let m = l1000 - c / 2;
    let (r, g, b) = match seg {
        0 => (c, x, 0),
        1 => (x, c, 0),
        2 => (0, c, x),
        3 => (0, x, c),
        4 => (x, 0, c),
        _ => (c, 0, x),
    };
    let to8 = |comp: u32| -> u32 {
        let v = ((comp + m) * 255 + 500) / 1000;
        if v > 255 { 255 } else { v }
    };
    Some((to8(r) << 16) | (to8(g) << 8) | to8(b))
}

/// 色相：度数，允许 `deg` 后缀与负值（CSS 允许环绕）。
fn hue(tok: &[u8]) -> Option<u32> {
    let mut t = tok;
    if t.len() > 3 && eq_ci(&t[t.len() - 3..], b"deg") {
        t = &t[..t.len() - 3];
    }
    let neg = t.first() == Some(&b'-');
    if neg {
        t = &t[1..];
    }
    let int_part = match t.iter().position(|c| *c == b'.') {
        Some(0) => &t[..0],
        Some(d) => &t[..d],
        None => t,
    };
    let val: u32 = if int_part.is_empty() {
        if t.is_empty() {
            return None;
        }
        0
    } else {
        core::str::from_utf8(int_part).ok()?.parse().ok()?
    };
    Some(if neg { (360 - val % 360) % 360 } else { val % 360 })
}

/// `0xRRGGBB` 这个颜色算不算「浅色」。
///
/// 只为一件事服务：作者用 `body { background: … }` 定了页面画布之后，没有
/// 写 `color` 的正文该用深字还是浅字。真浏览器的默认前景是黑色，所以白色
/// 画布上永远有字可读；这个渲染器的默认前景跟着界面主题走（深色主题下是浅
/// 灰），浅色画布上就成了一片看不见的浅灰字。阈值取感知亮度
/// `0.299R + 0.587G + 0.114B` 的 140/255——纯白 255、纯黑 0、正红 76、
/// 正绿 150、正蓝 29，把「深色画布」与「浅色画布」分开足够。
pub fn is_light(rgb: u32) -> bool {
    let r = (rgb >> 16) & 0xff;
    let g = (rgb >> 8) & 0xff;
    let b = rgb & 0xff;
    (r * 299 + g * 587 + b * 114) / 1000 > 140
}
