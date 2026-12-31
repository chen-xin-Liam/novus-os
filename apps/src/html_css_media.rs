//! CSS `@media` 查询求值：现代网站的样式表几乎每个文件都有 `@media`。
//!
//! 浏览器以前把 `@media (...) { .a { color: red } }` 当成一条普通规则来读，
//! 于是内层规则整条丢失、花括号还把后面的规则一起吞掉。模块把「这条媒体
//! 查询在 Novus 的桌面视口下是否生效」做成纯字节函数，`parse_css()` 只在
//! 生效时解析内层规则，宿主用例 `scripts/browser-css-media-selftest.rs`
//! 直接驱动同一份代码。
//!
//! 视口按 1280×800 CSS 像素计（窗口是 940 逻辑像素，但选桌面样式更接近
//! 真浏览器：Tailwind 的 `lg`/`xl` 断点都能命中，而 `print`、手机专用的
//! `max-width: 768px` 不会把桌面内容顶掉）。

pub const VIEWPORT_W: i32 = 1280;
pub const VIEWPORT_H: i32 = 800;

pub fn matches(q: &[u8], w: i32, h: i32) -> bool {
    let q = trim(q);
    if q.is_empty() {
        return true;
    }
    for part in SplitTop::new(q, b',') {
        if query_matches(trim(part), w, h) {
            return true;
        }
    }
    false
}

fn query_matches(q: &[u8], w: i32, h: i32) -> bool {
    let mut s = trim(q);
    let mut neg = false;
    if let Some(rest) = strip_word(s, b"not") {
        neg = true;
        s = trim(rest);
    } else if let Some(rest) = strip_word(s, b"only") {
        s = trim(rest);
    }
    if s.is_empty() {
        return false;
    }
    let v = eval_or(s, w, h);
    if neg { !v } else { v }
}

fn eval_or(s: &[u8], w: i32, h: i32) -> bool {
    if let Some(i) = find_kw(s, b"or") {
        return eval_or(&s[..i], w, h) || eval_or(&s[i + 2..], w, h);
    }
    eval_and(s, w, h)
}

fn eval_and(s: &[u8], w: i32, h: i32) -> bool {
    if let Some(i) = find_kw(s, b"and") {
        return eval_and(&s[..i], w, h) && eval_and(&s[i + 3..], w, h);
    }
    let t = trim(s);
    if t.is_empty() {
        return false;
    }
    if t[0] == b'(' {
        let Some(inner) = paren_body(t) else { return false };
        return eval_feature(inner, w, h);
    }
    if eq_ci(t, b"all") || eq_ci(t, b"screen") {
        return true;
    }
    /* `print`/`speech` 以及不认识的媒体类型：不应用。 */
    false
}

fn eval_feature(t: &[u8], w: i32, h: i32) -> bool {
    let mut t = trim(t);
    while t.len() >= 2 && t[0] == b'(' && t[t.len() - 1] == b')' {
        let Some(inner) = paren_body(t) else { break };
        let inner = trim(inner);
        if inner.len() == t.len() {
            break;
        }
        t = inner;
    }
    if t.is_empty() {
        return false;
    }
    if let Some(colon) = t.iter().position(|c| *c == b':') {
        let name = trim(&t[..colon]);
        let val = trim(&t[colon + 1..]);
        return colon_feature(name, val, w, h);
    }
    if !t.iter().any(|c| matches!(c, b'<' | b'>' | b'=')) {
        /* 布尔特性：`(color)`、`(hover)`、`(monochrome)`。 */
        return colon_feature(t, b"", w, h);
    }
    /* Level 4 范围语法：`width >= 768px`、`768px <= width <= 1024px`。 */
    range_feature(t, w, h)
}

fn colon_feature(name: &[u8], val: &[u8], w: i32, h: i32) -> bool {
    if eq_ci(name, b"min-width") || eq_ci(name, b"width") {
        return parse_len(val).is_some_and(|v| w >= v);
    }
    if eq_ci(name, b"max-width") {
        return parse_len(val).is_some_and(|v| w <= v);
    }
    if eq_ci(name, b"min-height") || eq_ci(name, b"height") {
        return parse_len(val).is_some_and(|v| h >= v);
    }
    if eq_ci(name, b"max-height") {
        return parse_len(val).is_some_and(|v| h <= v);
    }
    if eq_ci(name, b"orientation") {
        if eq_ci(val, b"landscape") {
            return w >= h;
        }
        if eq_ci(val, b"portrait") {
            return w < h;
        }
        return false;
    }
    /* 页面按浅色方案呈现：`prefers-color-scheme: dark` 的覆盖块不应用，
     * 站点缺省的浅色样式因此保留，深色画布不会把黑字吞掉。 */
    if eq_ci(name, b"prefers-color-scheme") {
        return eq_ci(val, b"light");
    }
    if eq_ci(name, b"prefers-reduced-motion") {
        return eq_ci(val, b"no-preference");
    }
    if eq_ci(name, b"prefers-contrast") {
        return eq_ci(val, b"no-preference");
    }
    if eq_ci(name, b"forced-colors") {
        return eq_ci(val, b"none");
    }
    if eq_ci(name, b"hover") || eq_ci(name, b"any-hover") {
        return val.is_empty() || eq_ci(val, b"hover");
    }
    if eq_ci(name, b"pointer") || eq_ci(name, b"any-pointer") {
        return eq_ci(val, b"fine");
    }
    if eq_ci(name, b"update") {
        return eq_ci(val, b"fast");
    }
    if eq_ci(name, b"color") || eq_ci(name, b"min-color") {
        if val.is_empty() {
            return true;
        }
        return parse_int(val).is_some_and(|v| v >= 1);
    }
    if eq_ci(name, b"monochrome") || eq_ci(name, b"min-monochrome") {
        if val.is_empty() {
            return false;
        }
        return parse_int(val).is_some_and(|v| v == 0);
    }
    if eq_ci(name, b"scripting") {
        return eq_ci(val, b"enabled");
    }
    /* 不认识的媒体特性（分辨率、display-mode、动态视口等）保守判假，
     * 不让只在特殊设备上成立的规则污染桌面排版。 */
    false
}

fn range_feature(t: &[u8], w: i32, h: i32) -> bool {
    let mut parts: [&[u8]; 3] = [&[]; 3];
    let mut ops: [u8; 2] = [0; 2];
    let mut np = 0usize;
    let mut no = 0usize;
    let mut start = 0usize;
    let mut i = 0usize;
    while i < t.len() {
        let (op, len) = if i + 1 < t.len() && t[i] == b'<' && t[i + 1] == b'=' {
            (b'L', 2usize)
        } else if i + 1 < t.len() && t[i] == b'>' && t[i + 1] == b'=' {
            (b'G', 2usize)
        } else if t[i] == b'<' {
            (b'<', 1usize)
        } else if t[i] == b'>' {
            (b'>', 1usize)
        } else if t[i] == b'=' {
            (b'=', 1usize)
        } else {
            i += 1;
            continue;
        };
        if np >= parts.len() || no >= ops.len() {
            return false;
        }
        parts[np] = trim(&t[start..i]);
        np += 1;
        ops[no] = op;
        no += 1;
        i += len;
        start = i;
    }
    if np == 0 || np >= parts.len() {
        return false;
    }
    parts[np] = trim(&t[start..]);
    np += 1;
    if no + 1 != np || np > 3 {
        return false;
    }
    for k in 0..no {
        let a = parts[k];
        let b = parts[k + 1];
        let ad = dim_of(a);
        let bd = dim_of(b);
        if ad.is_none() && bd.is_none() {
            return false;
        }
        let dim = ad.or(bd).unwrap_or(b'w');
        let cur = if dim == b'w' { w } else { h };
        let av = if ad.is_some() { cur } else { match parse_len(a) { Some(v) => v, None => return false } };
        let bv = if bd.is_some() { cur } else { match parse_len(b) { Some(v) => v, None => return false } };
        if !cmp(av, ops[k], bv) {
            return false;
        }
    }
    true
}

fn cmp(a: i32, op: u8, b: i32) -> bool {
    match op {
        b'<' => a < b,
        b'L' => a <= b,
        b'>' => a > b,
        b'G' => a >= b,
        b'=' => a == b,
        _ => false,
    }
}

fn dim_of(t: &[u8]) -> Option<u8> {
    let t = trim(t);
    if eq_ci(t, b"width") { Some(b'w') }
    else if eq_ci(t, b"height") { Some(b'h') }
    else { None }
}

/* 长度换算成 CSS px，保留两位小数用整数表示（`0.5em` 不丢精度）。 */
fn parse_len(v: &[u8]) -> Option<i32> {
    let v = trim(v);
    if v.is_empty() {
        return None;
    }
    let mut i = 0usize;
    while i < v.len() && (v[i].is_ascii_digit() || v[i] == b'.') {
        i += 1;
    }
    if i == 0 {
        return None;
    }
    let num = &v[..i];
    let dot = num.iter().position(|c| *c == b'.');
    let int_part = match dot {
        Some(d) => &num[..d],
        None => num,
    };
    let frac_part = match dot {
        Some(d) => &num[d + 1..],
        None => &[][..],
    };
    if int_part.is_empty() && frac_part.is_empty() {
        return None;
    }
    let mut whole: i32 = 0;
    for c in int_part {
        whole = whole.checked_mul(10)?.checked_add((c - b'0') as i32)?;
    }
    let mut frac = 0i32;
    let mut n = 0usize;
    for c in frac_part.iter().take(2) {
        frac = frac * 10 + (c - b'0') as i32;
        n += 1;
    }
    while n < 2 {
        frac *= 10;
        n += 1;
    }
    let hundredths = whole.checked_mul(100)?.checked_add(frac)?;
    let unit = &v[i..];
    if unit.is_empty() || eq_ci(unit, b"px") {
        Some((hundredths + 50) / 100)
    } else if eq_ci(unit, b"em") || eq_ci(unit, b"rem") {
        Some((hundredths * 16 + 50) / 100)
    } else if eq_ci(unit, b"pt") {
        Some((hundredths * 4 + 100) / 300)
    } else {
        None
    }
}

fn parse_int(v: &[u8]) -> Option<i32> {
    if v.is_empty() || !v.iter().all(|c| c.is_ascii_digit()) {
        return None;
    }
    core::str::from_utf8(v).ok()?.parse().ok()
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

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter().zip(b.iter()).all(|(x, y)| x.to_ascii_lowercase() == y.to_ascii_lowercase())
}

fn strip_word<'a>(s: &'a [u8], kw: &[u8]) -> Option<&'a [u8]> {
    if s.len() < kw.len() || !eq_ci(&s[..kw.len()], kw) {
        return None;
    }
    if s.len() == kw.len() {
        return Some(&s[kw.len()..]);
    }
    let c = s[kw.len()];
    if c.is_ascii_whitespace() || c == b'(' {
        Some(&s[kw.len()..])
    } else {
        None
    }
}

/* 顶层（括号外）查找独立关键字 and/or。 */
fn find_kw(s: &[u8], kw: &[u8]) -> Option<usize> {
    let mut i = 0usize;
    let mut depth = 0i32;
    while i + kw.len() <= s.len() {
        let c = s[i];
        if c == b'(' {
            depth += 1;
            i += 1;
            continue;
        }
        if c == b')' {
            if depth > 0 {
                depth -= 1;
            }
            i += 1;
            continue;
        }
        if depth == 0 && eq_ci(&s[i..i + kw.len()], kw) {
            let before = i == 0 || s[i - 1].is_ascii_whitespace() || s[i - 1] == b')';
            let after_i = i + kw.len();
            let after = after_i == s.len()
                || s[after_i].is_ascii_whitespace()
                || s[after_i] == b'(';
            if before && after {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

fn paren_body(s: &[u8]) -> Option<&[u8]> {
    let s = trim(s);
    if s.len() < 2 || s[0] != b'(' {
        return None;
    }
    let mut depth = 0i32;
    let mut i = 0usize;
    while i < s.len() {
        match s[i] {
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return if i + 1 == s.len() || trim(&s[i + 1..]).is_empty() {
                        Some(&s[1..i])
                    } else {
                        None
                    };
                }
            }
            _ => {}
        }
        i += 1;
    }
    None
}

struct SplitTop<'a> {
    s: &'a [u8],
    sep: u8,
    i: usize,
}

impl<'a> SplitTop<'a> {
    fn new(s: &'a [u8], sep: u8) -> Self {
        SplitTop { s, sep, i: 0 }
    }
}

impl<'a> Iterator for SplitTop<'a> {
    type Item = &'a [u8];
    fn next(&mut self) -> Option<Self::Item> {
        if self.i > self.s.len() {
            return None;
        }
        let start = self.i;
        let mut depth = 0i32;
        while self.i < self.s.len() {
            let c = self.s[self.i];
            if c == b'(' {
                depth += 1;
            } else if c == b')' && depth > 0 {
                depth -= 1;
            } else if c == self.sep && depth == 0 {
                let end = self.i;
                self.i += 1;
                return Some(&self.s[start..end]);
            }
            self.i += 1;
        }
        if start == self.s.len() {
            self.i = self.s.len() + 1;
            return None;
        }
        self.i = self.s.len() + 1;
        Some(&self.s[start..])
    }
}
