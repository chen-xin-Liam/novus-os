//! CSS 自定义属性（`--brand: #2563eb; color: var(--brand)`）。
//!
//! 现代站点和 Tailwind / Bootstrap 5 大量用变量组织配色，浏览器以前把
//! `--x: ...` 当未知声明丢掉、又把 `var(--x)` 整条颜色声明解析失败，于是
//! 整页退回默认的黑字/透明底。这里实现一个有界的变量表与递归展开，纯字节、
//! 无分配，`scripts/browser-css-var-selftest.rs` 直接驱动同一份代码。

const VAR_MAX: usize = 64;
const NAME_MAX: usize = 40;
const VAL_MAX: usize = 96;
const MAX_DEPTH: usize = 8;

#[derive(Clone, Copy)]
pub struct CssVars {
    names: [[u8; NAME_MAX]; VAR_MAX],
    name_lens: [u8; VAR_MAX],
    vals: [[u8; VAL_MAX]; VAR_MAX],
    val_lens: [u8; VAR_MAX],
    count: usize,
}

impl CssVars {
    pub const fn new() -> Self {
        CssVars {
            names: [[0; NAME_MAX]; VAR_MAX],
            name_lens: [0; VAR_MAX],
            vals: [[0; VAL_MAX]; VAR_MAX],
            val_lens: [0; VAR_MAX],
            count: 0,
        }
    }

    pub fn clear(&mut self) {
        self.count = 0;
    }

    pub fn set(&mut self, name: &[u8], val: &[u8]) {
        let name = trim(name);
        let val = trim(val);
        if !name.starts_with(b"--") || name.len() <= 2 || name.len() > NAME_MAX {
            return;
        }
        if val.len() > VAL_MAX {
            return;
        }
        for i in 0..self.count {
            if self.name_lens[i] as usize == name.len()
                && &self.names[i][..name.len()] == name
            {
                self.vals[i][..val.len()].copy_from_slice(val);
                self.val_lens[i] = val.len() as u8;
                return;
            }
        }
        if self.count >= VAR_MAX {
            return;
        }
        let i = self.count;
        self.names[i][..name.len()].copy_from_slice(name);
        self.name_lens[i] = name.len() as u8;
        self.vals[i][..val.len()].copy_from_slice(val);
        self.val_lens[i] = val.len() as u8;
        self.count += 1;
    }

    pub fn get(&self, name: &[u8]) -> Option<&[u8]> {
        let name = trim(name);
        for i in 0..self.count {
            if self.name_lens[i] as usize == name.len()
                && &self.names[i][..name.len()] == name
            {
                return Some(&self.vals[i][..self.val_lens[i] as usize]);
            }
        }
        None
    }

    /// 把 `var(--x)` / `var(--x, fallback)` 展开到 `out`。无法解析（变量
    /// 不存在且没有 fallback、循环引用、结果超过 `out`）返回 false。
    pub fn expand(&self, val: &[u8], out: &mut [u8]) -> Option<usize> {
        let mut n = 0usize;
        if !self.expand_depth(val, out, &mut n, 0) {
            return None;
        }
        Some(n)
    }

    fn expand_depth(&self, val: &[u8], out: &mut [u8], n: &mut usize, depth: usize) -> bool {
        if depth > MAX_DEPTH {
            return false;
        }
        let mut i = 0usize;
        while i < val.len() {
            if let Some(used) = var_at(val, i) {
                let start = i + used;
                let mut j = start;
                let mut d = 1i32;
                let mut quote = 0u8;
                while j < val.len() && d > 0 {
                    let c = val[j];
                    if quote != 0 {
                        if c == b'\\' && j + 1 < val.len() {
                            j += 2;
                            continue;
                        }
                        if c == quote {
                            quote = 0;
                        }
                    } else if c == b'"' || c == b'\'' {
                        quote = c;
                    } else if c == b'(' {
                        d += 1;
                    } else if c == b')' {
                        d -= 1;
                        if d == 0 {
                            break;
                        }
                    }
                    j += 1;
                }
                if d != 0 || j >= val.len() {
                    return false;
                }
                let content = &val[start..j];
                let comma = top_comma(content);
                let name = trim(match comma {
                    Some(c) => &content[..c],
                    None => content,
                });
                let fallback = comma.map(|c| trim(&content[c + 1..]));
                if !name.starts_with(b"--") || name.len() <= 2 {
                    return false;
                }
                if let Some(v) = self.get(name) {
                    if !self.expand_depth(v, out, n, depth + 1) {
                        return false;
                    }
                } else if let Some(fb) = fallback {
                    if !self.expand_depth(fb, out, n, depth + 1) {
                        return false;
                    }
                } else {
                    return false;
                }
                i = j + 1;
                continue;
            }
            if *n >= out.len() {
                return false;
            }
            out[*n] = val[i];
            *n += 1;
            i += 1;
        }
        true
    }
}

pub fn has_var(val: &[u8]) -> bool {
    (0..val.len()).any(|i| var_at(val, i).is_some())
}

/* `i` 处是不是一个独立的 `var(`；前面的字符不能是标识符字符，避免把
 * `myvar(` 当成变量函数。大小写不敏感。 */
fn var_at(val: &[u8], i: usize) -> Option<usize> {
    if i + 4 > val.len() || !eq_ci(&val[i..i + 4], b"var(") {
        return None;
    }
    if i > 0 {
        let p = val[i - 1];
        if p.is_ascii_alphanumeric() || p == b'-' || p == b'_' {
            return None;
        }
    }
    Some(4)
}

fn top_comma(s: &[u8]) -> Option<usize> {
    let mut depth = 0i32;
    let mut quote = 0u8;
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if quote != 0 {
            if c == b'\\' && i + 1 < s.len() {
                i += 2;
                continue;
            }
            if c == quote {
                quote = 0;
            }
        } else if c == b'"' || c == b'\'' {
            quote = c;
        } else if c == b'(' {
            depth += 1;
        } else if c == b')' {
            if depth > 0 {
                depth -= 1;
            }
        } else if c == b',' && depth == 0 {
            return Some(i);
        }
        i += 1;
    }
    None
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
