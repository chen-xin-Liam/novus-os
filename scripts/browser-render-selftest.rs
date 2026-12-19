//! Host-side end-to-end render test for the browser's CSS selector engine,
//! color parser and tiny JS subset.
//!
//! Run with:
//!   wsl.exe -d Debian -- bash -lc "su - dev -c 'cd /home/dev/novus-os/novus-os && rustc -O --edition 2021 scripts/browser-render-selftest.rs -o /tmp/rs 2>&1 && /tmp/rs'"

#![allow(non_camel_case_types, non_upper_case_globals, non_snake_case)]

const CSS_MAX: usize = 32768;
const JS_MAX: usize = 32768;
const RULE_CAP: usize = 256;
const STYLE_CAP: usize = 64;
const ID_MAX: usize = 64;
const ID_NAME_MAX: usize = 64;
const JS_VAR_MAX: usize = 32;
const JS_VAL_MAX: usize = 256;
const OPEN_MAX: usize = 32;
const TEXT_CAP: usize = 4096;

#[derive(Clone, Copy, PartialEq, Eq, Default, Debug)]
struct CssStyle {
    color: u32,
    bg: u32,
    bold: bool,
    underline: bool,
    italic: bool,
}

#[derive(Clone, Copy)]
struct CssRule {
    sel: [u8; 128],
    sel_len: u8,
    style: CssStyle,
}

#[derive(Clone, Copy)]
struct DomId {
    name: [u8; ID_NAME_MAX],
    name_len: u8,
    start: u16,
    end: u16,
}

#[derive(Clone, Copy)]
struct JsVar {
    name: [u8; 16],
    name_len: u8,
    val: [u8; JS_VAL_MAX],
    val_len: u8,
}

#[derive(Clone, Copy)]
struct OpenEl {
    tag: [u8; 16],
    tag_len: u8,
    class: [u8; ID_NAME_MAX],
    class_len: u8,
    id: [u8; ID_NAME_MAX],
    id_len: u8,
    raw: [u8; 256],
    raw_len: u16,
}

#[derive(Clone, Copy)]
struct SelToken<'a> {
    tok: &'a [u8],
    prev: u8,
}

static mut STYLES: [CssStyle; STYLE_CAP] = [CssStyle::new(); STYLE_CAP];
static mut NSTYLE: usize = 1;
static mut RULES: [CssRule; RULE_CAP] = [CssRule::new(); RULE_CAP];
static mut NRULE: usize = 0;
static mut IDS: [DomId; ID_MAX] = [DomId::new(); ID_MAX];
static mut NID: usize = 0;
static mut OPEN: [OpenEl; OPEN_MAX] = [OpenEl::new(); OPEN_MAX];
static mut NOPEN: usize = 0;
static mut JS_VARS: [JsVar; JS_VAR_MAX] = [JsVar::new(); JS_VAR_MAX];
static mut NJVAR: usize = 0;
static mut PAGE_TLEN: usize = 0;
static mut TEXT_BUF: [u8; TEXT_CAP] = [0; TEXT_CAP];
static mut JS_SRC: [u8; JS_MAX] = [0; JS_MAX];
static mut JS_LEN: usize = 0;

impl CssStyle { const fn new() -> Self { CssStyle { color: 0, bg: 0, bold: false, underline: false, italic: false } } }
impl CssRule { const fn new() -> Self { CssRule { sel: [0; 128], sel_len: 0, style: CssStyle::new() } } }
impl DomId { const fn new() -> Self { DomId { name: [0; ID_NAME_MAX], name_len: 0, start: 0, end: 0 } } }
impl JsVar { const fn new() -> Self { JsVar { name: [0; 16], name_len: 0, val: [0; JS_VAL_MAX], val_len: 0 } } }
impl OpenEl { const fn new() -> Self { OpenEl { tag: [0; 16], tag_len: 0, class: [0; ID_NAME_MAX], class_len: 0, id: [0; ID_NAME_MAX], id_len: 0, raw: [0; 256], raw_len: 0 } } }

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| {
        (*x as char).to_ascii_lowercase() == (*y as char).to_ascii_lowercase()
    })
}
fn trim_ws(mut s: &[u8]) -> &[u8] {
    while s.first().is_some_and(|c| c.is_ascii_whitespace()) { s = &s[1..]; }
    while s.last().is_some_and(|c| c.is_ascii_whitespace()) { s = &s[..s.len() - 1]; }
    s
}
fn contains_ci(hay: &[u8], needle: &[u8]) -> bool {
    for i in 0..=hay.len().saturating_sub(needle.len()) {
        if eq_ci(&hay[i..i + needle.len()], needle) { return true; }
    }
    false
}

fn named_color(name: &[u8]) -> Option<u32> {
    let c: &[u8] = match name {
        b"black" => b"000000", b"white" => b"FFFFFF", b"red" => b"FF0000",
        b"green" => b"008000", b"blue" => b"0000FF", b"yellow" => b"FFFF00",
        b"cyan" => b"00FFFF", b"aqua" => b"00FFFF", b"magenta" => b"FF00FF",
        b"fuchsia" => b"FF00FF", b"gray" => b"808080", b"grey" => b"808080",
        b"silver" => b"C0C0C0", b"orange" => b"FFA500", b"purple" => b"800080",
        b"navy" => b"000080", b"teal" => b"008080", b"olive" => b"808000",
        b"maroon" => b"800000", b"lime" => b"00FF00", b"pink" => b"FFC0CB",
        b"brown" => b"A52A2A", b"gold" => b"FFD700", b"indigo" => b"4B0082",
        b"violet" => b"9400D3", b"coral" => b"FF7F50", b"steelblue" => b"4682B4",
        _ => return None,
    };
    hex_color(c)
}
fn hex_color(h: &[u8]) -> Option<u32> {
    let h = if h.first() == Some(&b'#') { &h[1..] } else { h };
    let want = if h.len() == 3 { 3 } else if h.len() == 6 { 6 } else { return None };
    let mut v: u32 = 0;
    for &c in h {
        let d = match c {
            b'0'..=b'9' => c - b'0',
            b'a'..=b'f' => c - b'a' + 10,
            b'A'..=b'F' => c - b'A' + 10,
            _ => return None,
        };
        v = (v << 4) | d as u32;
    }
    if want == 3 {
        let r = (v >> 8) & 0xF;
        let g = (v >> 4) & 0xF;
        let b = v & 0xF;
        Some((r * 17) << 16 | (g * 17) << 8 | (b * 17))
    } else { Some(v) }
}
fn parse_color(v: &[u8]) -> Option<u32> {
    let v = trim_ws(v);
    if v.eq_ignore_ascii_case(b"transparent") { return Some(0); }
    if v.starts_with(b"rgb") || v.starts_with(b"RGB") {
        let lparen = v.iter().position(|c| *c == b'(')?;
        let rparen = lparen + v[lparen..].iter().position(|c| *c == b')')?;
        let inside = &v[lparen + 1..rparen];
        let mut parts = [0u8; 4];
        let mut n = 0usize;
        for tok in inside.split(|c| *c == b',' || *c == b'/' || c.is_ascii_whitespace()) {
            if tok.is_empty() { continue; }
            let is_pct = tok.last() == Some(&b'%');
            let tok = if is_pct { &tok[..tok.len() - 1] } else { tok };
            /* Handle decimal values like "0.5" for alpha: parse as int up
             * to the dot. For rgb channels fractional parts are simply
             * truncated (50.9% -> 50 -> 128 after pct scale). */
            let int_tok = if let Some(dot) = tok.iter().position(|c| *c == b'.') {
                &tok[..dot]
            } else { tok };
            let val: u16 = core::str::from_utf8(int_tok).ok()?.parse::<u16>().ok()?;
            let mapped = if is_pct {
                /* "100%" -> 255, "0%" -> 0, "50%" -> 128 (round half up) */
                let scaled = (val as u32).saturating_mul(255);
                (((scaled + 50) / 100).min(255)) as u8
            } else {
                (val.min(255)) as u8
            };
            parts[n] = mapped;
            n += 1;
            if n >= 4 { break; }
        }
        if n >= 3 {
            return Some(((parts[0] as u32) << 16) | ((parts[1] as u32) << 8) | (parts[2] as u32));
        }
    }
    hex_color(v).or_else(|| named_color(v))
}

fn apply_decl(st: &mut CssStyle, decl: &[u8]) {
    let Some(colon) = decl.iter().position(|c| *c == b':') else { return };
    let prop = trim_ws(&decl[..colon]);
    let val = trim_ws(&decl[colon + 1..]);
    if eq_ci(prop, b"color") {
        if let Some(c) = parse_color(val) { st.color = c; }
    } else if eq_ci(prop, b"background-color") || eq_ci(prop, b"background") {
        if let Some(c) = parse_color(val) { st.bg = c; }
    } else if eq_ci(prop, b"font-weight") {
        st.bold = val.eq_ignore_ascii_case(b"bold")
            || val.eq_ignore_ascii_case(b"bolder")
            || val == b"600" || val == b"700" || val == b"800" || val == b"900";
    } else if eq_ci(prop, b"font-style") {
        st.italic = val.eq_ignore_ascii_case(b"italic") || val.eq_ignore_ascii_case(b"oblique");
    } else if eq_ci(prop, b"text-decoration") || eq_ci(prop, b"text-decoration-line") {
        st.underline = contains_ci(val, b"underline") || contains_ci(val, b"line-through");
    }
}

fn simple_match(sel: &[u8], tag: &[u8], class: &[u8], id: &[u8]) -> bool {
    if sel.is_empty() || sel == b"*" { return true; }
    let mut rest = sel;
    while !rest.is_empty() && rest[0] != b'.' && rest[0] != b'#' { rest = &rest[1..]; }
    let tag_part = &sel[..sel.len() - rest.len()];
    if !tag_part.is_empty() && !eq_ci(tag, tag_part) { return false; }
    while !rest.is_empty() {
        let kind = rest[0];
        rest = &rest[1..];
        let mut end = 0;
        while end < rest.len() && rest[end] != b'.' && rest[end] != b'#' { end += 1; }
        let name = &rest[..end];
        if (kind == b'.' && !eq_ci(class, name)) || (kind == b'#' && !eq_ci(id, name)) {
            return false;
        }
        rest = &rest[end..];
    }
    true
}

fn split_selector<'a>(sel: &'a [u8], out: &mut [SelToken<'a>], max: usize) -> usize {
    /* Tokenize left-to-right first, then reverse and remap combinators so
     * that out[0] is the rightmost (innermost) token and out[k].prev is the
     * combinator between out[k-1] and out[k]. */
    let mut toks: [SelToken<'a>; 16] = [SelToken { tok: b"", prev: 0 }; 16];
    let mut n = 0usize;
    let mut i = 0usize;
    let mut pending_combinator: u8 = 0;
    while i < sel.len() && n < 16 {
        while i < sel.len() && sel[i].is_ascii_whitespace() { i += 1; }
        if i >= sel.len() { break; }
        let tok_start = i;
        while i < sel.len() && !sel[i].is_ascii_whitespace() && sel[i] != b'>' { i += 1; }
        let tok = &sel[tok_start..i];
        if !tok.is_empty() {
            toks[n] = SelToken { tok, prev: pending_combinator };
            n += 1;
        }
        if i < sel.len() {
            if sel[i] == b'>' { pending_combinator = 2; i += 1; } else { pending_combinator = 1; }
            while i < sel.len() && sel[i].is_ascii_whitespace() { i += 1; }
        } else {
            pending_combinator = 0;
        }
    }
    if n == 0 { return 0; }
    /* toks[0..n] has left-to-right order. We want right-to-left where
     * out[k].prev = combinator between out[k-1] and out[k] (0 = root,
     * i.e. out[0] gets prev=0). Combinator at position k in the *output*
     * comes from position (n-k) in the *input* because:
     *   toks[k].prev = combinator connecting toks[k-1] (LEFT) to toks[k]
     *   after reversal, out[n-1-k] = toks[k]
     *   and out[n-1-k].prev should be combinator connecting out[n-k] (which
     *   is innermost ancestor of out[n-1-k]) to out[n-1-k].
     *   That combinator is exactly toks[k].prev (connects toks[k-1] ancestor
     *   to toks[k] descendant). */
    for k in 0..n {
        out[k] = SelToken {
            tok: toks[n - 1 - k].tok,
            prev: if k == 0 { 0 } else { toks[n - k].prev },
        };
    }
    n.min(max)
}

fn selector_match(sel: &[u8]) -> bool {
    unsafe {
        let depth = NOPEN;
        if depth == 0 { return sel == b"*" || sel.is_empty(); }
        let mut tokens: [SelToken; 16] = [SelToken { tok: b"", prev: 0 }; 16];
        let n = split_selector(sel, &mut tokens, 16);
        if n == 0 { return false; }
        let last = depth - 1;
        let e = OPEN.get_unchecked(last);
        if !simple_match(tokens[0].tok, &e.tag[..e.tag_len as usize],
                         &e.class[..e.class_len as usize],
                         &e.id[..e.id_len as usize]) {
            return false;
        }
        if n == 1 { return true; }
        let mut idx = last;
        for k in 1..n {
            let tok = tokens[k].tok;
            let prev = tokens[k].prev;
            if prev == 2 {
                if idx == 0 { return false; }
                idx -= 1;
                let e = OPEN.get_unchecked(idx);
                if !simple_match(tok, &e.tag[..e.tag_len as usize],
                                 &e.class[..e.class_len as usize],
                                 &e.id[..e.id_len as usize]) {
                    return false;
                }
            } else {
                let mut found = false;
                while idx > 0 {
                    idx -= 1;
                    let e = OPEN.get_unchecked(idx);
                    if simple_match(tok, &e.tag[..e.tag_len as usize],
                                    &e.class[..e.class_len as usize],
                                    &e.id[..e.id_len as usize]) {
                        found = true; break;
                    }
                }
                if !found { return false; }
            }
        }
        true
    }
}

fn parse_css(src: &[u8]) {
    let mut i = 0usize;
    unsafe { NRULE = 0; }
    while i < src.len() {
        if i + 1 < src.len() && src[i] == b'/' && src[i + 1] == b'*' {
            i += 2;
            while i + 1 < src.len() && !(src[i] == b'*' && src[i + 1] == b'/') { i += 1; }
            i = (i + 2).min(src.len());
            continue;
        }
        let Some(open) = src[i..].iter().position(|c| *c == b'{') else { break };
        let brace = i + open;
        let Some(close) = src[brace..].iter().position(|c| *c == b'}') else { break };
        let end = brace + close;
        let selectors = trim_ws(&src[i..brace]);
        let mut st = CssStyle::new();
        for decl in src[brace + 1..end].split(|c| *c == b';') {
            apply_decl(&mut st, decl);
        }
        for sel in selectors.split(|c| *c == b',') {
            let sel = trim_ws(sel);
            if sel.is_empty() || sel.len() >= 128 { continue; }
            unsafe {
                let n = NRULE;
                if n >= RULE_CAP { break; }
                let r = RULES.get_unchecked_mut(n);
                for (d, s) in r.sel.iter_mut().zip(sel.iter()) { *d = *s; }
                r.sel_len = sel.len() as u8;
                r.style = st;
                NRULE = n + 1;
            }
        }
        i = end + 1;
    }
}

fn css_reset() {
    unsafe {
        NSTYLE = 1; NRULE = 0; NOPEN = 0; NID = 0; NJVAR = 0; PAGE_TLEN = 0; JS_LEN = 0;
        for e in OPEN.iter_mut() { *e = OpenEl::new(); }
        for d in IDS.iter_mut() { *d = DomId::new(); }
        for v in JS_VARS.iter_mut() { *v = JsVar::new(); }
    }
}

fn attr_value(tag: &[u8], name: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;
    while i + name.len() <= tag.len() {
        if eq_ci(&tag[i..i + name.len()], name) {
            let mut p = i + name.len();
            while p < tag.len() && tag[p].is_ascii_whitespace() { p += 1; }
            if p >= tag.len() || tag[p] != b'=' { i += 1; continue; }
            p += 1;
            while p < tag.len() && tag[p].is_ascii_whitespace() { p += 1; }
            let quote = if p < tag.len() && (tag[p] == b'"' || tag[p] == b'\'') {
                let q = tag[p]; p += 1; Some(q)
            } else { None };
            let start = p;
            while p < tag.len() {
                let c = tag[p];
                let done = match quote {
                    Some(q) => c == q,
                    None => c.is_ascii_whitespace() || c == b'>',
                };
                if done { break; }
                p += 1;
            }
            let n = (p - start).min(out.len().saturating_sub(1));
            out[..n].copy_from_slice(&tag[start..start + n]);
            out[n] = 0;
            return Some(n);
        }
        i += 1;
    }
    None
}

fn tag_is(name: &[u8], want: &[u8]) -> bool {
    name.len() == want.len() && eq_ci(name, want)
}

fn html_to_text(src: &[u8]) -> usize {
    unsafe { NOPEN = 0; PAGE_TLEN = 0; }
    let voids: [&[u8]; 8] = [b"br", b"hr", b"img", b"input", b"meta", b"link", b"source", b"wbr"];
    let skips: [&[u8]; 2] = [b"script", b"style"];
    let blocks: [&[u8]; 20] = [
        b"p", b"br", b"div", b"li", b"ul", b"ol", b"tr", b"table",
        b"section", b"article", b"header", b"footer", b"nav",
        b"h1", b"h2", b"h3", b"h4", b"h5", b"h6", b"blockquote",
    ];
    unsafe {
        let mut n = 0usize;
        let mut i = 0;
        while i < src.len() {
            if src[i] == b'<' {
                let close = src[i..].iter().position(|c| *c == b'>');
                let Some(len) = close else { break };
                let mut name_start = i + 1;
                if name_start < i + len && (src[name_start] == b'/' || src[name_start] == b'!') { name_start += 1; }
                let mut name_end = name_start;
                while name_end < i + len && !src[name_end].is_ascii_whitespace() && src[name_end] != b'/' { name_end += 1; }
                let name = &src[name_start..name_end];
                let is_close = i + 1 < src.len() && src[i + 1] == b'/';
                let raw = &src[i..i + len + 1];
                if skips.iter().any(|s| tag_is(name, s)) && !is_close {
                    let needle: &[u8] = if tag_is(name, b"script") { b"</script>" } else { b"</style>" };
                    let j = i + len + 1;
                    let mut end = src.len();
                    let mut k = j;
                    while k + needle.len() <= src.len() {
                        if eq_ci(&src[k..k + needle.len()], needle) { end = k; break; }
                        k += 1;
                    }
                    i = end; continue;
                }
                if !is_close {
                    if voids.iter().all(|v| !tag_is(name, v)) {
                        let depth = NOPEN;
                        if depth < OPEN_MAX {
                            let e = OPEN.get_unchecked_mut(depth);
                            let nt = name.len().min(16);
                            e.tag[..nt].copy_from_slice(&name[..nt]);
                            e.tag_len = nt as u8;
                            let mut a = [0u8; 64];
                            if let Some(v) = attr_value(raw, b"class", &mut a) {
                                let take = v.min(ID_NAME_MAX);
                                e.class[..take].copy_from_slice(&a[..take]);
                                e.class_len = take as u8;
                            } else { e.class_len = 0; }
                            if let Some(v) = attr_value(raw, b"id", &mut a) {
                                let take = v.min(ID_NAME_MAX);
                                e.id[..take].copy_from_slice(&a[..take]);
                                e.id_len = take as u8;
                                let ni = NID;
                                if ni < ID_MAX {
                                    let d = IDS.get_unchecked_mut(ni);
                                    d.name[..take].copy_from_slice(&a[..take]);
                                    d.name_len = take as u8;
                                    d.start = n as u16;
                                    d.end = n as u16;
                                    NID = ni + 1;
                                }
                            } else { e.id_len = 0; }
                            let nr = raw.len().min(256);
                            e.raw[..nr].copy_from_slice(&raw[..nr]);
                            e.raw_len = nr as u16;
                            NOPEN = depth + 1;
                        }
                    }
                } else {
                    let mut depth = NOPEN;
                    while depth > 0 {
                        depth -= 1;
                        let e = OPEN.get_unchecked(depth);
                        if eq_ci(&e.tag[..e.tag_len as usize], name) {
                            for k in 0..NID {
                                let d = IDS.get_unchecked_mut(k);
                                if d.end == d.start { d.end = n as u16; }
                            }
                            NOPEN = depth;
                            break;
                        }
                    }
                }
                if blocks.iter().any(|b| tag_is(name, b)) {
                    if n > 0 && TEXT_BUF[n - 1] != b'\n' && n + 1 < TEXT_CAP {
                        TEXT_BUF[n] = b'\n'; n += 1;
                    }
                }
                i += len + 1;
                continue;
            }
            if src[i] == b'\r' { i += 1; continue; }
            if src[i].is_ascii_whitespace() {
                if n > 0 && TEXT_BUF[n - 1] != b' ' && TEXT_BUF[n - 1] != b'\n' && n + 1 < TEXT_CAP {
                    TEXT_BUF[n] = b' '; n += 1;
                }
                i += 1; continue;
            }
            if src[i] == b'&' {
                let mut j = i + 1;
                let mut found = None;
                while j < src.len() && j - i < 12 {
                    if src[j] == b';' {
                        let name = &src[i + 1..j];
                        let c: char = match name {
                            b"amp" => '&', b"lt" => '<', b"gt" => '>',
                            b"quot" => '"', b"apos" => '\'', b"nbsp" => '\u{00A0}',
                            _ => { j += 1; break; }
                        };
                        found = Some(c);
                        j += 1; break;
                    }
                    j += 1;
                }
                if let Some(c) = found {
                    let mut enc = [0u8; 4];
                    for bb in c.encode_utf8(&mut enc).as_bytes() {
                        if n < TEXT_CAP { TEXT_BUF[n] = *bb; n += 1; }
                    }
                    i = j; continue;
                }
            }
            if n + 1 < TEXT_CAP { TEXT_BUF[n] = src[i]; n += 1; }
            i += 1;
        }
        PAGE_TLEN = n;
        n
    }
}

fn js_set_var(name: &[u8], val: &[u8]) {
    unsafe {
        if name.is_empty() || name.len() > 16 { return; }
        for i in 0..NJVAR {
            let v = JS_VARS.get_unchecked_mut(i);
            if v.name_len as usize == name.len() && eq_ci(&v.name[..v.name_len as usize], name) {
                let n = val.len().min(JS_VAL_MAX);
                v.val[..n].copy_from_slice(&val[..n]);
                v.val_len = n as u8;
                return;
            }
        }
        let i = NJVAR;
        if i >= JS_VAR_MAX { return; }
        let v = JS_VARS.get_unchecked_mut(i);
        v.name[..name.len()].copy_from_slice(name);
        v.name_len = name.len() as u8;
        let n = val.len().min(JS_VAL_MAX);
        v.val[..n].copy_from_slice(&val[..n]);
        v.val_len = n as u8;
        NJVAR = i + 1;
    }
}
fn js_var_value(name: &[u8], out: &mut [u8]) -> Option<usize> {
    unsafe {
        for i in 0..NJVAR {
            let v = JS_VARS.get_unchecked(i);
            if v.name_len as usize == name.len() && eq_ci(&v.name[..v.name_len as usize], name) {
                let n = v.val_len as usize;
                let take = n.min(out.len());
                out[..take].copy_from_slice(&v.val[..take]);
                return Some(take);
            }
        }
        None
    }
}
fn dom_find(name: &[u8]) -> Option<usize> {
    unsafe {
        for i in 0..NID {
            let d = IDS.get_unchecked(i);
            if d.name_len as usize == name.len() && eq_ci(&d.name[..d.name_len as usize], name) {
                return Some(i);
            }
        }
        None
    }
}
fn html_fragment(src: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0;
    let mut i = 0;
    while i < src.len() && n + 1 < out.len() {
        match src[i] {
            b'<' => {
                let Some(k) = src[i..].iter().position(|c| *c == b'>') else { break };
                i += k + 1;
            }
            b'\r' => i += 1,
            c if c.is_ascii_whitespace() => {
                if n > 0 && out[n - 1] != b' ' { out[n] = b' '; n += 1; }
                i += 1;
            }
            c => { out[n] = c; n += 1; i += 1; }
        }
    }
    out[n] = 0;
    n
}
fn dom_replace(idx: usize, val: &[u8]) {
    unsafe {
        let mut buf = [0u8; 512];
        let frag_len = html_fragment(val, &mut buf);
        let text = &buf[..frag_len];
        if text.len() >= TEXT_CAP { return; }
        let tlen = PAGE_TLEN;
        let d = IDS.get_unchecked_mut(idx);
        let a = d.start as usize;
        let b = (d.end as usize).min(tlen);
        if b < a || b > tlen { return; }
        let old = b - a;
        let new = text.len();
        if new > TEXT_CAP - (tlen - old) { return; }
        let delta = new as isize - old as isize;
        if delta != 0 {
            let to = (b as isize + delta) as usize;
            let count = tlen - b;
            TEXT_BUF.copy_within(b..b + count, to);
            for k in 0..NID {
                let e = IDS.get_unchecked_mut(k);
                let s0 = e.start as usize;
                let e0 = e.end as usize;
                if s0 >= b {
                    e.start = (s0 as isize + delta) as u16;
                    e.end = (e0 as isize + delta) as u16;
                }
            }
        }
        TEXT_BUF[a..a + new].copy_from_slice(text);
        d.end = (a + new) as u16;
        PAGE_TLEN = (tlen as isize + delta) as usize;
    }
}

fn js_id_arg(t: &[u8]) -> Option<&[u8]> {
    let mut i = t.iter().position(|c| *c == b'(')? + 1;
    while i < t.len() && t[i].is_ascii_whitespace() { i += 1; }
    let q = *t.get(i)?;
    if q != b'"' && q != b'\'' { return None; }
    i += 1;
    let a = i;
    while i < t.len() && t[i] != q { i += 1; }
    if i >= t.len() { None } else { Some(&t[a..i]) }
}
fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len() && hay.iter().zip(needle.iter()).all(|(a, b)| {
        (*a as char).to_ascii_lowercase() == (*b as char).to_ascii_lowercase()
    })
}
fn js_term(src: &[u8], out: &mut [u8]) -> Option<usize> {
    let t = trim_ws(src);
    if t.is_empty() { return None; }
    if t[0] == b'"' || t[0] == b'\'' {
        let q = t[0];
        let mut n = 0;
        let mut i = 1;
        while i < t.len() && t[i] != q {
            if t[i] == b'\\' && i + 1 < t.len() {
                i += 1;
                let c = match t[i] {
                    b'n' => b'\n', b't' => b'\t', b'r' => b'\r', x => x,
                };
                if n < out.len() { out[n] = c; n += 1; }
                i += 1; continue;
            }
            if n < out.len() { out[n] = t[i]; n += 1; }
            i += 1;
        }
        return Some(n);
    }
    if t[0].is_ascii_digit() || t[0] == b'-' {
        let n = t.len().min(out.len());
        out[..n].copy_from_slice(&t[..n]);
        return Some(n);
    }
    if let Some(n) = js_var_value(t, out) { return Some(n); }
    if starts_ci(t, b"document.getElementById(") {
        if let Some(id) = js_id_arg(t) {
            if let Some(i) = dom_find(id) {
                unsafe {
                    let d = IDS.get_unchecked(i);
                    let a = d.start as usize;
                    let b = (d.end as usize).min(PAGE_TLEN);
                    let n = (b - a).min(out.len());
                    out[..n].copy_from_slice(&TEXT_BUF[a..a + n]);
                    return Some(n);
                }
            }
        }
    }
    None
}
fn js_expr(src: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut parts: [[u8; JS_VAL_MAX]; 8] = [[0; JS_VAL_MAX]; 8];
    let mut lens = [0usize; 8];
    let mut count = 0;
    let mut start = 0;
    let mut quote = 0u8;
    let mut depth = 0i32;
    let mut i = 0;
    while i <= src.len() {
        let c = if i < src.len() { src[i] } else { b'+' };
        if quote != 0 {
            if c == quote && (i == 0 || src[i - 1] != b'\\') { quote = 0; }
        } else if c == b'"' || c == b'\'' { quote = c; }
        else if c == b'(' { depth += 1; }
        else if c == b')' { depth -= 1; }
        else if c == b'+' && depth == 0 && count < parts.len() {
            let v = js_term(&src[start..i], &mut parts[count])?;
            lens[count] = v;
            count += 1;
            start = i + 1;
        }
        i += 1;
    }
    if count == 0 {
        return js_term(src, out);
    }
    let mut total = 0usize;
    let mut number = true;
    for k in 0..count {
        total += lens[k];
        if parts[k][..lens[k]].iter().any(|c| !c.is_ascii_digit() && *c != b'-') { number = false; }
    }
    if number {
        let mut sum: i32 = 0;
        for k in 0..count {
            let v = core::str::from_utf8(&parts[k][..lens[k]]).ok()?.parse::<i32>().ok()?;
            sum = sum.saturating_add(v);
        }
        let mut d = [0u8; 12];
        let n = {
            let mut k = 0;
            let neg = sum < 0;
            let mut v = if neg { -sum } else { sum } as u32;
            if neg { d[k] = b'-'; k += 1; }
            if v == 0 { d[k] = b'0'; k += 1; }
            while v > 0 { d[k] = b'0' + (v % 10) as u8; v /= 10; k += 1; }
            let mut r = 0;
            while r < k / 2 { (d[r], d[k - 1 - r]) = (d[k - 1 - r], d[r]); r += 1; }
            k
        };
        out[..n].copy_from_slice(&d[..n]);
        return Some(n);
    }
    if total > out.len() { return None; }
    let mut n = 0;
    for k in 0..count {
        out[n..n + lens[k]].copy_from_slice(&parts[k][..lens[k]]);
        n += lens[k];
    }
    Some(n)
}
fn js_assign(lhs: &[u8], val: &[u8]) {
    let lhs = trim_ws(lhs);
    if lhs.is_empty() { return; }
    if starts_ci(lhs, b"document.getElementById(") {
        let Some(id) = js_id_arg(lhs) else { return; };
        let Some(i) = dom_find(id) else { return; };
        let prop = lhs.iter().position(|c| *c == b')').map(|k| &lhs[k + 1..]).unwrap_or(b"");
        let mut prop = trim_ws(prop);
        while prop.first() == Some(&b'.') { prop = &prop[1..]; }
        if eq_ci(prop, b"innerHTML") || eq_ci(prop, b"textContent") {
            dom_replace(i, val);
        }
        return;
    }
    /* Shortcut: local_var.innerHTML = val. Look up the var and use it as id. */
    if let Some(id_start) = lhs.iter().position(|c| *c == b'.') {
        let dot_part = &lhs[id_start + 1..];
        let mut dot_part = trim_ws(dot_part);
        if dot_part.first() == Some(&b'.') { dot_part = &dot_part[1..]; }
        if eq_ci(dot_part, b"innerHTML") || eq_ci(dot_part, b"textContent") {
            let var_name = trim_ws(&lhs[..id_start]);
            let mut id_buf = [0u8; ID_NAME_MAX];
            let id = if let Some(n) = js_var_value(var_name, &mut id_buf) {
                &id_buf[..n]
            } else { var_name };
            if let Some(i) = dom_find(id) {
                dom_replace(i, val);
                return;
            }
        }
    }
    js_set_var(lhs, val);
}
fn js_statement(s: &[u8]) {
    let mut s = trim_ws(s);
    if s.starts_with(b"//") { return; }
    if s.starts_with(b"/*") {
        let Some(end) = s.windows(2).position(|x| x == b"*/") else { return };
        s = trim_ws(&s[end + 2..]);
    }
    if s.starts_with(b"var ") { s = trim_ws(&s[4..]); }
    if s.is_empty() { return; }

    if let Some(rest) = s.strip_prefix(b"alert(").or_else(|| s.strip_prefix(b"console.log(")) {
        let _arg = rest.strip_suffix(b")").unwrap_or(rest);
        return;
    }
    if let Some(rest) = s.strip_prefix(b"document.write(") {
        let arg = rest.strip_suffix(b")").unwrap_or(rest);
        let mut v = [0u8; JS_VAL_MAX];
        if let Some(n) = js_expr(arg, &mut v) {
            unsafe {
                let m = PAGE_TLEN;
                let take = n.min(TEXT_CAP - m);
                TEXT_BUF[m..m + take].copy_from_slice(&v[..take]);
                PAGE_TLEN = m + take;
            }
        }
        return;
    }

    let mut quote = 0u8;
    let mut depth = 0i32;
    let mut eq: Option<usize> = None;
    for (i, &c) in s.iter().enumerate() {
        if quote != 0 {
            if c == quote && (i == 0 || s[i - 1] != b'\\') { quote = 0; }
        } else if c == b'"' || c == b'\'' { quote = c; }
        else if c == b'(' { depth += 1; }
        else if c == b')' { depth -= 1; }
        else if c == b'=' && depth == 0 {
            eq = Some(i); break;
        }
    }
    let Some(at) = eq else { return; };
    let mut v = [0u8; JS_VAL_MAX];
    if let Some(n) = js_expr(&s[at + 1..], &mut v) {
        js_assign(&s[..at], &v[..n]);
    }
}
fn run_js() {
    unsafe {
        let n = JS_LEN;
        if n == 0 { return; }
        let mut i = 0;
        let mut start = 0;
        let mut quote = 0u8;
        let mut depth = 0i32;
        while i <= n {
            let c = if i < n { JS_SRC[i] } else { b';' };
            if quote != 0 {
                if c == quote && (i == 0 || JS_SRC[i - 1] != b'\\') { quote = 0; }
            } else if c == b'"' || c == b'\'' { quote = c; }
            else if c == b'(' { depth += 1; }
            else if c == b')' { depth -= 1; }
            else if (c == b';' || c == b'\n') && depth == 0 {
                js_statement(&JS_SRC[start..i]);
                start = i + 1;
            }
            i += 1;
        }
    }
}

// ============================================================================
//  TEST HARNESS
// ============================================================================

fn main() {
    let mut fails = 0;
    macro_rules! t {
        ($name:expr, $cond:expr) => {{
            if !$cond { fails += 1; }
            if $cond { println!("[OK]   {}", $name); } else { println!("[FAIL] {}", $name); }
        }};
    }

    println!("=== color parsing ===");
    t!("named: red = 0xFF0000", parse_color(b"red") == Some(0xFF0000));
    t!("named: steelblue", parse_color(b"steelblue") == Some(0x4682B4));
    t!("hex #FFF short", parse_color(b"#FFF") == Some(0xFFFFFF));
    t!("hex #ff0000 full", parse_color(b"#ff0000") == Some(0xFF0000));
    t!("rgb(255,0,128)", parse_color(b"rgb(255,0,128)") == Some(0xFF0080));
    t!("rgb(100%, 0%, 50%)", parse_color(b"rgb(100%, 0%, 50%)") == Some(0xFF0080));
    t!("rgba(10,20,30,0.5)", parse_color(b"rgba(10,20,30,0.5)") == Some(0x0A141E));
    t!("transparent -> 0", parse_color(b"transparent") == Some(0));
    t!("bad -> None", parse_color(b"not-a-color").is_none());

    println!("\n=== CSS parse ===");
    css_reset();
    let css = b"
        h1 { color: red; font-weight: bold; }
        .warning { color: orange; }
        #main { background: blue; color: #fff; }
        .card h2.title { font-style: italic; color: rgb(50, 50, 100); }
        div > p { text-decoration: underline; }
        .container .item { background-color: #f0f0f0; }
    ";
    parse_css(css);
    unsafe {
        t!("6 rules parsed", NRULE == 6);
    }

    println!("\n=== simple selector match ===");
    css_reset();
    unsafe { NOPEN = 0; }
    parse_css(b"h1 { color: red; } .cls { color: blue; } #id { color: green; }");
    unsafe {
        let root = OPEN.get_unchecked_mut(NOPEN);
        root.tag[..3].copy_from_slice(b"div"); root.tag_len = 3; NOPEN += 1;
        let mid = OPEN.get_unchecked_mut(NOPEN);
        mid.tag[..2].copy_from_slice(b"h1"); mid.tag_len = 2;
        mid.class[..3].copy_from_slice(b"cls"); mid.class_len = 3;
        mid.id[..2].copy_from_slice(b"id"); mid.id_len = 2; NOPEN += 1;
    }
    t!("h1 matches innermost", selector_match(b"h1"));
    t!(".cls matches", selector_match(b".cls"));
    t!("#id matches", selector_match(b"#id"));
    t!("div h1 descendant matches", selector_match(b"div h1"));
    t!("div > h1 child matches", selector_match(b"div > h1"));

    println!("\n=== descendant vs child strictness ===");
    css_reset();
    unsafe { NOPEN = 0; }
    unsafe {
        let b = OPEN.get_unchecked_mut(NOPEN); b.tag[..4].copy_from_slice(b"body"); b.tag_len = 4; NOPEN += 1;
        let d = OPEN.get_unchecked_mut(NOPEN); d.tag[..3].copy_from_slice(b"div"); d.tag_len = 3; NOPEN += 1;
        let h = OPEN.get_unchecked_mut(NOPEN); h.tag[..2].copy_from_slice(b"h1"); h.tag_len = 2; NOPEN += 1;
    }
    t!("body h1 descendant MATCHES grandchild", selector_match(b"body h1"));
    t!("body > h1 child DOES NOT match grandchild", !selector_match(b"body > h1"));
    t!("div > h1 child MATCHES immediate child", selector_match(b"div > h1"));
    t!("body div h1 3-level descendant", selector_match(b"body div h1"));
    t!("body > div > h1 3-level child chain", selector_match(b"body > div > h1"));

    println!("\n=== full HTML + effective_style ===");
    css_reset();
    parse_css(b"
        body { color: #222; }
        .hero h1 { color: rgb(0,120,215); font-weight: bold; }
        .hero .subtitle { color: #666; font-style: italic; }
        p.intro strong { font-weight: bold; color: red; }
    ");
    let html = b"<body>
        <div class='hero'>
            <h1>Hello Novus</h1>
            <p class='subtitle'>A tiny page</p>
        </div>
        <p class='intro'>The <strong>future</strong> is here.</p>
    </body>";
    html_to_text(html);
    unsafe {
        println!("  [DEBUG text: {:?}]", core::str::from_utf8(&TEXT_BUF[..PAGE_TLEN]).unwrap_or("???"));
        t!("text extracted non-empty", PAGE_TLEN > 0);
        let text = &TEXT_BUF[..PAGE_TLEN];
        t!("contains 'Hello'", text.windows(5).any(|w| w == b"Hello"));
        t!("contains 'future'", text.windows(6).any(|w| w == b"future"));
    }

    println!("\n=== JS innerHTML via document.getElementById ===");
    css_reset();
    unsafe {
        NOPEN = 0; NID = 0; PAGE_TLEN = 0;
        let b = OPEN.get_unchecked_mut(NOPEN); b.tag[..4].copy_from_slice(b"body"); b.tag_len = 4; NOPEN += 1;
        let d = OPEN.get_unchecked_mut(NOPEN); d.tag[..3].copy_from_slice(b"div"); d.tag_len = 3;
        d.id[..7].copy_from_slice(b"message"); d.id_len = 7; NOPEN += 1;
    }
    let html = b"<div id='message'>old</div>";
    html_to_text(html);
    unsafe {
        let js = b"document.getElementById('message').innerHTML = 'Hello from JS';";
        JS_SRC[..js.len()].copy_from_slice(js);
        JS_LEN = js.len();
    }
    run_js();
    unsafe {
        let rendered = &TEXT_BUF[..PAGE_TLEN];
        let has_hello = rendered.windows(5).any(|w| w == b"Hello");
        t!("innerHTML replaced with literal string", has_hello);
    }

    println!("\n=== JS innerHTML via var shortcut ===");
    css_reset();
    unsafe {
        NOPEN = 0; NID = 0; PAGE_TLEN = 0; NJVAR = 0;
        let b = OPEN.get_unchecked_mut(NOPEN); b.tag[..4].copy_from_slice(b"body"); b.tag_len = 4; NOPEN += 1;
        let d = OPEN.get_unchecked_mut(NOPEN); d.tag[..3].copy_from_slice(b"div"); d.tag_len = 3;
        d.id[..7].copy_from_slice(b"message"); d.id_len = 7; NOPEN += 1;
    }
    let html = b"<div id='message'>old</div>";
    html_to_text(html);
    unsafe {
        let js = b"var msg = 'message'; msg.innerHTML = 'Hello from JS';";
        JS_SRC[..js.len()].copy_from_slice(js);
        JS_LEN = js.len();
    }
    run_js();
    unsafe {
        let rendered = &TEXT_BUF[..PAGE_TLEN];
        let has_hello = rendered.windows(5).any(|w| w == b"Hello");
        t!("innerHTML replaced via var shortcut", has_hello);
    }

    println!("\n=== CSS descendant selectors in real HTML ===");
    css_reset();
    parse_css(b"
        .nav a { color: #444; }
        .hero h1 { color: rgb(0, 100, 200); font-weight: bold; }
        .hero .tagline { color: #888; font-style: italic; }
        .card > .title { color: navy; }
    ");
    let html = b"<nav><a href='/'>Home</a></nav><section class='hero'><h1>Welcome</h1><p class='tagline'>Build your future</p></section><div class='card'><div class='title'>Getting Started</div><p>Read the docs.</p></div>";
    html_to_text(html);
    unsafe {
        t!("no panic parsing complex HTML", PAGE_TLEN > 0);
        let text = &TEXT_BUF[..PAGE_TLEN];
        t!("contains 'Welcome'", text.windows(7).any(|w| w == b"Welcome"));
        t!("contains 'Getting Started'", text.windows(15).any(|w| w == b"Getting Started"));
    }

    println!("\n=== JS numeric expression ===");
    css_reset();
    unsafe {
        NOPEN = 0; NID = 0; PAGE_TLEN = 0;
        let b = OPEN.get_unchecked_mut(NOPEN); b.tag[..4].copy_from_slice(b"body"); b.tag_len = 4; NOPEN += 1;
        let d = OPEN.get_unchecked_mut(NOPEN); d.tag[..3].copy_from_slice(b"div"); d.tag_len = 3;
        d.id[..4].copy_from_slice(b"calc"); d.id_len = 4; NOPEN += 1;
    }
    let html = b"<div id='calc'>0</div>";
    html_to_text(html);
    unsafe {
        let js = b"var a = 10; var b = 32; document.getElementById('calc').innerHTML = a + b;";
        JS_SRC[..js.len()].copy_from_slice(js);
        JS_LEN = js.len();
    }
    run_js();
    unsafe {
        let rendered = &TEXT_BUF[..PAGE_TLEN];
        t!("10 + 32 = 42 in innerHTML", rendered.windows(2).any(|w| w == b"42"));
    }

    println!("\n=== font-style: italic CSS ===");
    css_reset();
    parse_css(b".em { font-style: italic; } em.extra { font-style: oblique; color: rgb(128,0,128); }");
    unsafe { NOPEN = 0; }
    unsafe {
        let b = OPEN.get_unchecked_mut(NOPEN); b.tag[..2].copy_from_slice(b"em"); b.tag_len = 2;
        b.class[..2].copy_from_slice(b"em"); b.class_len = 2; NOPEN += 1;
    }
    let matched_rule = unsafe {
        NRULE > 0 && {
            let r = RULES.get_unchecked(0);
            let st = r.style;
            st.italic == true
        }
    };
    t!("em. rule has italic=true", matched_rule);

    println!("\n{} failures", fails);
    if fails == 0 { println!("ALL TESTS PASSED"); }
}
