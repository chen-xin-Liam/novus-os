//! CSS 声明的拆分与 `display` 取值判定。
//!
//! 抽成独立模块只有一个理由：这些规则要能被宿主机用例直接驱动。浏览器里
//! 的 `apply_decl()` 同时在两个地方跑——`<style>` 里的规则表和元素的
//! `style="…"` 内联串——过去它们各自 `split(';')` 再自己找冒号、自己 trim，
//! 于是「`display : none` 带空格」和「`display:none !important`」这类写法
//! 只能靠肉眼在 QEMU 里看结果。这里把「一条声明怎么拆」和「display 的值是
//! 不是 none」钉成纯函数，`scripts/browser-display-selftest.rs` 直接驱动。
//!
//! 关于 `display: none`：这是网页里最常用的「存在但不要画出来」的写法
//! （导航菜单、弹窗、给手机准备的另一套正文、表单模板）。浏览器此前完全不
//! 认，这些块会像普通段落一样被画进页面正文里，读起来是一堆互不相干、
//! 重复出现的文字。认出来之后，命中元素的整棵子树都不再向正文落字。
//!
//! 尾部 `!important` 也在这里统一剥掉（`value()`）：它只影响层叠优先级，
//! 而这个浏览器没有权重（按文档顺序后写覆盖）——以前只有
//! `display`/`visibility`/`text-decoration` 三条会剥，`color`/`background-color`/
//! `font-weight`/`font-style`/`text-align` 拿整串去比，带 `!important` 的声明
//! 就整条静默失效（见 `value()` 的注释）。

/// CSS 词法里的空白：空格、制表、回车、换行、换页。
pub fn is_ws(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\r' || b == b'\n' || b == 0x0c
}

pub fn trim(mut s: &[u8]) -> &[u8] {
    while let Some((&c, rest)) = s.split_first() {
        if !is_ws(c) {
            break;
        }
        s = rest;
    }
    while let Some((&c, rest)) = s.split_last() {
        if !is_ws(c) {
            break;
        }
        s = rest;
    }
    s
}

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len()
        && a.iter()
            .zip(b.iter())
            .all(|(x, y)| x.to_ascii_lowercase() == y.to_ascii_lowercase())
}

/// 一条声明拆成 (属性名, 值)，两边都去掉空白。
///
/// 没有冒号、或者冒号前是空的（`; : ;` 这种空声明）返回 `None`——空属性名
/// 匹配不到任何东西，让它继续往下传只会多一次无用比较。
pub fn split_decl(decl: &[u8]) -> Option<(&[u8], &[u8])> {
    let colon = decl.iter().position(|c| *c == b':')?;
    let prop = trim(&decl[..colon]);
    if prop.is_empty() {
        return None;
    }
    Some((prop, trim(&decl[colon + 1..])))
}

/// 去掉值尾部的 `!important`（大小写不敏感）。`display: none !important`
/// 和 `display: none` 在这个浏览器里没有优先级差别——它没有层叠权重，
/// 但作者写 `!important` 的意图就是「一定要生效」，把它当垃圾值丢掉会让
/// 那一块本该隐藏的内容重新出现。
pub fn strip_important(v: &[u8]) -> &[u8] {
    let Some(bang) = v.iter().position(|c| *c == b'!') else {
        return v;
    };
    let tail = trim(&v[bang + 1..]);
    if eq_ci(tail, b"important") {
        trim(&v[..bang])
    } else {
        v
    }
}

/// 一条声明右值拿去解析时的样子：去两端空白、去尾部 `!important`。
///
/// `strip_important()` 以前只被 `display` / `visibility` / `text-decoration`
/// 三条用到，其余属性都是拿 `split_decl()` 返回的整串值去比：`parse_color()`
/// 认不出 `red !important`，`html_align::of_value()` 认不出 `center !important`，
/// 字重那串比较也认不出 `bold !important`。结果是这几条声明被静默丢弃，
/// 页面按继承值画，作者看不出自己的样式少了一条。
///
/// 而 `!important` 在真实样式表里遍地都是：各种 reset、WordPress 主题、老站点、
/// 邮件模板、Bootstrap 的工具类。它本身不改变值，只影响层叠优先级——这个
/// 浏览器没有层叠权重（按文档顺序后写覆盖），所以直接剥掉就是正确结果。
///
/// 只剥尾部那一个整体记号：`url(a!important)` 这种值里带 `!` 的保持原样，
/// `! important`（`!` 与记号之间有空白）照 CSS 语法也是合法的，一并认。
pub fn value(v: &[u8]) -> &[u8] {
    strip_important(trim(v))
}

/// `font-weight` 的值是不是加粗。
///
/// 认 `bold`/`bolder`（与 HTML 的 `<b>`/`<strong>` 同一档）和 CSS 规范里
/// 600–900 的数字档；500 及以下是常规字重，`normal` 明确取消加粗。
/// `!important` 先剥掉：`.bold { font-weight: bold !important }` 是工具类
/// 样式表里最常见的写法之一，以前它整条失效、正文不加粗。
pub fn is_bold(v: &[u8]) -> bool {
    let v = value(v);
    eq_ci(v, b"bold")
        || eq_ci(v, b"bolder")
        || v == b"600"
        || v == b"700"
        || v == b"800"
        || v == b"900"
}

/// `font-style` 的值是不是斜体（`italic` / `oblique`）。`normal` 与认不出的词
/// 都返回 `false`——这条声明是赋值，`font-style: normal` 就是要取消外层的斜体。
pub fn is_italic(v: &[u8]) -> bool {
    let v = value(v);
    eq_ci(v, b"italic") || eq_ci(v, b"oblique")
}

/// `display` 的值是不是 `none`。
///
/// 只认整个值等于 `none`（允许大小写、前后空白、尾部 `!important`）。
/// `display: inline-block`、`display: block`、`display: flex` 都照常显示——
/// 这个渲染器只有一个流式正文，所有这些值落到同一套排版里，唯一能改变
/// 结果的就是「画还是不画」。
pub fn is_none_value(val: &[u8]) -> bool {
    eq_ci(strip_important(trim(val)), b"none")
}

/// 一整串声明（`color:red; display:none; font-weight:bold`）里 `display`
/// 最后落成什么。内联 `style=` 的判定走这里，`<style>` 规则表按单条声明
/// 调用 `split_decl()` + `is_none_value()`。
///
/// 返回 `None` 表示这串声明里根本没有 `display`——和「有 `display` 但不是
/// none」不是一回事：前者不该改变外层的判定，后者要覆盖外层。同一串里写
/// 了两次 `display` 时后一条生效（`display:none; display:block` 是显示，
/// 反过来是隐藏），这是层叠的规矩，早先那句「见到 none 就算隐藏」会把
/// 作者显式改回来的块也一并吞掉。
pub fn display_value(decls: &[u8]) -> Option<bool> {
    let mut hit: Option<bool> = None;
    for decl in decls.split(|c| *c == b';') {
        if let Some((prop, val)) = split_decl(decl) {
            if eq_ci(prop, b"display") {
                hit = Some(is_none_value(val));
            }
        }
    }
    hit
}

/// 这串声明是否最终把元素设成 `display: none`。
pub fn display_none(decls: &[u8]) -> bool {
    display_value(decls) == Some(true)
}

/// 词里用到的字符：字母数字、`-`、`_`。`line-through` 自己带连字符，所以
/// 边界判定不能只按字母算，否则 `line-through` 里的 `through` 会被当成一个词。
fn is_word_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'-' || b == b'_'
}

/// `needle` 是否作为**独立词**出现在 `hay` 里（大小写不敏感）。
///
/// 不能用子串判定：`text-decoration: none` 与 `text-decoration: underline`
/// 要分开，`no-underline`（不标准的写法）也不该被当成 `underline`。
fn has_word(hay: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() || hay.len() < needle.len() {
        return false;
    }
    let mut i = 0;
    while i + needle.len() <= hay.len() {
        if eq_ci(&hay[i..i + needle.len()], needle) {
            let before = i == 0 || !is_word_byte(hay[i - 1]);
            let after = i + needle.len() == hay.len() || !is_word_byte(hay[i + needle.len()]);
            if before && after {
                return true;
            }
        }
        i += 1;
    }
    false
}

/// `text-decoration` / `text-decoration-line` 的值落到 (下划线, 删除线)。
///
/// 返回值是**最终状态**而不是「要加什么」：`none` 明确表示「什么线都没有」，
/// 调用方拿它去覆盖外层已经有的线。这正是导航条 `.plain { text-decoration:
/// none }` 想要的——过去只认 `underline`/`line-through` 两个正向词，`none`
/// 落进空分支，链接的下划线永远去不掉。
///
/// `none` 与别的词同时出现时按 `none` 处理：作者写 none 就是要取消，
/// 同时写两个互相矛盾的值本来就是无效声明，取消比照画更符合意图。
pub fn decoration(val: &[u8]) -> (bool, bool) {
    let v = strip_important(trim(val));
    if has_word(v, b"none") {
        return (false, false);
    }
    (has_word(v, b"underline"), has_word(v, b"line-through"))
}

/// `visibility` 的值：`Some(true)` = 不画、`Some(false)` = 显示、`None` = 不是
/// 这个属性认得的词。
///
/// `visibility: hidden` 与 `display: none` 不是一回事：前者**占位**，只是不
/// 画出来（提示层、占位标签、`skip-link` 都用它），后者连位置都没有。这里
/// 只负责取值；「占位但不画」由绘制层做。
///
/// 认得的词只有 `hidden`、`collapse`（表格行折叠，这里等同 hidden）与
/// `visible`。`inherit` / `initial` / `unset` 与拼错的词都返回 `None`，
/// 让调用方保持原判定——否则一个 `visibility: inherit` 会莫名其妙地把祖先
/// 的隐藏状态清掉。
pub fn visibility_value(val: &[u8]) -> Option<bool> {
    let v = strip_important(trim(val));
    if has_word(v, b"hidden") || has_word(v, b"collapse") {
        return Some(true);
    }
    if has_word(v, b"visible") {
        return Some(false);
    }
    None
}

/// `class="…"` 里有没有 `name` 这个类名。
///
/// `class` 是**一组**用空白隔开的记号，不是一整串：`<div class="card wide">`
/// 同时属于 `.card` 和 `.wide`。这里以前拿整个属性值去和选择器里的名字比
/// 整串相等，于是只要写了两个类名，这条元素就谁也匹配不上——`btn btn-primary`
/// 这种写法在真实页面里是主流（Bootstrap、Tailwind 出来的每个元素都是
/// 一串工具类），它们的样式整批失效，页面上只剩正文本身。
///
/// 判定是**整词**相等而不是子串：`class="btn-primary"` 不能命中 `.btn`，
/// `class="wide-2"` 也不能命中 `.wide`。分隔符按 CSS 的空白定义（空格、
/// 制表、回车、换行、换页），所以 `class=" a \n b "` 里的 `a`、`b` 都算。
///
/// 大小写：HTML 规定 `class` 的值**区分大小写**，这里与浏览器既有的
/// 标签名比较保持一致，仍然不区分——改这一条会同时改变已有页面的匹配结果，
/// 需要单独一轮取证，不在「多类名」这条修复的范围里。
pub fn class_has(attr: &[u8], name: &[u8]) -> bool {
    if name.is_empty() {
        return false;
    }
    let mut i = 0usize;
    while i < attr.len() {
        while i < attr.len() && is_ws(attr[i]) {
            i += 1;
        }
        let start = i;
        while i < attr.len() && !is_ws(attr[i]) {
            i += 1;
        }
        if i > start && eq_ci(&attr[start..i], name) {
            return true;
        }
    }
    false
}

/// 就地摘掉 `/* ... */` 注释，返回剩下的字节数。
///
/// `<style>` 里的注释以前只在**规则之间**被跳过：`parse_css()` 的扫描循环开头
/// 认得 `/*`，但一旦进了 `{ ... }`，正文是按 `;` 硬切的，注释就留在了声明里。
/// 于是 `.btn { color: red; /* 居中的图标 */ text-align: center }` 这一行里，
/// 注释跟着后面的 `text-align` 一起成了一个属性名叫 `/* 居中的图标 */ text-align`
/// 的声明——匹配不上任何属性，整条被丢掉。页面上看不出「这里少了一条样式」，
/// 只是那个本该居中的按钮没有居中。更糟的两种写法：
///
/// - 注释里带 `}`（`/* 旧样式： .a{...} */`）：块在这里提前结束，后面所有声明
///   连同其余规则一起作废；
/// - 注释里带 `;`（`/* 圆角; 阴影 */`）：注释被从中间切开，切出来的前半段
///   跟着下一条声明一起丢掉。
///
/// 注释在 CSS 里本来就不产生任何东西（CSS Syntax §4.3.2 的 `/* */` 是空白），
/// 所以在解析之前一次性摘掉是唯一不会漏的做法：解析器此后看不到注释，也就
/// 不会再有「注释里的括号/分号被当成语法」这一类问题。
///
/// 就地压缩（写指针永远不越过读指针），因此不需要第二个 32 KiB 的缓冲；
/// 浏览器在 `<style>` 全部收完之后、`parse_css()` 之前调一次，跨块（一次
/// `css_append` 只拿到半个注释）也因此不成问题。
pub fn strip_comments_in_place(buf: &mut [u8]) -> usize {
    let n = buf.len();
    let mut r = 0usize;
    let mut w = 0usize;

    while r < n {
        if r + 1 < n && buf[r] == b'/' && buf[r + 1] == b'*' {
            r += 2;
            while r + 1 < n && !(buf[r] == b'*' && buf[r + 1] == b'/') {
                r += 1;
            }
            /* 没有闭合的注释吃到文本尾：与浏览器一致，剩下的都不算样式。 */
            r = if r + 1 < n { r + 2 } else { n };
            continue;
        }
        buf[w] = buf[r];
        w += 1;
        r += 1;
    }
    w
}

/// 规则表里一条选择器最多能放多少字节（与 `browser.rs` 的 `CssRule.sel`
/// 同宽，两边都用这一个常量，免得再各写一个数）。
pub const RULE_SEL_MAX: usize = 128;

/// 一条选择器最多拆成几个记号：`div.content > ul.list li a` 是四个。
///
/// 这是 `browser.rs::split_selector` 记号表的深度。超过它的选择器拆不完，
/// 最先被丢掉的恰好是**最内层**的几个记号，匹配结果会变成「拿祖先去对
/// 元素」，也就是错的样式而不是没有样式——所以宁可整条不要。
pub const RULE_SEL_TOKENS: usize = 16;

/// 一条选择器能不能进规则表。
///
/// 三个条件：非空、长度放得下 `CssRule.sel`、记号数不超过记号表深度。
///
/// 历史上这里只在解析处写了一个 `sel.len() >= 32`，而 `CssRule.sel` 早已是
/// 128 字节——两个数字各写一份、后者被改大时前者没跟上。结果是长度 32 字节
/// 及以上的选择器**整条静默丢弃**：`div.content > ul.list li.item a`（37 字节）
/// 这种完全正常的后代链写在 `<style>` 里等于没写，页面上一个像素都不变，
/// 也没有任何日志。把两边钉到同一个常量上，顺便把「记号太多拆不完」也挡在
/// 解析期，而不是让它变成一条会错误命中的规则。
pub fn sel_fits(sel: &[u8]) -> bool {
    if sel.is_empty() || sel.len() > RULE_SEL_MAX {
        return false;
    }
    let mut tokens = 0usize;
    let mut i = 0usize;
    while i < sel.len() {
        while i < sel.len() && (is_ws(sel[i]) || sel[i] == b'>') {
            i += 1;
        }
        if i >= sel.len() {
            break;
        }
        tokens += 1;
        if tokens > RULE_SEL_TOKENS {
            return false;
        }
        while i < sel.len() && !is_ws(sel[i]) && sel[i] != b'>' {
            i += 1;
        }
    }
    tokens != 0
}

/// CSS 自定义属性名（`--brand`）。
pub fn is_custom_prop(prop: &[u8]) -> bool {
    prop.len() > 2 && prop[0] == b'-' && prop[1] == b'-'
}

/// 选择器是不是在给整页根元素定义变量（`:root` / `html`）。
///
/// `parse_css()` 只把根作用域里的 `--x` 收进全局变量表；`.dark { --bg:
/// #000 }` 这种局部主题覆盖不能泄漏到浅色页面上，否则正文配色会整体翻转。
pub fn root_selector(sel: &[u8]) -> bool {
    let s = trim(sel);
    if s.is_empty() {
        return false;
    }
    /* `:root, :host` 在调用前通常已按逗号拆开；这里仍兼容整串。 */
    let mut i = 0usize;
    while i + 5 <= s.len() {
        if &s[i..i + 5] == b":root" {
            return true;
        }
        i += 1;
    }
    let end = s
        .iter()
        .position(|c| matches!(c, b'.' | b'#' | b':' | b'[' | b' ' | b'\t' | b'>'))
        .unwrap_or(s.len());
    let tag = &s[..end];
    eq_ci(tag, b"html")
}

/// `font-size` 是否应该按标题字号（2 倍）画。
///
/// 很多现代站点不用 `<h1>`，而是 `<div class="text-4xl">`；把 24px 以上的
/// 字号抬成 big，视觉层级才不会全塌成正文大小。`rem`/`em` 按 16px 根字号
/// 估算；不认识的值返回 None，保留外层判定。
pub fn font_size_big(val: &[u8]) -> Option<bool> {
    let v = trim(val);
    if v.is_empty() {
        return None;
    }
    if eq_ci(v, b"larger") || eq_ci(v, b"x-large") || eq_ci(v, b"xx-large")
        || eq_ci(v, b"xxx-large")
    {
        return Some(true);
    }
    if eq_ci(v, b"small") || eq_ci(v, b"x-small") || eq_ci(v, b"xx-small")
        || eq_ci(v, b"medium") || eq_ci(v, b"smaller")
    {
        return Some(false);
    }
    let mut i = 0usize;
    while i < v.len() && (v[i].is_ascii_digit() || v[i] == b'.') {
        i += 1;
    }
    if i == 0 {
        return None;
    }
    let unit = &v[i..];
    let dot = v[..i].iter().position(|c| *c == b'.').unwrap_or(i);
    let mut whole = 0i32;
    for c in &v[..dot] {
        whole = whole.saturating_mul(10).saturating_add((c - b'0') as i32);
    }
    let mut frac = 0i32;
    if dot < i {
        let mut n = 0;
        for c in v[dot + 1..i].iter().take(2) {
            frac = frac * 10 + (c - b'0') as i32;
            n += 1;
        }
        while n < 2 {
            frac *= 10;
            n += 1;
        }
    }
    let val100 = whole.saturating_mul(100).saturating_add(frac);
    /* 统一换算成百分之一 px：rem/em 按 16px 根字号，pt 按 1pt = 4/3px。 */
    let px100 = if eq_ci(unit, b"px") {
        val100
    } else if eq_ci(unit, b"rem") || eq_ci(unit, b"em") {
        val100.saturating_mul(16)
    } else if eq_ci(unit, b"pt") {
        val100.saturating_mul(4) / 3
    } else {
        return None;
    };
    Some(px100 >= 2400)
}

/// `clip: rect(0, 0, 0, 0)` / `clip-path: inset(50%)` 是 `.sr-only` 的常见
/// 隐藏手法：元素只给屏幕阅读器看，视觉上应当完全消失。浏览器没有裁剪
/// 能力，这里直接把整棵子树判成不画，否则每页开头都会多出一堆「跳到
/// 主要内容」「打开菜单」的辅助文本。
pub fn clip_hides(val: &[u8]) -> bool {
    let v = trim(val);
    if v.len() < 6 {
        return false;
    }
    let low_start = |pre: &[u8]| -> bool {
        v.len() >= pre.len() && eq_ci(&v[..pre.len()], pre)
    };
    if low_start(b"rect(") {
        let inner = &v[5..];
        let inner = inner.strip_suffix(b")").unwrap_or(inner);
        let mut saw = false;
        let mut i = 0usize;
        while i < inner.len() {
            if inner[i].is_ascii_digit() {
                let s = i;
                while i < inner.len() && inner[i].is_ascii_digit() {
                    i += 1;
                }
                saw = true;
                if inner[s..i].iter().any(|c| *c != b'0') {
                    return false;
                }
            } else {
                i += 1;
            }
        }
        return saw;
    }
    if low_start(b"inset(") {
        let inner = &v[6..];
        let inner = inner.strip_suffix(b")").unwrap_or(inner);
        let first = trim(inner.split(|c| *c == b',' || is_ws(*c)).next().unwrap_or(&[]));
        if let Some(pre) = first.strip_suffix(b"%") {
            if let Ok(n) = core::str::from_utf8(pre).unwrap_or("").parse::<i32>() {
                return n >= 50;
            }
        }
    }
    false
}

/// 解 CSS 标识符里的反斜杠转义（Tailwind 的 `.hover\:bg-blue-500`、
/// `.\32 xl\:block` 里的 `\:` 等）。解不下（输出不够）返回 None。
pub fn css_unescape(src: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;
    let mut n = 0usize;
    while i < src.len() {
        let mut c = src[i];
        if c == b'\\' {
            i += 1;
            if i >= src.len() {
                break;
            }
            /* 十六进制转义：1–6 位十六进制加可选一个空白。 */
            let hex0 = src[i];
            if hex0.is_ascii_hexdigit() {
                let mut v = 0u32;
                let mut k = 0usize;
                while i < src.len() && k < 6 && src[i].is_ascii_hexdigit() {
                    v = (v << 4) | (src[i] as char).to_digit(16)?;
                    i += 1;
                    k += 1;
                }
                if i < src.len() && is_ws(src[i]) {
                    i += 1;
                }
                let ch = char::from_u32(v).unwrap_or('\u{fffd}');
                let mut enc = [0u8; 4];
                let bytes = ch.encode_utf8(&mut enc).as_bytes();
                if n + bytes.len() > out.len() {
                    return None;
                }
                out[n..n + bytes.len()].copy_from_slice(bytes);
                n += bytes.len();
                continue;
            }
            c = src[i];
        }
        if n >= out.len() {
            return None;
        }
        out[n] = c;
        n += 1;
        i += 1;
    }
    Some(n)
}
