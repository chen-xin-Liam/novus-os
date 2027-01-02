//! Novus Web: a small document browser over SYS_HTTPS.
//!
//! SYS_HTTPS (26) is the kernel's only outbound transport: it resolves the
//! host, runs a TLS 1.3/1.2 client, writes a GET and copies the raw HTTP
//! response into the caller's buffer. Everything a browser needs above that -
//! status parsing, chunked framing, HTML to text, wrapping, scrolling - lives
//! here in the application, so a broken page can never reach kernel state.
//!
//! Wrapping uses `ui::width()`, the same advance table the painter uses: the
//! face has proportional widths, so a client that guesses 6 px per cell breaks
//! lines in the wrong place, just like the terminal prompt did.

#![no_main]
#![no_std]

use novus_apps::charset;
use novus_apps::cookie::{epoch_from_local, Jar};
use novus_apps::html_entity;
use novus_apps::html_align;
use novus_apps::html_css_decl;
use novus_apps::html_break;
use novus_apps::html_list;
use novus_apps::html_ua;
use novus_apps::html_rule;
use novus_apps::html_redirect;
use novus_apps::html_tag;
use novus_apps::http_chunk::dechunk;
use novus_apps::http_head;
use novus_apps::inflate;
use novus_apps::url::{
    about_page, ascii_url, ensure_scheme, find_href, frag_matches, fragment, looks_like_address,
    norm_url, resolve_url, same_document, scheme_of, search_url, split_url, strip_prefix_ci,
    strip_scheme, trim_url_space, ABOUT_PAGE_BLANK, ABOUT_PAGE_KEYS, ABOUT_PAGE_NONE,
    ABOUT_PAGE_HELP, ABOUT_PAGE_FEEDBACK, ABOUT_PAGE_STOP, URL_MAX,
    SCHEME_NOROOM, SCHEME_UNKNOWN,
};
use novus_apps::{ipc, sinfo, sys, ui, wm};

const KEY_ENTER: u32 = wm::KEY_ENTER;
const KEY_BACK: u32 = wm::KEY_BACK;
const KEY_ESC: u32 = wm::KEY_ESC;
const KEY_UP: u32 = wm::KEY_UP;
const KEY_DOWN: u32 = wm::KEY_DOWN;
const KEY_HOME: u32 = wm::KEY_HOME;
const KEY_END: u32 = wm::KEY_END;
const KEY_F5: u32 = wm::KEY_F5;
const KEY_PGUP: u32 = wm::KEY_PGUP;
const KEY_PGDN: u32 = wm::KEY_PGDN;
const KEY_LEFT: u32 = wm::KEY_LEFT;
const KEY_RIGHT: u32 = wm::KEY_RIGHT;
const KEY_DELETE: u32 = wm::KEY_DELETE;

const DESIGN_W: i16 = 940;
const DESIGN_H: i16 = 620;

const SYS_HTTPS: u64 = 26;
const BODY_CAP: usize = 131072;
const TEXT_CAP: usize = 65536;
const MAX_LINES: usize = 3000;

/* Mirrors user_https_req_t in security/novu/novu_format.h: packed, 532 bytes,
 * the host, path and cookie NUL-terminated inside their arrays. `reserved`
 * carries NOVU_HTTP_FLAG_PLAIN for an http:// target and NOVU_HTTP_FLAG_H3
 * for an https:// target. */
#[repr(C, packed)]
struct HttpsReq {
    host: [u8; 128],
    path: [u8; 192],
    port: u16,
    method: u8,
    reserved: u8,
    range_start: u64,
    range_len: u32,
    response_cap: u32,
    /* `Cookie:` header value from the jar, "" when the host has no live
     * session. Dynamic pages (PHP's session_start(), any login) hand back a
     * session id in Set-Cookie and expect it on every later request; a client
     * that drops it is a new visitor on every page. */
    cookie: [u8; 192],
}

/* NOVU_HTTP_FLAG_PLAIN: bare TCP, no TLS, no trust anchor. */
const HTTP_FLAG_PLAIN: u8 = 0x01;
/* NOVU_HTTP_FLAG_H3: prefer HTTP/3 over QUIC for https:// requests; the
 * kernel falls back to TCP/TLS when the server or path has no QUIC. */
const HTTP_FLAG_H3: u8 = 0x02;

/* The app has one page open; keeping the buffers static keeps a 16 KB
 * response off the small user stack. */
static mut RAW: [u8; BODY_CAP] = [0; BODY_CAP];
/* Session cookies for the sites visited in this run of the app: the whole
 * jar is ~1 KB of BSS and survives navigations, which is the entire point -
 * a PHP session id handed out on the first page has to come back on the
 * second one. */
static mut JAR: Jar = Jar::new();
static mut TEXT: [u8; TEXT_CAP] = [0; TEXT_CAP];
/* Decompressed body. The wire body is at most BODY_CAP bytes, but a page can
 * inflate to far more than that; the plain text that survives strip_html is
 * what TEXT holds, so this buffer only has to hold one body, not two. */
static mut PLAIN: [u8; BODY_CAP] = [0; BODY_CAP];
/* GB2312/GBK body, transcoded to UTF-8. Chinese PHP pages (Discuz, phpBB, any
 * `header('Content-Type: text/html; charset=gb2312')`) arrive as two-byte GB
 * pairs, which are not UTF-8 at all: measured width was 0 and every glyph run
 * failed `from_utf8`, so the whole body vanished and the Chinese <title> fell
 * back to the host name. A GB pair is 2 bytes and its UTF-8 form is 3, so the
 * buffer has to be wider than the body. */
static mut DECODED: [u8; BODY_CAP * 2] = [0; BODY_CAP * 2];
static mut LINES: [(u16, u16); MAX_LINES] = [(0, 0); MAX_LINES];

/* Visited addresses, oldest first. `hpos` is the entry on screen, so a new
 * navigation truncates whatever was ahead of it - the same rule every browser
 * uses, and the reason Back is not a plain stack of every URL ever typed. */
const HIST_MAX: usize = 32;
static mut HIST_URL: [[u8; URL_MAX]; HIST_MAX] = [[0; URL_MAX]; HIST_MAX];
static mut HIST_LEN: [u16; HIST_MAX] = [0; HIST_MAX];

/* Links found while stripping the page. A span is a byte range of the text
 * buffer; the painter turns it into an accent run plus an underline, and a
 * click inside it navigates. Only the spans of the page on screen exist, so
 * both tables are reset whenever a page is loaded. */
const LINK_MAX: usize = 64;
const SPAN_MAX: usize = 512;
static mut LINK_URL: [[u8; URL_MAX]; LINK_MAX] = [[0; URL_MAX]; LINK_MAX];
static mut LINK_LEN: [u16; LINK_MAX] = [0; LINK_MAX];
static mut SPANS: [(u16, u16, u8); SPAN_MAX] = [(0, 0, 0); SPAN_MAX];
static mut NLINK: u16 = 0;
static mut NSPAN: u16 = 0;

/* In-page anchors (`id=` on any element, `<a name=…>`), each with the body
 * byte offset it sits at. This is what a fragment link scrolls to; before the
 * table existed the browser resolved "#toc" to the same document without the
 * fragment, so every table of contents re-downloaded the whole page and left
 * the reader at the top. Names are compared byte for byte against the
 * percent-decoded fragment (url::frag_matches); the first declaration of a
 * name wins, as HTML says. */
const ANCHOR_MAX: usize = 24;
const ANCHOR_NAME: usize = 40;
static mut ANCHOR_NAME_BUF: [[u8; ANCHOR_NAME]; ANCHOR_MAX] =
    [[0; ANCHOR_NAME]; ANCHOR_MAX];
static mut ANCHOR_OFF: [u16; ANCHOR_MAX] = [0; ANCHOR_MAX];
static mut ANCHOR_NLEN: [u8; ANCHOR_MAX] = [0; ANCHOR_MAX];
static mut NANCHOR: u8 = 0;
/* ---- styling / scripting state ----------------------------------------- *
 * There is no DOM tree here: the page is a flat byte buffer. Keeping one
 * style byte per text byte is enough to paint inline <style>, <link rel=
 * stylesheet> and style="" without turning the renderer into a full layout
 * engine. All of it is static - this app has no allocator and a small stack. */
const CSS_MAX: usize = 98304;
const JS_MAX: usize = 32768;
const SUB_CAP: usize = 131072;
const STYLE_CAP: usize = 128;
const RULE_CAP: usize = 1024;
const RES_MAX: usize = 64;
const ID_MAX: usize = 256;
const ID_NAME_MAX: usize = 64;
/* `class` 要比 `id` 宽：id 是一个名字，class 是一串工具类，真实页面里
 * `class="flex items-center justify-between px-4 py-2 bg-white"` 这种长度
 * 超过 64 字节很常见，截断在 64 就把尾巴上的类名整批丢掉——那正是这一批
 * 多类名支持要救的东西。32 个开元素槽各多 64 字节，一共 2 KiB。 */
const CLASS_MAX: usize = 128;
const JS_VAR_MAX: usize = 64;
const JS_VAL_MAX: usize = 256;

#[derive(Clone, Copy, PartialEq, Eq, Default)]
struct CssStyle {
    color: u32,
    bg: u32,
    bold: bool,
    /* 有没有作者规则/内联样式写过 font-weight。写了就是赋值：`font-weight:
     * 400` 必须能把 `<h1>`/`<b>` 的粗体压回常规，否则现代站点 reset 里的
     * `h1 { font-weight: normal }` 全是空话。 */
    bold_set: bool,
    underline: bool,
    /* 删除线单独一位：`text-decoration: line-through` 和 `<del>`/`<s>` 要的
     * 是穿过字腰的线，和字形底下那条下划线不是同一个位置。 */
    strike: bool,
    italic: bool,
    italic_set: bool,
    /* 水平对齐（html_align::UNSET/LEFT/CENTER/RIGHT/JUSTIFY）。对齐是块级属性，
     * 但这里没有块盒：它和执行样式一起挂在每个字节上，随开元素栈继承，
     * `wrap` 把它抄到行上，`draw` 换成像素偏移（`justify` 还摊到词间空格上，
     * 见 `line_just`）。 */
    align: u8,
    /* 2 倍字号：`<h1>` / `<h2>`。字体只有一套字模，但渲染器能按整数倍放大
     * （`nd_glyph_gray` 的 scale 参数），所以标题可以真的比正文大一倍，而
     * 不是只加粗——7 px 高的拉丁字加粗之后笔画糊在一起，标题反而更难认。 */
    big: bool,
    /* 有没有写过 font-size；大字号映射到 big，小字号要能把标题压回正文。 */
    big_set: bool,
    /* 绘制基线的竖直偏移（像素，负数是往上）：`<sup>` 抬高、`<sub>` 压低。
     * 只影响画出来的位置，字宽、行高、折行点都不变，所以上下标不会把
     * 一行文字重新排一遍；同一行里上下标与正文基线不同，看起来才像上下标。 */
    dy: i8,
    /* `display: none`：元素在但整棵子树都不画。样式随开元素栈继承，所以
     * 命中一层的子元素文字全部带上这一位，正文里一个字节都不落。此前这个
     * 属性完全不认，导航菜单、弹窗、给手机准备的另一套正文会当普通段落画
     * 进页面，读起来是一堆互不相干又重复的文字。 */
    hidden: bool,
    /* 有没有人写过 `display`。`hidden` 单独一位不够：层叠里后面的声明赢，
     * `display:none; display:block` 和 `.off{display:none} .on{display:block}`
     * 都是「前一条被后一条覆盖」，只记 `hidden |= true` 会把它们当成永久
     * 隐藏。这一位区分「没写过」和「写成了 none」。 */
    disp_set: bool,
    /* 有没有人写过 `text-decoration`。和 `disp_set` 同一个理由：层叠里
     * 后面的声明赢，`a{underline}` 加 `.plain{none}`、`<u style="text-decoration:none">`
     * 都要能去掉线；只记 `underline |= true` 就永远去不掉。这一位区分
     * 「没写过」和「写成了 none」。 */
    deco_set: bool,
    /* `visibility: hidden`：字不画，但**占位**。和 `hidden` 的区别就是这一点：
     * 提示层、`skip-link`、占位标签用它，位置要留着，页面布局不能跟着动。 */
    invisible: bool,
    /* 有没有人写过 `visibility`。写了才覆盖祖先的判定，没写就继承——CSS 里
     * `visibility` 是可继承属性，子元素写 `visible` 能从隐藏的父块里露出来。 */
    vis_set: bool,
}

#[derive(Clone, Copy)]
struct CssRule {
    sel: [u8; html_css_decl::RULE_SEL_MAX],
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

static mut CSS_SRC: [u8; CSS_MAX] = [0; CSS_MAX];
static mut CSS_LEN: usize = 0;
static mut JS_SRC: [u8; JS_MAX] = [0; JS_MAX];
static mut JS_LEN: usize = 0;
static mut SUB: [u8; SUB_CAP] = [0; SUB_CAP];
/* 外链 CSS/JS 解压后的落脚点。页面解压用的是 PLAIN/DECODED，而 load_resources
 * 跑的时候页面 body 正指着那两块缓冲，不能覆盖。 */
static mut RES_PLAIN: [u8; SUB_CAP] = [0; SUB_CAP];
/* `:root`/`html` 上的 CSS 自定义属性，供 `var()` 展开。 */
static mut CSS_VARS: novus_apps::html_css_var::CssVars =
    novus_apps::html_css_var::CssVars::new();
static mut STYLES: [CssStyle; STYLE_CAP] = [CssStyle::new(); STYLE_CAP];
static mut NSTYLE: usize = 0;
static mut STYLE: [u8; TEXT_CAP] = [0; TEXT_CAP];
static mut RULES: [CssRule; RULE_CAP] = [CssRule::new(); RULE_CAP];
static mut NRULE: usize = 0;
static mut RES_URL: [[u8; URL_MAX]; RES_MAX] = [[0; URL_MAX]; RES_MAX];
static mut RES_LEN: [u16; RES_MAX] = [0; RES_MAX];
static mut RES_KIND: [u8; RES_MAX] = [0; RES_MAX]; /* 1 = css, 2 = js */
static mut NRES: usize = 0;
static mut IDS: [DomId; ID_MAX] = [DomId::new(); ID_MAX];
static mut NID: usize = 0;
static mut JS_VARS: [JsVar; JS_VAR_MAX] = [JsVar::new(); JS_VAR_MAX];
static mut NJVAR: usize = 0;
static mut PAGE_TLEN: usize = 0;
/* 页面画布色：`body`/`html` 上写过 `background`（或 `background-color`）时
 * 记在这里，`draw()` 用它铺满地址栏与状态条之间的区域。0 = 没写过，沿用
 * 主题背景。每次装载新页面清零（见 `css_reset`）。 */
static mut PAGE_BG: u32 = 0;

impl CssStyle {
    const fn new() -> Self {
        CssStyle { color: 0, bg: 0, bold: false, bold_set: false, underline: false,
                   strike: false, italic: false, italic_set: false,
                   big: false, big_set: false, align: html_align::UNSET, dy: 0,
                   hidden: false, disp_set: false, deco_set: false, invisible: false,
                   vis_set: false }
    }
}

impl CssRule {
    const fn new() -> Self {
        CssRule { sel: [0; html_css_decl::RULE_SEL_MAX], sel_len: 0, style: CssStyle::new() }
    }
}

impl DomId {
    const fn new() -> Self {
        DomId { name: [0; ID_NAME_MAX], name_len: 0, start: 0, end: 0 }
    }
}

impl JsVar {
    const fn new() -> Self {
        JsVar { name: [0; 16], name_len: 0, val: [0; JS_VAL_MAX], val_len: 0 }
    }
}
fn hist_url(i: usize) -> &'static mut [u8; URL_MAX] {
    unsafe { &mut *core::ptr::addr_of_mut!(HIST_URL).cast::<[u8; URL_MAX]>().add(i) }
}

fn hist_len(i: usize) -> u16 {
    unsafe { *core::ptr::addr_of!(HIST_LEN).cast::<u16>().add(i) }
}

fn hist_set_len(i: usize, n: u16) {
    unsafe { *core::ptr::addr_of_mut!(HIST_LEN).cast::<u16>().add(i) = n }
}

fn res_plain() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(RES_PLAIN) as *mut u8, SUB_CAP) }
}

fn css_vars() -> &'static mut novus_apps::html_css_var::CssVars {
    unsafe { &mut *core::ptr::addr_of_mut!(CSS_VARS) }
}

fn raw() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(RAW) as *mut u8, BODY_CAP) }
}

fn sub() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(SUB) as *mut u8, SUB_CAP) }
}

fn text() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(TEXT) as *mut u8, TEXT_CAP) }
}

fn plain() -> &'static mut [u8] {
    unsafe { core::slice::from_raw_parts_mut(core::ptr::addr_of_mut!(PLAIN) as *mut u8, BODY_CAP) }
}

fn decoded() -> &'static mut [u8] {
    unsafe {
        core::slice::from_raw_parts_mut(
            core::ptr::addr_of_mut!(DECODED) as *mut u8,
            BODY_CAP * 2,
        )
    }
}

fn lines() -> &'static mut [(u16, u16); MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINES) }
}

/* 每条绘制行的左侧额外缩进（px），悬挂缩进用：列表项的正文折到第二行时，
 * 续行要和第一行的文字对齐，而不是回到第 0 列（否则一段长项目文字看起来
 * 像是列表外面另起的一段）。`<pre>` 里的长行同理，续行跟着块缩进走。
 * 0 表示顶格，绝大多数行都是 0。 */
static mut LINE_IND: [u16; MAX_LINES] = [0; MAX_LINES];

fn indents() -> &'static mut [u16; MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINE_IND) }
}

/* 这一行是 `<hr>` 的分隔线，不是文字（判定见 apps/src/html_rule.rs）。
 * 单独一张表：`lines()` 的长度字段为 0 也可能是空行（`<pre>` 里的空行），
 * 两者画法完全不同，不能共用标记。 */
static mut LINE_RULE: [u8; MAX_LINES] = [0; MAX_LINES];

fn rules() -> &'static mut [u8; MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINE_RULE) }
}

/* 这一行的水平对齐（html_align::UNSET/LEFT/CENTER/RIGHT/JUSTIFY），`wrap`
 * 从行内第一个非空格的字节样式号抄下来，`draw` 换成像素偏移（`justify` 另
 * 外按 `line_just` 摊词间空白）。0 表示左对齐，也就是绝大多数行。 */
static mut LINE_ALIGN: [u8; MAX_LINES] = [0; MAX_LINES];

fn aligns() -> &'static mut [u8; MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINE_ALIGN) }
}

/* 这一行是不是标题行（`<h1>` / `<h2>`，见 html_ua::BIG）：标题按 2 倍字号
 * 画，字的进尺也是 2 倍，折行必须用同一个倍率量宽，否则一行会顶出右边界
 * 或者只占半行。
 *
 * 行高仍然是一条 18 px 的格子：`wrap` 在每个标题行后面补一条空行，让 32 px
 * 高的字落在「自己一行 + 下一条空行」这两格里，行号到像素的映射因此保持一
 * 致——`scroll` 是行号、`visible()` 是格子数，两者都不必知道行高会变。 */
static mut LINE_BIG: [u8; MAX_LINES] = [0; MAX_LINES];

fn bigs() -> &'static mut [u8; MAX_LINES] {
    unsafe { &mut *core::ptr::addr_of_mut!(LINE_BIG) }
}

struct Page {
    url: [u8; URL_MAX],
    url_len: usize,
    /* Byte offset the next character goes to. Editing used to be append-only,
     * so one wrong letter near the front cost the whole tail of the address. */
    caret: usize,
    focused: bool,
    /* The whole address is selected: the next keystroke replaces it. */
    sel: bool,
    status: &'static str,
    detail: [u8; 64],
    detail_len: usize,
    /* 这一页的 `<base href>`（已按文档地址解析成绝对地址），0 表示没声明。
     * 相对链接要按它解析，而不是一律按 `url`。 */
    base: [u8; URL_MAX],
    base_len: usize,
    nlines: usize,
    scroll: usize,
    ok: bool,
    /* Whether an empty body should still explain itself in the body area.
     * A failed load puts the reason there, because the page is otherwise a
     * blank rectangle. `about:blank` must stay blank: its status belongs in
     * the strip at the bottom, not in the document. */
    body_msg: bool,
    hcount: usize,
    hpos: usize,
}

/* Record `p.url` as the entry being visited. Called only for a navigation the
 * user asked for (Enter, Go, a click on the page); Back and Forward replay an
 * existing entry and must not rewrite the list. */
fn remember(p: &mut Page) {
    if p.hcount > 0 && p.hpos + 1 < p.hcount {
        p.hcount = p.hpos + 1;
    }
    let mut slot = p.hcount.min(HIST_MAX - 1);

    if p.hcount >= HIST_MAX {
        /* Drop the oldest entry so the newest is always kept. */
        let mut i = 1;
        while i < HIST_MAX {
            let (src, dst) = (hist_url(i) as *mut [u8; URL_MAX], hist_url(i - 1));
            unsafe { core::ptr::copy_nonoverlapping(src, dst, 1) };
            hist_set_len(i - 1, hist_len(i));
            i += 1;
        }
        slot = HIST_MAX - 1;
        p.hcount = HIST_MAX;
    }
    let dst = hist_url(slot);
    dst[..p.url_len].copy_from_slice(&p.url[..p.url_len]);
    dst[p.url_len] = 0;
    hist_set_len(slot, p.url_len as u16);
    p.hpos = slot;
    if p.hcount <= slot {
        p.hcount = slot + 1;
    }
}

fn go_entry(w: &mut wm::Win, p: &mut Page, i: usize) {
    let n = hist_len(i) as usize;

    p.hpos = i;
    p.url_len = n;
    p.caret = n;
    p.url[..n].copy_from_slice(&hist_url(i)[..n]);
    p.url[n] = 0;
    load(w, p);
}

/* Esc throws the edit away: the field goes back to the address of the page
 * that is actually on screen, which is always the history entry being
 * visited. Without this the half-typed text stays in the bar and no longer
 * describes the page under it. */
fn restore_addr(p: &mut Page) {
    if p.hcount == 0 {
        return;
    }
    let n = hist_len(p.hpos) as usize;

    p.url_len = n;
    p.caret = n;
    p.url[..n].copy_from_slice(&hist_url(p.hpos)[..n]);
    p.url[n] = 0;
}

fn copy_str(dst: &mut [u8], s: &str) -> usize {
    let n = s.len().min(dst.len() - 1);

    dst[..n].copy_from_slice(&s.as_bytes()[..n]);
    dst[n] = 0;
    n
}

/* ---- transport --------------------------------------------------------- */

const HEX: &[u8; 16] = b"0123456789ABCDEF";

/* Bytes that cannot appear raw in a request target: controls and the space
 * (they end the line or the token), everything from 0x7F up (non-ASCII has to
 * be sent as UTF-8 percent-escapes), and the delimiters RFC 3986 2.2 reserves
 * for the URI grammar itself. '/' '?' '&' '=' ':' '@' '+' '$' ',' ';' '!' '*'
 * '(' ')' "'" are query/path syntax a server has to see, so they stay. */
fn needs_pct(b: u8) -> bool {
    b <= 0x20
        || b >= 0x7f
        || matches!(
            b,
            b'"' | b'<' | b'>' | b'\\' | b'^' | b'`' | b'{' | b'|' | b'}'
        )
}

/* 罐子的过期判定要一个绝对时刻（Unix 秒）。内核 `localtime` 给的是已经按
 * `tz_hours` 平移过的钟面，减掉偏移就是 UTC；时区偏移在 kernel/rtc.c 里本来
 * 就是整小时（RTC_TZ_MAX），所以不需要分钟。取不到钟就返回 0——罐子把 0 当
 * "这一层没有钟"，只执行 `Max-Age<=0` 这种不需要钟的删除，不会因为读不到
 * RTC 就把用户的会话当成过期全部清掉。取不到时区就按 UTC 算，同样宁可让
 * 罐子活久一点，也不把 -6 这类拒绝码当成偏移把时间推错方向。 */
fn clock_epoch() -> i64 {
    match sys::localtime() {
        Some(t) => epoch_from_local(
            t.year as i64,
            t.month as i64,
            t.day as i64,
            t.hour as i64,
            t.minute as i64,
            t.second as i64,
            sys::tz_hours().unwrap_or(0),
        )
        .unwrap_or(0),
        None => 0,
    }
}

fn fetch(host: &str, path: &str, port: u16, tls: bool, out: &mut [u8]) -> i64 {
    let mut req = HttpsReq {
        host: [0; 128],
        path: [0; 192],
        port,
        method: 0, /* NOVU_HTTP_GET */
        reserved: if tls { HTTP_FLAG_H3 } else { HTTP_FLAG_PLAIN },
        range_start: 0,
        range_len: 0,
        response_cap: out.len() as u32,
        cookie: [0; 192],
    };

    /* Cookies for this host, if a previous page set any. 191 bytes kept free
     * of the NUL so the kernel-side copy always finds a terminator. The jar
     * needs "now" to decide which of them have expired (a logout answers with
     * `Max-Age=0`, a session ticket carries an `Expires`), and pruning first
     * keeps 8 slots from staying occupied by dead entries. */
    {
        let jar = unsafe { &mut *core::ptr::addr_of_mut!(JAR) };
        jar.now = clock_epoch();
        /* Secure cookies live on this hop's scheme: over plain http they are
         * neither stored (store() refuses) nor sent (header() skips them), so
         * an https session never leaks into a plaintext request. */
        jar.over_tls = tls;
        jar.prune();
        let n = jar.header(host.as_bytes(), path.as_bytes(), &mut req.cookie[..191]);
        req.cookie[n] = 0;
        if n > 0 {
            sys::write(b"[APP] http cookie\n");
        }
    }

    /* RFC 3986 3.3: the path may be empty and the query is the part that starts
     * with '?'. "http://host?q=1" therefore has an empty path and a query, and
     * split_url() hands it over as "?q=1". The request line needs an absolute
     * path, so the query is put behind the root: "GET /?q=1 HTTP/1.1". Without
     * the slash the line was "GET ?q=1 HTTP/1.1", which no server accepts. */
    let add_slash = !path.starts_with('/');
    let mut enc = [0u8; 192];
    let mut o = 0usize;

    if add_slash {
        enc[0] = b'/';
        o = 1;
    }
    /* RFC 3986 3.3: the request target is a URI path, not free text. A space in
     * it ends the request line early ("GET /a b.txt HTTP/1.1" tells the server
     * the version is "b.txt"), and any byte above 0x7E is not allowed in a URI
     * at all, so it has to travel percent-encoded. Typing "http://h/a b.txt" or
     * following <a href="中文.html"> therefore produced a request no server can
     * parse: the reply was a 400 with an empty page and a "Done" status, which
     * reads as a broken site rather than a broken address. Encode here, at the
     * boundary where the string stops being an address the user typed and
     * becomes bytes on the wire; a literal '%' is left alone so an address that
     * is already encoded is not encoded twice. */
    for &b in path.as_bytes() {
        /* A backslash in the path is a separator for http(s) (WHATWG special
         * scheme), and url.rs already rewrote the ones it could see; anything
         * that reached here still has one (a target built outside the parser)
         * goes out as the same request the user meant, not as %5C. */
        if b == b'\\' {
            if o + 1 >= enc.len() {
                return -2;
            }
            enc[o] = b'/';
            o += 1;
        } else if needs_pct(b) {
            if o + 3 >= enc.len() {
                return -2;
            }
            enc[o] = b'%';
            enc[o + 1] = HEX[(b >> 4) as usize];
            enc[o + 2] = HEX[(b & 0x0f) as usize];
            o += 3;
        } else {
            if o + 1 >= enc.len() {
                return -2;
            }
            enc[o] = b;
            o += 1;
        }
    }

    if host.len() >= 128 || o >= 192 {
        return -2;
    }
    req.host[..host.len()].copy_from_slice(host.as_bytes());
    req.path[..o].copy_from_slice(&enc[..o]);
    /* One line per request on the app side too: the kernel's own `[HTTP]`
     * lines only exist once the request reaches the service entry, so a
     * request that dies on the way there (a lookup that failed, an inbox with
     * no room) currently leaves the console completely silent and the browser
     * showing the same generic failure as a bad certificate. The scheme is in
     * the line because that is the half that differs between a request that
     * works and one that does not. */
    sys::write(if tls {
        b"[APP] http req tls\n"
    } else {
        b"[APP] http req plain\n"
    });
    let rc = sys::call(SYS_HTTPS, &req as *const HttpsReq as u64, out.as_mut_ptr() as u64,
                       out.len() as u64, 0);
    sys::write(if rc < 0 {
        b"[APP] http req refused\n"
    } else {
        b"[APP] http req ok\n"
    });
    rc
}

/* "http://host[:port]/path" or "https://host[:port]/path" -> (host, path,
 * port, tls). A bare host is refused: the scheme decides both the default port
 * and whether a certificate is expected, so guessing it would silently pick a
 * transport the user did not ask for. */
/* Case-insensitive strip of an ASCII prefix. RFC 3986 makes the scheme
 * case-insensitive, and strip_prefix() is byte-exact: "HTTP://host/x" was
 * refused at the door with "type an http:// address", and an href written in
 * capitals was read as a relative path and resolved against the page, so the
 * click asked for "http://host/HTTP://host/x" - a path no server has. The
 * length of an ASCII prefix is a byte offset that also lands on a char
 * boundary, so slicing the &str afterwards is safe. */
/* ---- 地址栏输入的 scheme 补全 -------------------------------------------
 *
 * 补全规则本身搬到了 apps/src/url.rs 的 ensure_scheme(): 它只处理字节, 不碰
 * 窗口、网络和分配器, 所以 scripts/browser-url-selftest.rs 能直接编译那份代码,
 * 把地址栏里真会出现的输入一条条喂进去。留在这里的时候, 唯一能验证的办法是
 * 启动桌面再用鼠标敲地址, 于是 "//host/path" 这种也就一直没人试过。
 */

/* A redirect chain is normal on the web (a bare name to a canonical path, an
 * http URL to its https twin), but it must end: a server that points the page
 * at itself would otherwise keep the browser inside one call forever. */
const MAX_REDIRECTS: usize = 4;

/* `Refresh: 0; url=…` / `<meta http-equiv=refresh>` is the other way a page
 * moves you, and the one PHP's `header('Refresh: …')` uses: the response is a
 * plain 200 whose body says "正在跳转…" and carries no link at all, so a browser
 * that ignores it parks the user on a dead stub. The chain is followed by
 * re-entering the loader; the budget is per user navigation, so a page that
 * refreshes to itself reports instead of spinning. */
const MAX_REFRESH: u8 = 3;
static mut AUTO_DEPTH: u8 = 0;

fn trim_blanks(s: &[u8]) -> &[u8] {
    let mut a = 0;
    let mut b = s.len();

    while a < b && (s[a] == b' ' || s[a] == b'\t') {
        a += 1;
    }
    while b > a && (s[b - 1] == b' ' || s[b - 1] == b'\t' || s[b - 1] == b'\r') {
        b -= 1;
    }
    &s[a..b]
}

/* Head framing and header lookup live in novus_apps::http_head so the host
 * regression test can drive the exact same code. Three places used to search
 * for `\r\n\r\n` on their own (status/body offset, header values, Set-Cookie),
 * and none of them had a host test - the `Location:` colon bug was found by
 * browsing. The module also accepts a head terminated by bare LF, which RFC
 * 9112 §2.2 allows a recipient to do: one server that sends `\n` used to make
 * every page answer "响应不是 HTTP". */

fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() { c + 32 } else { c }
}

fn starts_ci(hay: &[u8], needle: &[u8]) -> bool {
    hay.len() >= needle.len()
        && hay.iter().zip(needle.iter()).all(|(a, b)| lower(*a) == lower(*b))
}

fn trim_cr(l: &[u8]) -> &[u8] {
    if l.last() == Some(&b'\r') { &l[..l.len() - 1] } else { l }
}

fn contains_ci(hay: &[u8], needle: &[u8]) -> bool {
    let mut i = 0;

    while i + needle.len() <= hay.len() {
        if starts_ci(&hay[i..], needle) {
            return true;
        }
        i += 1;
    }
    false
}

/* Chunked framing lives in novus_apps::http_chunk so the host regression test
 * can drive the exact same code: every chunk used to lose its first data byte
 * (and every chunk with an extension decoded from inside the extension), which
 * turned any Transfer-Encoding: chunked page into garbage. */

/* ---- CSS --------------------------------------------------------------- */

fn eq_ci(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(x, y)| lower(*x) == lower(*y))
}

fn trim_ws(mut s: &[u8]) -> &[u8] {
    while s.first().is_some_and(|c| c.is_ascii_whitespace()) { s = &s[1..]; }
    while s.last().is_some_and(|c| c.is_ascii_whitespace()) { s = &s[..s.len() - 1]; }
    s
}

/* 颜色值是 `html_css_color` 的事：颜色名表、`#rgb`/`#rrggbbaa`、`rgb()`、
 * `hsl()`、`transparent` 都在那边。这里只留一个入口，`apply_decl()` 与
 * 行内 style 都走它。以前这里的 `match` 只认 21 个名字、只认 3/6 位十六进制，
 * 别的写法一律返回 `None`，整条 `color:`/`background-color:` 被静默丢掉。 */
fn parse_color(v: &[u8]) -> Option<u32> {
    novus_apps::html_css_color::parse(v)
}

fn apply_decl(st: &mut CssStyle, decl: &[u8]) {
    /* 拆法（找冒号、两边去空白、空属性名丢掉）在 html_css_decl 里，宿主机
     * 用例驱动的是同一份代码；这里只按属性名分派。 */
    let Some((prop, raw)) = html_css_decl::split_decl(decl) else { return };
    if html_css_decl::is_custom_prop(prop) {
        return; /* 自定义属性由 parse_css 收进 CSS_VARS */
    }
    let val0 = html_css_decl::value(raw);
    /* `var(--x)` 先按 :root 变量表展开；解析不出来（变量缺失且无 fallback）
     * 的声明整条作废，与真浏览器一样不影响同名属性的前一条值。 */
    let mut vbuf = [0u8; 384];
    let val: &[u8] = if novus_apps::html_css_var::has_var(val0) {
        match css_vars().expand(val0, &mut vbuf) {
            Some(n) => &vbuf[..n],
            None => return,
        }
    } else {
        val0
    };
    if eq_ci(prop, b"color") {
        if let Some(c) = parse_color(val) { st.color = c; }
    } else if eq_ci(prop, b"background-color") {
        if let Some(c) = parse_color(val) { st.bg = c; }
    } else if eq_ci(prop, b"background") {
        /* 简写里常混着图片/重复方式：`#fff url(...) no-repeat` 整串不是
         * 颜色，但提取顶层第一个颜色记号就能拿到页面底色。 */
        if let Some(c) = novus_apps::html_css_color::parse_shorthand(val) {
            st.bg = c;
        }
    } else if eq_ci(prop, b"font-weight") {
        st.bold = html_css_decl::is_bold(val);
        st.bold_set = true;
    } else if eq_ci(prop, b"font-style") {
        st.italic = html_css_decl::is_italic(val);
        st.italic_set = true;
    } else if eq_ci(prop, b"font-size") {
        /* 现代站点常拿 div+text-4xl 做标题；24px 以上按标题字号画。 */
        if let Some(b) = html_css_decl::font_size_big(val) {
            st.big = b;
            st.big_set = true;
        }
    } else if eq_ci(prop, b"text-decoration") || eq_ci(prop, b"text-decoration-line") {
        let (u, k) = html_css_decl::decoration(val);
        st.underline = u;
        st.strike = k;
        st.deco_set = true;
    } else if eq_ci(prop, b"text-align") || eq_ci(prop, b"-webkit-text-align") {
        st.align = html_align::over(st.align, html_align::of_value(val));
    } else if eq_ci(prop, b"display") {
        /* 没有盒模型：block/inline/flex/grid 都落到同一套流式正文，唯一能
         * 改变结果的是 none。写成赋值，后面的 display:block 能救回前面。 */
        st.hidden = html_css_decl::is_none_value(val);
        st.disp_set = true;
    } else if eq_ci(prop, b"visibility") {
        if let Some(v) = html_css_decl::visibility_value(val) {
            st.invisible = v;
            st.vis_set = true;
        }
    } else if eq_ci(prop, b"clip") || eq_ci(prop, b"clip-path") {
        /* `.sr-only`：只在屏幕阅读器里存在的辅助文字不要画到正文里。 */
        if html_css_decl::clip_hides(val) {
            st.hidden = true;
            st.disp_set = true;
        }
    } else if eq_ci(prop, b"content-visibility") {
        if eq_ci(val, b"hidden") {
            st.hidden = true;
            st.disp_set = true;
        }
    } else if eq_ci(prop, b"opacity") {
        /* 不动画也不合成；opacity:0 的元素是视觉隐藏（菜单淡出、占位
         * 遮罩），保留它会把隐藏层的文字全部漏出来。 */
        if val == b"0" || val == b"0.0" || val == b"0%" {
            st.hidden = true;
            st.disp_set = true;
        }
    }
}

fn css_reset() {
    unsafe {
        *core::ptr::addr_of_mut!(CSS_LEN) = 0;
        *core::ptr::addr_of_mut!(JS_LEN) = 0;
        *core::ptr::addr_of_mut!(NSTYLE) = 1;
        *core::ptr::addr_of_mut!(NRULE) = 0;
        *core::ptr::addr_of_mut!(NRES) = 0;
        *core::ptr::addr_of_mut!(NID) = 0;
        *core::ptr::addr_of_mut!(NJVAR) = 0;
        *core::ptr::addr_of_mut!(PAGE_TLEN) = 0;
        *core::ptr::addr_of_mut!(PAGE_BG) = 0;
        css_vars().clear();
        STYLES[0] = CssStyle::new();
    }
}

fn css_append(src: &[u8]) {
    unsafe {
        let n = *core::ptr::addr_of!(CSS_LEN);
        let take = src.len().min(CSS_MAX - n);
        CSS_SRC[n..n + take].copy_from_slice(&src[..take]);
        *core::ptr::addr_of_mut!(CSS_LEN) = n + take;
    }
}

fn js_append(src: &[u8]) {
    unsafe {
        let n = *core::ptr::addr_of!(JS_LEN);
        let take = src.len().min(JS_MAX - n);
        JS_SRC[n..n + take].copy_from_slice(&src[..take]);
        *core::ptr::addr_of_mut!(JS_LEN) = n + take;
    }
}

fn res_add(url: &[u8], kind: u8) {
    unsafe {
        let i = *core::ptr::addr_of!(NRES);
        if i >= RES_MAX || url.is_empty() || url.len() >= URL_MAX { return; }
        RES_URL[i][..url.len()].copy_from_slice(url);
        RES_LEN[i] = url.len() as u16;
        RES_KIND[i] = kind;
        *core::ptr::addr_of_mut!(NRES) = i + 1;
    }
}

/* ---- 现代 CSS 解析 ----------------------------------------------------- *
 * 以前的 parse_css 只认「选择器 { 声明 }」这一种结构：遇到 @media /
 * @supports / @layer / @keyframes 时，它会把 at-rule 当成选择器、把内层
 * 规则的第一个 '}' 当成本块的结尾，内层样式全部丢失，外层剩下的 '}' 还要
 * 继续干扰后面的规则。现代站点几乎每个样式表都有 @media，于是整页的配色
 * 和布局规则被吞掉一大半。下面这版按 CSS 语法做有界递归：字符串、括号、
 * 嵌套花括号都配对跳过；@media 用 html_css_media 的视口求值决定是否解析
 * 内层，@supports/@layer/@container/@scope 当作支持并继续解析，其余带块的
 * at-rule（@keyframes/@font-face/@page/@property/@counter-style）整块跳过。
 * 先跑一遍 vars_only 收集 :root 的 --x，再跑一遍生成规则，保证靠后的
 * :root 也能给前面的规则用。 */

fn css_skip_ws(src: &[u8], mut i: usize) -> usize {
    while i < src.len() {
        if html_css_decl::is_ws(src[i]) {
            i += 1;
        } else if i + 1 < src.len() && src[i] == b'/' && src[i + 1] == b'*' {
            i += 2;
            while i + 1 < src.len() && !(src[i] == b'*' && src[i + 1] == b'/') {
                i += 1;
            }
            i = if i + 1 < src.len() { i + 2 } else { src.len() };
        } else {
            break;
        }
    }
    i
}

/* 从 from 开始找顶层的 '{' / ';' / '}'，返回 (位置, 遇到终止符)；字符串和
 * 括号（url(...)、属性选择器 [...]、媒体查询）里的这些字符不算。 */
fn css_scan_prelude(src: &[u8], from: usize) -> (usize, u8) {
    let mut i = from;
    let mut quote = 0u8;
    let mut paren = 0i32;
    let mut bracket = 0i32;
    while i < src.len() {
        let c = src[i];
        if quote != 0 {
            if c == b'\\' && i + 1 < src.len() {
                i += 2;
                continue;
            }
            if c == quote {
                quote = 0;
            }
            i += 1;
            continue;
        }
        if i + 1 < src.len() && c == b'/' && src[i + 1] == b'*' {
            i += 2;
            while i + 1 < src.len() && !(src[i] == b'*' && src[i + 1] == b'/') {
                i += 1;
            }
            i = if i + 1 < src.len() { i + 2 } else { src.len() };
            continue;
        }
        match c {
            b'"' | b'\'' => quote = c,
            b'(' => paren += 1,
            b')' => if paren > 0 { paren -= 1; },
            b'[' => bracket += 1,
            b']' => if bracket > 0 { bracket -= 1; },
            b'{' | b';' | b'}' if paren == 0 && bracket == 0 => return (i, c),
            _ => {}
        }
        i += 1;
    }
    (src.len(), 0)
}

/* 从 open（指向 '{'）开始找配对 '}'，返回 (结束位置, 是否闭合)。没有闭合
 * 时结束位置是 src.len()；花括号内容怎样写坏都不会让解析器越过它把后面的
 * 规则吞掉或无限循环。 */
fn css_block_end(src: &[u8], open: usize) -> (usize, bool) {
    let mut i = open + 1;
    let mut depth = 1i32;
    let mut quote = 0u8;
    while i < src.len() {
        let c = src[i];
        if quote != 0 {
            if c == b'\\' && i + 1 < src.len() {
                i += 2;
                continue;
            }
            if c == quote {
                quote = 0;
            }
            i += 1;
            continue;
        }
        if i + 1 < src.len() && c == b'/' && src[i + 1] == b'*' {
            i += 2;
            while i + 1 < src.len() && !(src[i] == b'*' && src[i + 1] == b'/') {
                i += 1;
            }
            i = if i + 1 < src.len() { i + 2 } else { src.len() };
            continue;
        }
        match c {
            b'"' | b'\'' => quote = c,
            b'{' => depth += 1,
            b'}' => {
                depth -= 1;
                if depth == 0 {
                    return (i, true);
                }
            }
            _ => {}
        }
        i += 1;
    }
    (src.len(), false)
}

fn css_parse_block(src: &[u8], depth: usize, vars_only: bool) {
    if depth > 8 {
        return;
    }
    let mut i = 0usize;
    while i < src.len() {
        i = css_skip_ws(src, i);
        if i >= src.len() {
            break;
        }
        if src[i] == b'}' || src[i] == b';' {
            i += 1;
            continue;
        }
        let (j, term) = css_scan_prelude(src, i);
        if term == 0 {
            break; /* 尾部没有块的残片（如 @import 没有分号） */
        }
        if term == b';' {
            i = j + 1;
            continue;
        }
        if term == b'}' {
            i = j + 1;
            continue;
        }
        let (end, closed) = css_block_end(src, j);
        let block = &src[j + 1..end];
        let pre = html_css_decl::trim(&src[i..j]);
        let next = if closed { end + 1 } else { src.len() };
        if pre.is_empty() {
            i = next;
            continue;
        }
        if pre[0] == b'@' {
            css_handle_at(pre, block, depth, vars_only);
        } else if !vars_only {
            css_add_rule(pre, block);
        } else {
            css_collect_vars(pre, block);
        }
        i = next;
    }
}

fn css_at_name(pre: &[u8]) -> (&[u8], &[u8]) {
    let mut i = 1usize;
    while i < pre.len() && (pre[i].is_ascii_alphanumeric() || pre[i] == b'-' || pre[i] == b'_') {
        i += 1;
    }
    (&pre[1..i], &pre[i..])
}

fn css_handle_at(pre: &[u8], block: &[u8], depth: usize, vars_only: bool) {
    let (name, rest) = css_at_name(pre);
    if eq_ci(name, b"media") {
        let q = html_css_decl::trim(rest);
        if novus_apps::html_css_media::matches(
            q, novus_apps::html_css_media::VIEWPORT_W, novus_apps::html_css_media::VIEWPORT_H)
        {
            css_parse_block(block, depth + 1, vars_only);
        }
    } else if eq_ci(name, b"supports")
        || eq_ci(name, b"layer")
        || eq_ci(name, b"container")
        || eq_ci(name, b"scope")
        || eq_ci(name, b"starting-style")
    {
        css_parse_block(block, depth + 1, vars_only);
    }
    /* @keyframes / @font-face / @page / @property / @counter-style / 未知块：
     * 对正文流没有可执行的意义，整块跳过。 */
}

/* 按顶层逗号拆选择器列表：`:is(.a, .b)` 里的逗号属于伪类参数，不能拆开。 */
fn css_each_selector<F: FnMut(&[u8])>(selectors: &[u8], mut f: F) {
    let mut start = 0usize;
    let mut i = 0usize;
    let mut paren = 0i32;
    let mut bracket = 0i32;
    let mut quote = 0u8;
    while i <= selectors.len() {
        let c = if i < selectors.len() { selectors[i] } else { b',' };
        if quote != 0 {
            if c == b'\\' && i + 1 < selectors.len() {
                i += 2;
                continue;
            }
            if c == quote {
                quote = 0;
            }
        } else {
            match c {
                b'"' | b'\'' => quote = c,
                b'(' => paren += 1,
                b')' => if paren > 0 { paren -= 1; },
                b'[' => bracket += 1,
                b']' => if bracket > 0 { bracket -= 1; },
                b',' if paren == 0 && bracket == 0 => {
                    let s = html_css_decl::trim(&selectors[start..i.min(selectors.len())]);
                    if !s.is_empty() {
                        f(s);
                    }
                    start = i + 1;
                }
                _ => {}
            }
        }
        i += 1;
    }
}

fn css_selectors_root(selectors: &[u8]) -> bool {
    let mut found = false;
    css_each_selector(selectors, |s| {
        if html_css_decl::root_selector(s) {
            found = true;
        }
    });
    found
}

fn css_collect_vars(selectors: &[u8], block: &[u8]) {
    if !css_selectors_root(selectors) {
        return;
    }
    css_each_decl(block, |decl| {
        if let Some((prop, raw)) = html_css_decl::split_decl(decl) {
            if html_css_decl::is_custom_prop(prop) {
                css_vars().set(prop, html_css_decl::value(raw));
            }
        }
    });
}

fn css_add_rule(selectors: &[u8], block: &[u8]) {
    let mut st = CssStyle::new();
    let mut any = false;
    css_each_decl(block, |decl| {
        let Some((prop, _)) = html_css_decl::split_decl(decl) else { return };
        if html_css_decl::is_custom_prop(prop) {
            return; /* 已经由第一遍 vars_only 收集 */
        }
        apply_decl(&mut st, decl);
        any = true;
    });
    if !any {
        return;
    }
    css_each_selector(selectors, |sel| {
        /* 长度与记号数都按规则表自己的容量判（`RULE_SEL_MAX` /
         * `RULE_SEL_TOKENS`）。 */
        if !html_css_decl::sel_fits(sel) {
            return;
        }
        unsafe {
            let n = *core::ptr::addr_of!(NRULE);
            if n >= RULE_CAP {
                return;
            }
            let r = &mut *core::ptr::addr_of_mut!(RULES).cast::<CssRule>().add(n);
            for (d, s) in r.sel.iter_mut().zip(sel.iter()) {
                *d = lower(*s);
            }
            r.sel_len = sel.len() as u8;
            r.style = st;
            *core::ptr::addr_of_mut!(NRULE) = n + 1;
        }
    });
}

/* 逐条切出规则块里的顶层声明；嵌套规则（CSS nesting 的 `&:hover { ... }`）
 * 整段跳过，不会把里面的 `color:red` 当成外层元素的声明。 */
fn css_each_decl<F: FnMut(&[u8])>(block: &[u8], mut f: F) {
    let mut i = 0usize;
    let mut start = 0usize;
    let mut quote = 0u8;
    let mut paren = 0i32;
    let mut bracket = 0i32;
    while i < block.len() {
        let c = block[i];
        if quote != 0 {
            if c == b'\\' && i + 1 < block.len() {
                i += 2;
                continue;
            }
            if c == quote {
                quote = 0;
            }
            i += 1;
            continue;
        }
        match c {
            b'"' | b'\'' => quote = c,
            b'(' => paren += 1,
            b')' => if paren > 0 { paren -= 1; },
            b'[' => bracket += 1,
            b']' => if bracket > 0 { bracket -= 1; },
            b'{' if paren == 0 && bracket == 0 => {
                /* 嵌套规则：跳到配对 '}'，连同它前面的选择器一起丢掉。 */
                let (end, closed) = css_block_end(block, i);
                i = if closed { end + 1 } else { block.len() };
                start = i;
                continue;
            }
            b';' if paren == 0 && bracket == 0 => {
                let d = html_css_decl::trim(&block[start..i]);
                if !d.is_empty() {
                    f(d);
                }
                i += 1;
                start = i;
                continue;
            }
            _ => {}
        }
        i += 1;
    }
    let d = html_css_decl::trim(&block[start.min(block.len())..]);
    if !d.is_empty() {
        f(d);
    }
}

fn parse_css(src: &[u8]) {
    /* 第一遍只收 :root/html 的 --x，第二遍再生成规则（var() 展开时变量已
     * 全部就位，与样式表里 :root 写在后面也兼容）。 */
    css_parse_block(src, 0, true);
    css_parse_block(src, 0, false);
}

fn intern_style(st: CssStyle) -> u8 {
    unsafe {
        let n = *core::ptr::addr_of!(NSTYLE);
        for i in 0..n {
            if STYLES[i] == st { return i as u8; }
        }
        if n >= STYLE_CAP { return 0; }
        STYLES[n] = st;
        *core::ptr::addr_of_mut!(NSTYLE) = n + 1;
        n as u8
    }
}

fn style_at(off: usize) -> u8 {
    let n = unsafe { *core::ptr::addr_of!(PAGE_TLEN) };
    if off >= n { 0 } else { unsafe { STYLE[off] } }
}

fn style_of(idx: u8) -> CssStyle {
    unsafe { STYLES[(idx as usize).min(STYLE_CAP - 1)] }
}

/* One simple selector token: *, tag, .class, #id or tag.class#id. Return
 * true when the innermost element in OPEN matches this token. */
fn simple_match(sel: &[u8], tag: &[u8], class: &[u8], id: &[u8]) -> bool {
    simple_match_depth(sel, tag, class, id, 0)
}

/* 复合选择器匹配。除了 tag/.class/#id 之外还处理现代 CSS 离不开的几样：
 *   - 反斜杠转义（Tailwind 的 `.hover\:bg-blue-500`、`.md\:flex`）；
 *   - `:root` / `:link` / `:any-link`；
 *   - `:not(...)` / `:is(...)` / `:where(...)` 的简单内层列表；
 * `:hover`/`:focus`/`:active`/`:first-child` 这类状态/结构伪类在没有
 * 交互状态和完整 DOM 树时一律不命中，避免把悬停样式当成默认样式。 */
fn simple_match_depth(sel: &[u8], tag: &[u8], class: &[u8], id: &[u8], depth: usize) -> bool {
    if depth > 4 {
        return false;
    }
    if sel.is_empty() || sel == b"*" {
        return true;
    }
    let mut i = 0usize;
    let mut tag_seen = false;
    while i < sel.len() {
        let c = sel[i];
        if c == b'.' || c == b'#' {
            i += 1;
            let start = i;
            while i < sel.len() {
                let x = sel[i];
                if x == b'\\' && i + 1 < sel.len() {
                    i += 2;
                    continue;
                }
                if x == b'.' || x == b'#' || x == b':' || x == b'[' {
                    break;
                }
                i += 1;
            }
            let mut buf = [0u8; 96];
            let Some(n) = html_css_decl::css_unescape(&sel[start..i], &mut buf) else {
                return false;
            };
            if c == b'.' {
                if !html_css_decl::class_has(class, &buf[..n]) {
                    return false;
                }
            } else if !eq_ci(id, &buf[..n]) {
                return false;
            }
        } else if c == b':' {
            i += 1;
            let start = i;
            while i < sel.len()
                && (sel[i].is_ascii_alphanumeric() || sel[i] == b'-' || sel[i] == b'_')
            {
                i += 1;
            }
            let pname = &sel[start..i];
            let mut arg: Option<&[u8]> = None;
            if i < sel.len() && sel[i] == b'(' {
                let astart = i + 1;
                let mut d = 1i32;
                i += 1;
                while i < sel.len() && d > 0 {
                    if sel[i] == b'(' {
                        d += 1;
                    } else if sel[i] == b')' {
                        d -= 1;
                        if d == 0 {
                            break;
                        }
                    }
                    i += 1;
                }
                if d != 0 || i >= sel.len() {
                    return false;
                }
                arg = Some(&sel[astart..i]);
                i += 1;
            }
            if eq_ci(pname, b"root") {
                if !eq_ci(tag, b"html") {
                    return false;
                }
            } else if eq_ci(pname, b"link")
                || eq_ci(pname, b"any-link")
                || eq_ci(pname, b"visited")
            {
                if !eq_ci(tag, b"a") {
                    return false;
                }
            } else if eq_ci(pname, b"not") {
                let Some(a) = arg else { return false };
                for part in a.split(|x| *x == b',') {
                    let p = html_css_decl::trim(part);
                    if !p.is_empty() && simple_match_depth(p, tag, class, id, depth + 1) {
                        return false;
                    }
                }
            } else if eq_ci(pname, b"is") || eq_ci(pname, b"where") {
                let Some(a) = arg else { return false };
                let mut ok = false;
                for part in a.split(|x| *x == b',') {
                    let p = html_css_decl::trim(part);
                    if !p.is_empty() && simple_match_depth(p, tag, class, id, depth + 1) {
                        ok = true;
                        break;
                    }
                }
                if !ok {
                    return false;
                }
            } else {
                return false;
            }
        } else if c == b'[' {
            /* 没有通用属性选择器（OpenEl 只存 class/id）；`[hidden]` 等已由
             * hidden 属性自己的判定处理，其余属性规则不命中。 */
            return false;
        } else if !tag_seen {
            tag_seen = true;
            let start = i;
            while i < sel.len() {
                let x = sel[i];
                if x == b'\\' && i + 1 < sel.len() {
                    i += 2;
                    continue;
                }
                if x == b'.' || x == b'#' || x == b':' || x == b'[' {
                    break;
                }
                i += 1;
            }
            let raw = &sel[start..i];
            if raw == b"*" {
                continue;
            }
            let mut buf = [0u8; 32];
            let Some(n) = html_css_decl::css_unescape(raw, &mut buf) else {
                return false;
            };
            if !eq_ci(tag, &buf[..n]) {
                return false;
            }
        } else {
            return false;
        }
    }
    true
}

/* Split a full selector into tokens + combinators. Tokens are selector ids
 * (tag.class#id), combinators are either b'>' (child) or b' ' (descendant).
 * Walks left-to-right producing: (token_borrow, combinator_before). A selector
 * like "div.container > p span" yields
 *   [("div.container", None), ("p", Some('>')), ("span", Some(' '))].
 * Descendant combinators are runs of ASCII whitespace between two non-space
 * characters. */
#[derive(Clone, Copy)]
struct SelToken<'a> {
    tok: &'a [u8],
    prev: u8,    /* 0 = root, 1 = ' ' descendant, 2 = '>' child */
}

fn split_selector<'a>(sel: &'a [u8], out: &mut [SelToken<'a>], max: usize) -> usize {
    let mut toks: [SelToken<'a>; 16] = [SelToken { tok: b"", prev: 0 }; 16];
    let mut n = 0usize;
    let mut i = 0usize;
    let mut pending_combinator: u8 = 0;
    while i < sel.len() && n < 16 {
        while i < sel.len() && sel[i].is_ascii_whitespace() { i += 1; }
        if i >= sel.len() { break; }
        let tok_start = i;
        let mut paren = 0i32;
        let mut bracket = 0i32;
        let mut quote = 0u8;
        while i < sel.len() {
            let c = sel[i];
            if quote != 0 {
                if c == b'\\' && i + 1 < sel.len() {
                    i += 2;
                    continue;
                }
                if c == quote { quote = 0; }
                i += 1;
                continue;
            }
            match c {
                b'"' | b'\'' => quote = c,
                b'(' => paren += 1,
                b')' => if paren > 0 { paren -= 1; },
                b'[' => bracket += 1,
                b']' => if bracket > 0 { bracket -= 1; },
                _ => {}
            }
            if paren == 0 && bracket == 0 && quote == 0
                && (c.is_ascii_whitespace() || c == b'>') {
                break;
            }
            if c == b'\\' && i + 1 < sel.len() {
                i += 2;
                continue;
            }
            i += 1;
        }
        let tok = &sel[tok_start..i];
        if !tok.is_empty() {
            toks[n] = SelToken { tok, prev: pending_combinator };
            n += 1;
        }
        if i < sel.len() {
            while i < sel.len() && sel[i].is_ascii_whitespace() { i += 1; }
            if i < sel.len() && sel[i] == b'>' {
                pending_combinator = 2;
                i += 1;
                while i < sel.len() && sel[i].is_ascii_whitespace() { i += 1; }
            } else {
                pending_combinator = 1;
            }
        } else {
            pending_combinator = 0;
        }
    }
    if n == 0 { return 0; }
    for k in 0..n {
        out[k] = SelToken {
            tok: toks[n - 1 - k].tok,
            prev: if k == 0 { 0 } else { toks[n - k].prev },
        };
    }
    n.min(max)
}

/* Full selector matching: walk OPEN bottom-up against split tokens. Token 0
 * is the rightmost token (closest to the current element), which OPEN[depth-1]
 * is the current element; subsequent tokens walk ancestors. The combinator
 * between token[k] and token[k-1] describes how those two relate in the OPEN
 * stack. */
fn selector_match(sel: &[u8]) -> bool {
    unsafe {
        let depth = *core::ptr::addr_of!(NOPEN);
        if depth == 0 { return false; }
        selector_match_at(sel, depth - 1)
    }
}

/* The same match, but against an arbitrary element of the open stack instead
 * of the innermost one. `display:none` has to be able to ask "is the div I am
 * inside hidden?", and at that moment the div is an ancestor, not the current
 * element: `selector_match` would only ever look at the innermost tag and
 * would then report `.gone { display:none }` as unmatched for every child of
 * the hidden block. `cur` is the index in OPEN that plays the role of "the
 * element this selector targets"; ancestors are OPEN[0..cur]. */
fn selector_match_at(sel: &[u8], cur: usize) -> bool {
    unsafe {
        let depth = *core::ptr::addr_of!(NOPEN);
        if depth == 0 || cur >= depth {
            /* Nothing is open yet - only universal selectors match an empty
             * DOM tree. */
            return depth == 0 && (sel == b"*" || sel.is_empty());
        }
        let mut tokens: [SelToken; 16] = [SelToken { tok: b"", prev: 0 }; 16];
        let n = split_selector(sel, &mut tokens, 16);
        if n == 0 { return false; }

        /* Token 0 matches the element we are asking about. */
        let last = cur;
        let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(last);
        if !simple_match(tokens[0].tok, &e.tag[..e.tag_len as usize],
                         &e.class[..e.class_len as usize],
                         &e.id[..e.id_len as usize]) {
            return false;
        }
        if n == 1 { return true; }

        /* Walk ancestor tokens 1..n-1. A descendant combinator (prev == 1) can
         * match any ancestor above us. A child combinator (prev == 2) must be
         * exactly the next ancestor up. */
        let mut idx = last;
        for k in 1..n {
            let tok = tokens[k].tok;
            let prev = tokens[k].prev;
            if prev == 2 {
                /* Child: exactly the ancestor at idx - 1. */
                if idx == 0 { return false; }
                idx -= 1;
                let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(idx);
                if !simple_match(tok, &e.tag[..e.tag_len as usize],
                                 &e.class[..e.class_len as usize],
                                 &e.id[..e.id_len as usize]) {
                    return false;
                }
            } else {
                /* Descendant: scan ancestors above idx. */
                let mut found = false;
                while idx > 0 {
                    idx -= 1;
                    let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(idx);
                    if simple_match(tok, &e.tag[..e.tag_len as usize],
                                    &e.class[..e.class_len as usize],
                                    &e.id[..e.id_len as usize]) {
                        found = true;
                        break;
                    }
                }
                if !found { return false; }
            }
        }
        true
    }
}

/* `display:none` removes a whole subtree, not just the element it is declared
 * on: `<div class="gone"><p>text</p></div>` has the text on the `<p>`, so only
 * asking about the innermost element leaves the hidden block on screen.
 *
 * The answer is cached on the open element instead of re-derived here: the
 * parser records, right after pushing an element, whether that element's own
 * style (rules + inline, ancestors already folded in through this same flag on
 * their way down) ends up hidden. Inheriting is then one byte read, not a
 * selector walk per text run - the difference matters on a page with a hundred
 * rules and a thousand text runs. */
fn subtree_hidden() -> bool {
    unsafe {
        let depth = *core::ptr::addr_of!(NOPEN);
        if depth == 0 { return false; }
        let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 1);
        e.hidden
    }
}

/* 刚入栈的那个元素自己是不是被外层藏起来了。`effective_style()` 只在最内层
 * 元素上匹配规则，而入栈之后最内层就是新元素本身（它自己的 `hidden` 还是
 * 刚清零的初值），所以父元素的缓存位要单独并进来——继承在 CSS 里本来就是
 * 父传子，一位就够，不必再回头把整条栈的规则重跑一遍。 */
unsafe fn with_parent_hidden(base: u8) -> u8 {
    let depth = *core::ptr::addr_of!(NOPEN);
    if depth >= 2 {
        let p = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 2);
        let mut st = style_of(base);
        let mut changed = false;
        if p.hidden && !st.hidden {
            st.hidden = true;
            changed = true;
        }
        if changed {
            return intern_style(st);
        }
    }
    base
}

/* Fill one open-stack entry from the raw tag text. Shared by the parser's own
 * push and by the temporary push a void element (`<img>`, `<hr>`, `<input>`)
 * needs to have its `style` honoured. */
unsafe fn open_fill(slot: usize, name: &[u8], raw: &[u8]) {
    let e = &mut *core::ptr::addr_of_mut!(OPEN).cast::<OpenEl>().add(slot);
    let nt = name.len().min(16);
    e.tag[..nt].copy_from_slice(&name[..nt]);
    e.tag_len = nt as u8;
    let mut a = [0u8; CLASS_MAX];
    if let Some(v) = attr_value(raw, b"class", &mut a) {
        e.class[..v.min(CLASS_MAX)].copy_from_slice(&a[..v.min(CLASS_MAX)]);
        e.class_len = v.min(CLASS_MAX) as u8;
    } else { e.class_len = 0; }
    let mut b = [0u8; ID_NAME_MAX];
    if let Some(v) = attr_value(raw, b"id", &mut b) {
        e.id[..v.min(ID_NAME_MAX)].copy_from_slice(&b[..v.min(ID_NAME_MAX)]);
        e.id_len = v.min(ID_NAME_MAX) as u8;
    } else { e.id_len = 0; }
    let nr = raw.len().min(256);
    e.raw[..nr].copy_from_slice(&raw[..nr]);
    e.raw_len = nr as u16;
    e.hidden = false;
}

/* ---- HTML to text ------------------------------------------------------ */

const BLOCK_TAGS: [&[u8]; 27] = [
    b"p", b"br", b"div", b"li", b"ul", b"ol", b"tr", b"table", b"section",
    b"article", b"header", b"footer", b"nav", b"h1", b"h2", b"h3", b"h4",
    b"h5", b"h6", b"blockquote", b"pre", b"hr", b"form", b"dd", b"dt",
    b"figure", b"center",
];

fn tag_is(name: &[u8], want: &[u8]) -> bool {
    name.len() == want.len() && starts_ci(name, want)
}

/* Attribute lookup on the raw tag text (`<a class="x" href="y">`). Quoted
 * values keep spaces; an unquoted one stops at whitespace or '>'. Entity
 * decoding is deliberately shallow here: class/id/href in real pages are
 * almost always plain ASCII, and a miss still leaves the tag readable. */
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

/* 属性名必须自成一段。`attr_value` 只按子串找名字，`<td valign="middle">`
 * 里的 `align` 也会命中——那是垂直对齐，不是文字对齐，居中一整个表格单元
 * 就是错的。这里要求名字前面是空白或标签开头。 */
fn word_attr(raw: &[u8], name: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;

    while i + name.len() <= raw.len() {
        if eq_ci(&raw[i..i + name.len()], name) {
            let sep = i == 0 || raw[i - 1].is_ascii_whitespace() || raw[i - 1] == b'<';
            if sep {
                return attr_value(&raw[i..], name, out);
            }
        }
        i += 1;
    }
    None
}

fn find_close(src: &[u8], from: usize, name: &[u8]) -> usize {
    let mut i = from;
    while i + 4 < src.len() {
        if src[i] == b'<' && src[i + 1] == b'/' {
            let mut j = i + 2;
            while j < src.len() && !src[j].is_ascii_whitespace() && src[j] != b'>' { j += 1; }
            if eq_ci(&src[i + 2..j], name) { return i; }
        }
        i += 1;
    }
    src.len()
}

#[derive(Clone, Copy)]
struct OpenEl {
    tag: [u8; 16],
    tag_len: u8,
    class: [u8; CLASS_MAX],
    class_len: u8,
    id: [u8; ID_NAME_MAX],
    id_len: u8,
    raw: [u8; 256],
    raw_len: u16,
    /* 这个元素自己（或它的某个祖先）是不是 `display:none`。入栈时算一次，
     * 子元素直接从这继承——一个隐藏块里的每个文本 run 因此不必再回头把整条
     * 开元素栈的每条 CSS 规则重新匹配一遍。 */
    hidden: bool,
    /* 这个元素自己（或某个祖先）是不是 `visibility: hidden`。同样是入栈时
     * 算一次，子元素一位读出——它比 `hidden` 多一条：子元素写 `visibility:
     * visible` 就能从隐藏的父块里露出来。 */
    invisible: bool,
    /* 这个元素入栈时算出来的样式号。子元素算自己的样式时要从这里取继承
     * 属性（`color`、`font-weight`、`font-style`、`text-align`）——CSS 里
     * 这四条是继承属性，父元素写了子元素就该照着来。以前每条元素都从零
     * 开始算，`<body style="color:#eee"><p>正文</p></body>` 里的正文拿不到
     * 那个颜色，回到主题默认色。 */
    sid: u8,
}

impl OpenEl {
    const fn new() -> Self {
        OpenEl { tag: [0; 16], tag_len: 0, class: [0; CLASS_MAX], class_len: 0,
                 id: [0; ID_NAME_MAX], id_len: 0, raw: [0; 256], raw_len: 0,
                 hidden: false, invisible: false, sid: 0 }
    }
}

static mut OPEN: [OpenEl; 32] = [OpenEl::new(); 32];
static mut NOPEN: usize = 0;

fn void_tag(name: &[u8]) -> bool {
    [&b"br"[..], &b"hr"[..], &b"img"[..], &b"input"[..], &b"meta"[..],
     &b"link"[..], &b"source"[..], &b"wbr"[..]]
        .iter().any(|t| tag_is(name, t))
}

/* 上下标只挪绘制基线。字形 12 px 高、行带 18 px：抬 4 px 后上沿还在上一行
 * 字形下方，落 3 px 后下沿也没出自己这一行，相邻两行不会撞在一起。再大就
 * 会看到上一行的下伸部压到这一行的上标上，再小则和正文基线看不出区别。 */
const SUP_DY: i8 = -4;
const SUB_DY: i8 = 3;
/* `<mark>` 的缺省底色（浏览器那支荧光黄）。注意 0 在这个绘制层表示「没有
 * 底色」，所以不能拿纯黑当底色——这条限制本来就在。 */
const MARK_BG: u32 = 0xFFEB3B;

/* `ui::px()` 的取整是 `(v*scale + 500) / 1000` 向零截断：`px(-4)` 在 100%
 * 缩放下算成 `-3500/1000 = -3`，于是上标只抬 3 像素、和下标的下压正好抵消，
 * 「抬 4 看」变成「抬 3」。这里先取绝对值算像素再取负，抬多少就真的是多少。 */
fn dy_px(dy: i8) -> i16 {
    let v = dy as i16;
    if v < 0 {
        -ui::px(-v)
    } else {
        ui::px(v)
    }
}

fn effective_style(apply: bool) -> u8 {
    if !apply { return 0; }
    unsafe {
        let mut st = CssStyle::new();
        let depth = *core::ptr::addr_of!(NOPEN);
        /* 层叠顺序：缺省样式表（UA）→ 作者规则 → 行内 `style`。
         * 顺序有实际后果：`text-decoration:none` 写在样式表或行内时必须能
         * 去掉 `<u>`/`<s>` 与链接自带的下划线，UA 若压在后头就永远去不掉。 */
        /* HTML 标签自带的强调（`<b>` `<strong>` `<h1>`..`<h6>` `<th>` `<u>`
         * …）。缺省样式表一条都没有，所以这些标签以前和正文长得一模一样：
         * 标题分不出来、加粗的字没有变粗。整条开元素栈都要看，因为强调是
         * 继承的——`<h1>标题 <span>后半段</span></h1>` 里最内层是 `span`，
         * 只认栈顶就把标题的后半段丢了。 */
        let mut ua = 0u8;
        if depth > 0 {
            let base = core::ptr::addr_of!(OPEN).cast::<OpenEl>();
            for k in 0..depth.min(16) {
                let e = &*base.add(k);
                ua |= html_ua::flags(&e.tag[..e.tag_len as usize]);
            }
            if ua & html_ua::BOLD != 0 {
                st.bold = true;
            }
            if ua & html_ua::BIG != 0 {
                st.big = true;
            }
            if ua & html_ua::UNDERLINE != 0 {
                st.underline = true;
            }
            if ua & html_ua::STRIKE != 0 {
                st.strike = true;
            }
            if ua & html_ua::ITALIC != 0 {
                st.italic = true;
            }
            /* 上下标：`H<sub>2</sub>O`、`x<sup>2</sup>` 命中词
             * 以前和正文一模一样，化学式和幂次直接读错。上下标同时出现时以
             * 抬升为准（正常页面不会把一个 sup 套进另一个 sub 里）。 */
            if ua & html_ua::SUP != 0 {
                st.dy = SUP_DY;
            } else if ua & html_ua::SUB != 0 {
                st.dy = SUB_DY;
            }
        }
        let n = *core::ptr::addr_of!(NRULE);
        for ri in 0..n {
            let r = &*core::ptr::addr_of!(RULES).cast::<CssRule>().add(ri);
            let sel = &r.sel[..r.sel_len as usize];
            let matched = selector_match(sel);
            if matched {
                if r.style.color != 0 { st.color = r.style.color; }
                if r.style.bg != 0 { st.bg = r.style.bg; }
                if r.style.bold_set {
                    st.bold = r.style.bold;
                    st.bold_set = true;
                } else if r.style.bold {
                    st.bold = true;
                }
                /* 写出过 `text-decoration` 的规则是赋值，没写过的才并入：
                 * 前者让 `text-decoration:none` 能去掉外层/UA 的线。 */
                if r.style.deco_set {
                    st.underline = r.style.underline;
                    st.strike = r.style.strike;
                } else {
                    st.underline |= r.style.underline;
                    st.strike |= r.style.strike;
                }
                if r.style.italic_set {
                    st.italic = r.style.italic;
                    st.italic_set = true;
                } else if r.style.italic {
                    st.italic = true;
                }
                if r.style.big_set {
                    st.big = r.style.big;
                    st.big_set = true;
                } else if r.style.big {
                    st.big = true;
                }
                if r.style.hidden || r.style.disp_set {
                    st.hidden = r.style.hidden;
                    st.disp_set = true;
                }
                if r.style.vis_set {
                    st.invisible = r.style.invisible;
                    st.vis_set = true;
                }
                st.align = html_align::over(st.align, r.style.align);
            }
        }
        /* 作者写的底色优先：样式表/内联的 background 已经在 `st.bg` 里，
         * 这里只在没人指定时补上 mark 的缺省黄。 */
        if depth > 0 && ua & html_ua::MARK != 0 && st.bg == 0 {
            st.bg = MARK_BG;
        }
        /* 对齐是块级属性：`<center>` 和 HTML4 的 `align=` 一直没人认，居中
         * 的标题和整页居中的站点全挤在左边。整条开元素栈都要看，因为它是
         * 继承的——`<div align=center><p>正文</p></div>` 里最内层是 `p`。
         * 由外向内扫，内层盖外层；`img`/`input` 的 `align=` 是浮动方向，
         * 不是文字对齐，跳过。 */
        if depth > 0 {
            let base = core::ptr::addr_of!(OPEN).cast::<OpenEl>();
            let mut al = html_align::UNSET;

            for k in 0..depth.min(16) {
                let e = &*base.add(k);
                let tag = &e.tag[..e.tag_len as usize];

                if tag_is(tag, b"center") {
                    al = html_align::CENTER;
                    continue;
                }
                if tag_is(tag, b"img") || tag_is(tag, b"input") {
                    continue;
                }
                let mut av = [0u8; 24];
                if let Some(n) = word_attr(&e.raw[..e.raw_len as usize], b"align", &mut av) {
                    al = html_align::over(al, html_align::of_value(&av[..n]));
                }
            }
            /* 样式表里的 `text-align` 比标签的 `align=` 更具体，已经写在
             * `st.align` 里，不能反过来被标签盖掉。 */
            st.align = html_align::over(al, st.align);
        }
        if depth > 0 {
            let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 1);
            if e.tag_len > 0 || e.class_len > 0 || e.id_len > 0 {
                let mut inline = CssStyle::new();
                let mut attr = [0u8; ID_NAME_MAX * 4];
                if let Some(n) = attr_value(&e.raw[..e.raw_len as usize], b"style", &mut attr) {
                    for decl in attr[..n].split(|c| *c == b';') { apply_decl(&mut inline, decl); }
                }
                if inline.color != 0 { st.color = inline.color; }
                if inline.bg != 0 { st.bg = inline.bg; }
                if inline.bold_set {
                    st.bold = inline.bold;
                    st.bold_set = true;
                } else if inline.bold {
                    st.bold = true;
                }
                if inline.deco_set {
                    st.underline = inline.underline;
                    st.strike = inline.strike;
                } else {
                    st.underline |= inline.underline;
                    st.strike |= inline.strike;
                }
                if inline.italic_set {
                    st.italic = inline.italic;
                    st.italic_set = true;
                } else if inline.italic {
                    st.italic = true;
                }
                if inline.big_set {
                    st.big = inline.big;
                    st.big_set = true;
                } else if inline.big {
                    st.big = true;
                }
                if inline.disp_set {
                    st.hidden = inline.hidden;
                    st.disp_set = true;
                } else {
                    st.hidden |= inline.hidden;
                }
                if inline.vis_set {
                    st.invisible = inline.invisible;
                    st.vis_set = true;
                }
                st.align = html_align::over(st.align, inline.align);
                /* HTML 布尔属性 hidden / inert 与 aria-hidden="true"：现代
                 * 站点常拿它们藏菜单、弹窗、模板；<dialog> 没有 open 时也
                 * 不应该出现在正文里。 */
                let raw = &e.raw[..e.raw_len as usize];
                let tag = &e.tag[..e.tag_len as usize];
                let mut ah = [0u8; 8];
                let aria_hidden = attr_value(raw, b"aria-hidden", &mut ah)
                    .is_some_and(|n| eq_ci(&ah[..n], b"true"));
                let dialog_closed = tag_is(tag, b"dialog") && !html_tag::has_attr(raw, b"open");
                if html_tag::has_attr(raw, b"hidden")
                    || html_tag::has_attr(raw, b"inert")
                    || aria_hidden
                    || dialog_closed
                {
                    st.hidden = true;
                    st.disp_set = true;
                }
            }
        }
        /* Anything anywhere up the stack being hidden hides this text too. The
         * rule pass above only asked about the innermost element. */
        if !st.hidden && depth > 0 && subtree_hidden() { st.hidden = true; }
        /* `visibility` 是继承属性：父元素隐藏、自己又没写过 `visibility`，
         * 就跟着隐藏（这里读的是父元素入栈时缓存的位，不必重跑选择器）。
         * 写过 `visible` 的子元素因此能从隐藏的父块里露出来，和真浏览器一致。 */
        if !st.vis_set && depth >= 2 {
            let p = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 2);
            if p.invisible {
                st.invisible = true;
            }
        }
        /* 继承属性：`color`、`font-weight`、`font-style`、`text-align` 在 CSS 里
         * 都是由父元素传给子元素的，只有自己写过才覆盖。以前每条元素都从零
         * 开始算，于是 `<body style="color:#ddd"><p>正文</p></body>` 里的正文
         * 拿不到那个颜色：整页按主题默认色画，作者写的配色只有直接挂在 body
         * 上的那几个字生效。`body { color: … }` + `p { … }` 是最常见的写法，
         * 这一条不修，站点自带的配色几乎全部失灵。
         * 父元素的样式号在它入栈时已经算好（`OpenEl.sid`），这里直接读，
         * 不必把整条栈的规则再跑一遍。 */
        if depth >= 2 {
            let p = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 2);
            let ps = style_of(p.sid);
            if st.color == 0 {
                st.color = ps.color;
            }
            if !st.bold_set && !st.bold {
                st.bold = ps.bold;
            }
            if !st.italic_set && !st.italic {
                st.italic = ps.italic;
            }
            if !st.big_set && !st.big {
                st.big = ps.big;
            }
            if st.align == html_align::UNSET {
                st.align = ps.align;
            }
        }
        /* 页面画布：`body`/`html` 上的 `background` 不是「某个元素的底色」，
         * 而是整张画布的颜色——真浏览器把它铺满视口。以前这里只把它当成
         * 文字背后的底色块，于是 `body { background: #fff }` 的页面依旧是
         * 深色背景，配合作者写的前景色常常整页字看不清。记下来交给 `draw()`
         * 铺满正文区。 */
        if depth > 0 && st.bg != 0 {
            let e = &*core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(depth - 1);
            let tag = &e.tag[..e.tag_len as usize];
            if tag_is(tag, b"body") || tag_is(tag, b"html") {
                *core::ptr::addr_of_mut!(PAGE_BG) = st.bg;
            }
        }
        /* `deco_set` / `vis_set` 只服务于层叠，画的时候没人读它们。留着会让
         * 「同样的线、同样的可见性、只是来源不同」互相不相等，白白多占一格
         * `STYLES`（只有 64 格，满了就退回默认样式）。入池前清掉。 */
        st.deco_set = false;
        st.vis_set = false;
        st.bold_set = false;
        st.italic_set = false;
        st.big_set = false;
        intern_style(st)
    }
}

/* ---- links ------------------------------------------------------------- */

fn link_url(i: usize) -> &'static [u8] {
    let n = unsafe { *core::ptr::addr_of!(LINK_LEN).cast::<u16>().add(i) } as usize;

    unsafe {
        core::slice::from_raw_parts(core::ptr::addr_of!(LINK_URL).cast::<u8>().add(i * URL_MAX), n)
    }
}

fn span(i: usize) -> (u16, u16, u8) {
    unsafe { *core::ptr::addr_of!(SPANS).cast::<(u16, u16, u8)>().add(i) }
}

fn link_reset() {
    unsafe {
        *core::ptr::addr_of_mut!(NLINK) = 0;
        *core::ptr::addr_of_mut!(NSPAN) = 0;
    }
}

/* ---- in-page anchors ---------------------------------------------------- */

fn anchor_reset() {
    unsafe { *core::ptr::addr_of_mut!(NANCHOR) = 0 };
}

fn anchor_count() -> usize {
    (unsafe { *core::ptr::addr_of!(NANCHOR) }) as usize
}

fn anchor_name_at(i: usize) -> &'static [u8] {
    let n = unsafe { *core::ptr::addr_of!(ANCHOR_NLEN).cast::<u8>().add(i) } as usize;

    unsafe {
        core::slice::from_raw_parts(
            core::ptr::addr_of!(ANCHOR_NAME_BUF).cast::<u8>().add(i * ANCHOR_NAME),
            n,
        )
    }
}

fn anchor_add(name: &[u8], off: usize) {
    let n = anchor_count();

    if name.is_empty() || name.len() > ANCHOR_NAME || n >= ANCHOR_MAX || off > u16::MAX as usize {
        return;
    }
    /* First declaration wins: a page that repeats an id is broken, and the
     * browser everyone compares against jumps to the first one. */
    for i in 0..n {
        if anchor_name_at(i) == name {
            return;
        }
    }
    unsafe {
        let dst = core::ptr::addr_of_mut!(ANCHOR_NAME_BUF).cast::<u8>().add(n * ANCHOR_NAME);
        core::ptr::copy_nonoverlapping(name.as_ptr(), dst, name.len());
        *core::ptr::addr_of_mut!(ANCHOR_OFF).cast::<u16>().add(n) = off as u16;
        *core::ptr::addr_of_mut!(ANCHOR_NLEN).cast::<u8>().add(n) = name.len() as u8;
        *core::ptr::addr_of_mut!(NANCHOR) = (n + 1) as u8;
    }
}

/* The line a body byte offset falls on: the first line whose range reaches
 * past it. Offsets outside the table clamp to the last line. */
fn line_of(nlines: usize, off: usize) -> usize {
    let table = lines();

    for i in 0..nlines {
        let (s, len) = table[i];
        if (s as usize) + (len as usize) > off {
            return i;
        }
    }
    nlines.saturating_sub(1)
}

/* Scroll to the fragment in `url` against the page already parsed (the anchor
 * table belongs to it). Returns false when the address has no fragment or no
 * such anchor; an empty fragment, as in a bare "#", means the top of the page,
 * which is what every browser does with it. */
fn scroll_to_frag(p: &mut Page, url: &[u8]) -> bool {
    let s = core::str::from_utf8(url).unwrap_or("");
    let Some(frag) = fragment(s) else { return false };
    let last = p.nlines.saturating_sub(visible());

    if frag.is_empty() {
        p.scroll = 0;
        return true;
    }
    for i in 0..anchor_count() {
        let name = core::str::from_utf8(anchor_name_at(i)).unwrap_or("");
        if frag_matches(name, frag) {
            let off = unsafe { *core::ptr::addr_of!(ANCHOR_OFF).cast::<u16>().add(i) } as usize;
            p.scroll = line_of(p.nlines, off).min(last);
            return true;
        }
    }
    false
}

/* The link that owns text byte `off`, if any. A line can hold several links,
 * so every link question is asked per byte instead of per line: the old
 * row-only hit test sent a click on the second of two links to the first, and
 * a click on the plain words of a link line navigated too. */
fn span_at(off: usize) -> Option<u8> {
    let count = unsafe { *core::ptr::addr_of!(NSPAN) } as usize;

    for i in 0..count {
        let (a, b, li) = span(i);
        if (a as usize) <= off && off < (b as usize) {
            return Some(li);
        }
    }
    None
}

/* The link under a click at `x` inside line `(s, len)`, whose first glyph the
 * painter put at `x0`. `x` walks the glyphs the painter would draw, so the
 * answer is the character the user actually pointed at - and nothing at all
 * for the space right of a short line.
 *
 * `x0` is the painter's own origin (see `line_origin`), not `body_x() + indent`:
 * a centred or right-aligned line does not start at the indent, and hit
 * testing from the indent put every link on such a line half a screen away
 * from where it was drawn. */
fn link_at(x: i32, s: u16, len: u16, x0: i16, just: i16) -> Option<u8> {
    let t = text();
    let lo = s as usize;
    let hi = lo + len as usize;
    let mut cx = x0 as i32;
    let mut i = lo;
    let mut hit = None;
    let mut at = 0usize;

    if x >= cx {
        while i < hi {
            let nx = utf8_next(t, i).min(hi);
            let c = core::str::from_utf8(&t[i..nx]).unwrap_or(" ");
            let w = ui::width(c).max(0) as i32;
            at = i - lo;
            if x < cx + w {
                hit = span_at(i);
                break;
            }
            cx += w;
            /* 两端对齐的行把行尾剩下的空白摊在词间空格上，命中测试也得走
             * 同样的路，否则撑满之后靠右的链接整条都点不着。 */
            if just > 0 && c == " " {
                cx += just as i32;
            }
            i = nx;
        }
    }
    trace_click(x, s, len, at as i32, cx, match hit { Some(v) => v as i32, None => -1 });
    hit
}

/* One diagnostic line per body click. A link that refuses to follow used to
 * leave nothing behind: the click arrived, the page stayed, and there was no
 * way to tell a miss from a bad href from a dead resolver. */
fn trace_click(x: i32, s: u16, len: u16, at: i32, cx: i32, li: i32) {
    let mut b = [0u8; 96];
    let mut n = 0;

    push_lit(&mut b, &mut n, b"[WEB] click x=");
    push_num(&mut b, &mut n, x);
    push_lit(&mut b, &mut n, b" line=");
    push_num(&mut b, &mut n, s as i32);
    push_lit(&mut b, &mut n, b"+");
    push_num(&mut b, &mut n, len as i32);
    push_lit(&mut b, &mut n, b" at=");
    push_num(&mut b, &mut n, at);
    push_lit(&mut b, &mut n, b" cx=");
    push_num(&mut b, &mut n, cx);
    push_lit(&mut b, &mut n, b" link=");
    push_num(&mut b, &mut n, li);
    push_lit(&mut b, &mut n, b"\n");
    sys::write(&b[..n]);
}

/* One line per wheel notch. Same reason as the click trace: "the wheel does
 * nothing" is otherwise indistinguishable from "the notch never arrived". */
fn trace_wheel(x: i32, y: i32, notches: i32, from: i32, to: i32) {
    let mut b = [0u8; 80];
    let mut n = 0;

    push_lit(&mut b, &mut n, b"[WEB] wheel x=");
    push_num(&mut b, &mut n, x);
    push_lit(&mut b, &mut n, b" y=");
    push_num(&mut b, &mut n, y);
    push_lit(&mut b, &mut n, b" n=");
    push_num(&mut b, &mut n, notches);
    push_lit(&mut b, &mut n, b" scroll=");
    push_num(&mut b, &mut n, from);
    push_lit(&mut b, &mut n, b"->");
    push_num(&mut b, &mut n, to);
    push_lit(&mut b, &mut n, b"\n");
    sys::write(&b[..n]);
}

fn push_lit(out: &mut [u8], n: &mut usize, s: &[u8]) {    for c in s {
        if *n < out.len() {
            out[*n] = *c;
            *n += 1;
        }
    }
}

/* 和 `push_lit` 一样整段搬字，但顺手把每一字节的样式记进 `STYLE`。正文里
 * 由浏览器自己插进去的字（`<li>` 的记号、`<img>` / `<input>` 的占位）以前
 * 只写了字节、没写样式，`STYLE` 里那一格留的是上一次渲染留下的旧值——
 * 一页列表的记号于是「随机」地带着别的元素的加粗、颜色，甚至 2 倍字号：
 * 记号是行首第一个字节，行首字节的样式一旦带 BIG，整行（记号 + 正文）就
 * 被当成标题放大。样式按当前开元素栈算，和紧跟着的正文字节一致。 */
/* `display: none` 的子树不向正文落任何字节。判定挂在「样式下标」上：
 * `effective_style()` 已经把整条开元素栈的规则与内联 style 汇总进
 * `CssStyle.hidden`，所以只要这个样式是本元素的，整棵子树都被挡住。
 * 放在落字节的三个出口（`push_styled` / `push_styled_nl` /
 * `push_lit_styled`）里，而不是在 `strip_html` 的每一处分支上分别判断：
 * 块级换行、`<hr>`、`<li>` 记号、`<img>`/`<input>` 占位都是走这三个出口，
 * 漏一处就会在「本该什么都没有」的地方留下一个空行或一行记号。 */
fn styled_hidden(sid: u8) -> bool {
    style_of(sid).hidden
}

fn push_lit_styled(out: &mut [u8], n: &mut usize, s: &[u8], sid: u8) {
    if styled_hidden(sid) {
        return;
    }
    let cap = TEXT_CAP;
    for c in s {
        if *n < out.len() {
            out[*n] = *c;
            if *n < cap {
                unsafe { STYLE[*n] = sid; }
            }
            *n += 1;
        }
    }
}

fn push_num(out: &mut [u8], n: &mut usize, v: i32) {
    let mut d = [0u8; 11];
    let mut k = 0;
    let mut v = v;
    let neg = v < 0;

    if neg {
        v = -v;
    }
    if v == 0 {
        d[0] = b'0';
        k = 1;
    }
    while v > 0 {
        d[k] = b'0' + (v % 10) as u8;
        v /= 10;
        k += 1;
    }
    if neg {
        push_lit(out, n, b"-");
    }
    while k > 0 {
        k -= 1;
        let one = [d[k]];
        push_lit(out, n, &one);
    }
}

/* 一条撑满的行：逐词落笔，每个词间空隙比自然宽度多 `just` 像素。
 * 空格本身没有字形，所以这里既要补回它自己的宽度，也要加上摊出来的那份。
 * 返回这一行画完之后的下一个 x。 */
fn paint_spread(w: &mut wm::Win, x: i16, y: i16, color: u32, s: &str,
                slant: bool, thick: bool, just: i16, big: bool) -> i16 {
    let space = if big { ui::width_big(" ") } else { ui::width(" ") }.max(0) + just;
    let mut x = x;
    let mut rest = s;

    while !rest.is_empty() {
        let (word, tail) = match rest.find(' ') {
            Some(i) => (&rest[..i], &rest[i + 1..]),
            None => (rest, ""),
        };
        if !word.is_empty() {
            let wx = x;
            x = paint_font(w, x, y, color, word, slant, big);
            if thick {
                paint_font(w, wx + if big { 2 } else { 1 }, y, color, word, slant, big);
            }
        }
        if word.len() != rest.len() {
            /* 这一段里跟着一个空格：把它（加上摊出来的部分）走出来。 */
            x += space;
        }
        rest = tail;
    }
    x
}

/* One body line, split where its links or CSS styles change. Only the runs
 * that carry a rule take its colour/background, and only links take the
 * accent underline, so a paragraph with several links still keeps each one
 * distinct. */
fn paint_line(w: &mut wm::Win, t: &[u8], x: i16, y: i16, s: u16, len: u16, just: i16,
              big: bool) {
    let hi = s as usize + len as usize;
    let mut x = x;
    let mut i = s as usize;

    while i < hi {
        let li = span_at(i);
        let sid = style_at(i);
        let run = i;
        loop {
            i = utf8_next(t, i).min(hi);
            if i >= hi || span_at(i) != li || style_at(i) != sid {
                break;
            }
        }
        let piece = core::str::from_utf8(&t[run..i]).unwrap_or("");
        let st = style_of(sid);
        let x0 = x;
        /* 上下标：这一段字的绘制基线整体上下挪，字宽与 x 前进量照旧，所以
         * 抬起/压低的字仍然和前后文排在同一行里。 */
        let by = y + dy_px(st.dy);
        /* 两端对齐的行里，这一段如果有空格，画出来会比自然宽度宽：底色、
         * 下划线和删除线都要按摊开之后的宽度铺，否则一条撑满的链接只有
         * 前半段带下划线。 */
        let mut gaps = 0i16;
        if just > 0 {
            for b in piece.as_bytes() {
                if *b == b' ' {
                    gaps += 1;
                }
            }
        }
        let wid = if big {
            ui::width_big(piece).max(0)
        } else {
            ui::width(piece).max(0)
        } + just * gaps;
        /* `visibility: hidden`：**占位但一个字都不画**。底色、字形、粗体第二
         * 遍、下划线、删除线全部跳过，x 照旧前进 `wid`——排版宽度和换行结果
         * 因此与显示状态完全一致（`display: none` 才不会占位）。 */
        if st.invisible {
            x = x0 + wid;
            continue;
        }
        if st.bg != 0 {
            /* 底色要盖住整块字形：标题是 32 px 高，按正文的 15 px 铺只剩上
             * 半截有色。 */
            let bh = if big { ui::px(32) } else { ui::px(15) };
            w.fill(x0, y, wid, bh, st.bg);
        }
        let color = if st.color != 0 {
            st.color
        } else if li.is_some() {
            ui::accent()
        } else {
            default_fg()
        };
        if gaps > 0 {
            x = paint_spread(w, x, by, color, piece, st.italic,
                             st.bold || li.is_some(), just, big);
        } else {
            x = paint_font(w, x, by, color, piece, st.italic, big);
            if st.bold || li.is_some() {
                /* The face has no bold variant; a one-pixel second pass thickens
                 * the strokes without changing the wrap measurements. An italic
                 * run leans both passes by the same amount, so the thick stroke
                 * keeps the lean instead of turning into a smeared shadow.
                 * At 2x the offset doubles: one device pixel would be half a
                 * stroke width there and the bold would not read as bold. */
                paint_font(w, x0 + if big { 2 } else { 1 }, by, color, piece,
                           st.italic, big);
            }
        }
        /* 链接的下划线现在来自缺省样式表（`html_ua` 里 `a` → UNDERLINE），
         * 不再在这里硬加：`a { text-decoration: none }` 与
         * `<a style="text-decoration:none">` 都写过，硬加的线让它们全部失效，
         * 导航条和按钮式链接于是始终带着一条多余的横线。 */
        if st.underline {
            let dy = if big { ui::px(26) } else { ui::px(13) };
            w.fill(x0, by + dy, wid.max(1), 1, color);
        }
        if st.strike {
            /* 删除线横穿字腰：字形 12 px 高，画在正中偏上一点（6 px），
             * 和下划线（13 px）拉开，两个同时出现时看得出是两条。2 倍字号
             * 下两个位置跟着放大，否则线会压在字身上。 */
            let dy = if big { ui::px(12) } else { ui::px(6) };
            w.fill(x0, by + dy, wid.max(1), 1, color);
        }
    }
}

fn push_nl(out: &mut [u8], n: &mut usize) {
    if *n > 0 && out[*n - 1] != b'\n' && *n + 1 < out.len() {
        out[*n] = b'\n';
        *n += 1;
    }
}

fn push_byte(out: &mut [u8], n: &mut usize, c: u8) {
    if *n + 1 < out.len() {
        out[*n] = c;
        *n += 1;
    }
}

/* `<blockquote>` 一层缩进四格。字体一格 6 px，所以一层 24 px，和两层嵌套
 * 列表（2*2 格）对齐；再窄就看不出是引用，再宽一行就放不下多少字。
 * 最深四层：八格十六格之后，1024 宽的窗口里只剩半行正文。 */
const BQ_STEP: usize = 4;
const BQ_MAX: usize = 4;

/* 引用块的缩进写在正文里，和列表记号同路（排版层 `wrap` 保留行首空格，
 * 悬挂缩进 `hang_len` 也会把这段空白算进续行）。只在「这一行还没有字」时
 * 写一次：每次块级换行后由第一个真正落字的字节触发，所以
 * `<div><p><p>` 这种连续块标签不会在空行里留下几列看不见的空格。
 * 写的时候用当前样式，缩进和正文同色。 */
fn bq_indent(out: &mut [u8], n: &mut usize, bq: usize, sid: u8) {
    if bq == 0 {
        return;
    }
    if *n > 0 && out[*n - 1] != b'\n' {
        return;
    }
    for _ in 0..(bq * BQ_STEP).min(16) {
        push_styled(out, n, b' ', sid);
    }
}

fn decode_entity(src: &[u8], i: &mut usize, out: &mut [u8], n: &mut usize) {
    /* One character reference, ended by ';' or - the missing-semicolon form
     * every old CMS writes - by whatever byte follows a legacy name or a
     * numeric reference (`&nbsp` `&copy 2026` `&#169`). Text is the lenient
     * side; attribute values keep the extra "followed by a name character"
     * rule, which lives in html_entity::at(). A miss copies the '&' and lets
     * the text through. The names themselves live in apps/src/html_entity.rs
     * so the host tests drive the same table the browser uses. */
    let rest = &src[*i..];
    if let Some((c, used)) = html_entity::at(rest, false) {
        let mut enc = [0u8; 4];
        for b in c.encode_utf8(&mut enc).as_bytes() {
            push_byte(out, n, *b);
        }
        *i += used;
        return;
    }
    push_byte(out, n, b'&');
    *i += 1;
}

/* Absorb every Set-Cookie the response carried. `path` is the request target
 * this response answers: a cookie set while loading "/admin/index.php" without
 * a Path attribute belongs to "/admin" (RFC 6265 5.1.4 default-path), and one
 * that names Path=/admin must stay out of "/public" requests. Called before a
 * redirect hop is followed, so a login flow that answers 302 with a fresh
 * session id arrives at the next page already holding it - PHP's
 * header("Location: …") after session_start() is exactly this shape. */
fn cookie_absorb(host: &str, path: &str, tls: bool, raw: &[u8]) {
    /* Same head framing as the loader: a server answering with bare LF still
     * hands out its Set-Cookie, instead of the jar scanning the whole body for
     * lines that start with "set-cookie:". A `103 Early Hints` block in front
     * of the real response is skipped, so the session cookie that ships with
     * the 200 and not with the hints is the one that gets stored. */
    let (start, end) = match http_head::response_head(raw) {
        Some((head_start, head_end, _)) => (head_start, head_end),
        None => (0, raw.len()),
    };
    let head = &raw[start..end];
    let jar = unsafe { &mut *core::ptr::addr_of_mut!(JAR) };
    /* One clock read for the whole response: `Expires`/`Max-Age` are compared
     * against it, and a logout line (`Max-Age=0`) has to delete the session
     * that the earlier lines of the same response may have just refreshed. */
    jar.now = clock_epoch();
    /* Whether this response came over TLS decides what a `Secure` attribute
     * means here: a plaintext response may not install, refresh or delete a
     * secure cookie at all (RFC 6265 5.3 step 10). */
    jar.over_tls = tls;

    for line in head.split(|c| *c == b'\n') {
        let line = trim_cr(line);
        if starts_ci(line, b"set-cookie:") {
            jar.store(host.as_bytes(), path.as_bytes(), trim_blanks(&line[11..]));
        }
    }
}

/* A deliberately small reader: skip script/style bodies, drop every tag, keep
 * the text, turn block elements into line breaks and decode the entities a
 * plain page actually uses. */
fn push_styled(out: &mut [u8], n: &mut usize, c: u8, sid: u8) {
    if styled_hidden(sid) {
        return;
    }
    let at = *n;
    push_byte(out, n, c);
    if *n > at {
        unsafe { STYLE[at] = sid; }
    }
}

fn push_styled_nl(out: &mut [u8], n: &mut usize, sid: u8) {
    if styled_hidden(sid) {
        return;
    }
    let at = *n;
    push_nl(out, n);
    if *n > at {
        unsafe { STYLE[at] = sid; }
    }
}

/* `apply` is false for the first pass, which only collects stylesheets and
 * scripts; the second pass applies the now-known CSS to the text. */
fn strip_html(src: &[u8], out: &mut [u8], apply: bool) -> usize {
    let mut n = 0;
    let mut i = 0;
    /* The open <a> and the text offset it started at, so </a> can close the
     * span even when the anchor holds other tags. */
    let mut open_link: Option<(u8, u16)> = None;
    /* `<ul>` / `<ol>` 的层级与计数：`<li>` 前面那一段 `- ` / `1. ` 由它算。
     * 没有这份状态时，<ul> 和 <ol> 都只是「块级换行」，一页列表看起来就是
     * 一串普通段落，第几条、哪层嵌套全部丢了（apps/src/html_list.rs）。 */
    let mut lists = html_list::Lists::new();
    /* `<pre>` 的嵌套深度。里面的空白是内容的一部分：代码块靠缩进对齐，
     * 折行位置是作者写死的，一句 `if (x) {` 被压成 `if (x) { …` 一行就
     * 读不成代码了。以前这个分支对所有页面一视同仁地把 `\n`/`\t`/空格压成
     * 单个空格，代码块于是和别人一样糊成一段。 */
    let mut pre = 0usize;
    /* `<pre>` 后面紧跟的那一个换行是排版噪音（`<pre>\n#include …` 是最常见的
     * 写法），真浏览器也只丢这一个。记下开标签之后正文游标的位置，好让下面
     * 的空白分支认出它。 */
    let mut pre_open_at: usize = usize::MAX;
    /* `<blockquote>` 的嵌套层数：引用块里的正文、列表记号都要整体右移，
     * 否则引用和它下面的正文长得一模一样，读不出哪几句是别人说的。 */
    let mut bq = 0usize;

    link_reset();
    anchor_reset();
    unsafe { *core::ptr::addr_of_mut!(NOPEN) = 0; }
    while i < src.len() {
        match src[i] {
            b'<' => {
                /* `<!-- … -->` 不是标签：里面的 '<'、'>' 和文字都不属于页面。
                 * 下面只找最近的 '>', 注释里的第一个标签会把注释切断，被注释
                 * 掉的旧段落于是被当正文画出来（`base_href` 早就跳过注释，
                 * 绘制这一路没有）。没有收尾的注释吃掉后面全部字节，与规范
                 * 一致——半段注释里的文字不是页面内容。 */
                if src[i..].starts_with(b"<!--") {
                    match html_tag::comment_end(src, i) {
                        Some(next) => {
                            i = next;
                            continue;
                        }
                        None => break,
                    }
                }
                let close = src[i..].iter().position(|c| *c == b'>');
                let Some(len) = close else { break };
                let mut name_start = i + 1;
                if name_start < i + len && (src[name_start] == b'/' || src[name_start] == b'!') {
                    name_start += 1;
                }
                let mut name_end = name_start;
                while name_end < i + len
                    && !src[name_end].is_ascii_whitespace() && src[name_end] != b'/'
                {
                    name_end += 1;
                }
                let name = &src[name_start..name_end];
                /* Everything between the element name and '>', which is what
                 * the attribute readers want (html_tag::attr, find_href). */
                let attrs = &src[name_end..i + len];
                let is_close = i + 1 < src.len() && src[i + 1] == b'/';
                let raw = &src[i..i + len + 1];
                let mut sid = effective_style(apply);
                lists.tag_attrs(name, is_close, attrs);
                if tag_is(name, b"blockquote") {
                    /* 引用块：先加减层数再走块级换行，`</blockquote>` 之后
                     * 的正文因此回到外层的缩进，而不是留在引用块里。 */
                    if is_close {
                        if bq > 0 {
                            bq -= 1;
                        }
                    } else if bq < BQ_MAX {
                        bq += 1;
                    }
                }
                if tag_is(name, b"pre") {
                    if is_close {
                        if pre > 0 {
                            pre -= 1;
                        }
                    } else {
                        pre += 1;
                    }
                }

                if tag_is(name, b"a") {
                    if is_close {
                        if let Some((li, start)) = open_link {
                            let nspan = unsafe { *core::ptr::addr_of!(NSPAN) } as usize;
                            if nspan < SPAN_MAX && n > start as usize {
                                unsafe {
                                    *core::ptr::addr_of_mut!(SPANS).cast::<(u16, u16, u8)>()
                                        .add(nspan) = (start, n as u16, li);
                                    *core::ptr::addr_of_mut!(NSPAN) = (nspan + 1) as u16;
                                }
                            }
                            open_link = None;
                        }
                    } else if open_link.is_none() {
                        let nl = unsafe { *core::ptr::addr_of!(NLINK) } as usize;
                        let mut buf = [0u8; URL_MAX];
                        if nl < LINK_MAX && find_href(attrs, &mut buf).is_some() {                            let hl = buf.iter().position(|c| *c == 0).unwrap_or(0);
                            unsafe {
                                let dst = core::ptr::addr_of_mut!(LINK_URL).cast::<u8>()
                                    .add(nl * URL_MAX);
                                core::ptr::copy_nonoverlapping(buf.as_ptr(), dst, hl);
                                *dst.add(hl) = 0;
                                *core::ptr::addr_of_mut!(LINK_LEN).cast::<u16>().add(nl) = hl as u16;
                                *core::ptr::addr_of_mut!(NLINK) = (nl + 1) as u16;
                            }
                            open_link = Some((nl as u8, n as u16));
                        }
                    }
                }

                if !is_close && tag_is(name, b"link") {
                    let mut rel = [0u8; 32];
                    let mut href = [0u8; URL_MAX];
                    if attr_value(raw, b"rel", &mut rel).is_some_and(|r| contains_ci(&rel[..r], b"stylesheet")) {
                        if let Some(h) = attr_value(raw, b"href", &mut href) {
                            res_add(&href[..h], 1);
                        }
                    }
                }
                if !is_close && tag_is(name, b"script") {
                    let mut src_attr = [0u8; URL_MAX];
                    if let Some(s) = attr_value(raw, b"src", &mut src_attr) {
                        res_add(&src_attr[..s], 2);
                    }
                }

                if !is_close
                    && (tag_is(name, b"script")
                        || tag_is(name, b"style")
                        || tag_is(name, b"title")
                        || tag_is(name, b"template")
                        || tag_is(name, b"svg")
                        || tag_is(name, b"canvas"))
                {
                    /* Skip to the matching close tag; a page without one ends
                     * the document rather than dumping code as text. In the
                     * first pass the body is exactly what we need: inline CSS
                     * and inline JavaScript.
                     *
                     * `title` belongs here for the same reason `script` does:
                     * its text is not body content. Leaving it in made every
                     * page with a <title> start with the title as a duplicate
                     * first line, which reads as a rendering fault rather than
                     * the page saying the same thing twice.
                     *
                     * The close tag must name *this* element: the search used
                     * to accept any of `</script`, `</style`, `</title`, so a
                     * script that builds a CSS string (`var s="</style>"`)
                     * was cut in half and the rest of its code painted as page
                     * text. html_tag::raw_text_end also requires the name to
                     * end at '>' or whitespace, so `</scriptx>` is not a close. */
                    let body_start = i + len + 1;
                    let (body_end, next) = match html_tag::raw_text_end(src, body_start, name) {
                        Some((end, next)) => (end, next),
                        None => (src.len(), src.len()),
                    };
                    i = next;
                    if !apply && body_end > body_start {
                        if tag_is(name, b"style") {
                            css_append(&src[body_start..body_end]);
                        } else if tag_is(name, b"script") {
                            js_append(&src[body_start..body_end]);
                        }
                    }
                    push_styled_nl(out, &mut n, sid);
                    continue;
                }

                if is_close {
                    unsafe {
                        let depth = *core::ptr::addr_of!(NOPEN);
                        let mut k = depth;
                        while k > 0 {
                            if tag_is(&OPEN[k - 1].tag[..OPEN[k - 1].tag_len as usize], name) {
                                break;
                            }
                            k -= 1;
                        }
                        if k > 0 {
                            let mut d = k;
                            while d < depth {
                                *core::ptr::addr_of_mut!(OPEN).cast::<OpenEl>().add(d - 1) =
                                    *core::ptr::addr_of!(OPEN).cast::<OpenEl>().add(d);
                                d += 1;
                            }
                            *core::ptr::addr_of_mut!(NOPEN) = depth - 1;
                        }
                    }
                } else if !void_tag(name) {
                    unsafe {
                        let depth = *core::ptr::addr_of!(NOPEN);
                        if depth < 16 {
                            open_fill(depth, name, raw);
                            if apply {
                                let mut a = [0u8; ID_NAME_MAX];
                                if let Some(v) = attr_value(raw, b"id", &mut a) {
                                    let ni = *core::ptr::addr_of!(NID);
                                    if ni < ID_MAX {
                                        let d = &mut *core::ptr::addr_of_mut!(IDS).cast::<DomId>().add(ni);
                                        d.name[..v.min(ID_NAME_MAX)].copy_from_slice(&a[..v.min(ID_NAME_MAX)]);
                                        d.name_len = v.min(ID_NAME_MAX) as u8;
                                        d.start = n as u16;
                                        d.end = find_close(src, i + len + 1, name).min(TEXT_CAP) as u16;
                                        *core::ptr::addr_of_mut!(NID) = ni + 1;
                                    }
                                }
                            }
                            *core::ptr::addr_of_mut!(NOPEN) = depth + 1;
                        }
                    }
                    /* 开元素已经入栈，现在算出来的才是这个元素自己的样式：块级
                     * 换行和列表记号都属于它，不该沿用父元素的。`<li style=
                     * "display:none">` 以前就是在这里漏掉一个换行，列表中间留下
                     * 一个空行。顺带把这个元素的隐藏位缓存下来，子元素直接继承。 */
                    sid = unsafe { with_parent_hidden(effective_style(apply)) };
                    unsafe {
                        let depth = *core::ptr::addr_of!(NOPEN);
                        if depth > 0 {
                            let e = &mut *core::ptr::addr_of_mut!(OPEN).cast::<OpenEl>().add(depth - 1);
                            e.hidden = style_of(sid).hidden;
                            e.invisible = style_of(sid).invisible;
                            /* 子元素要从这里取继承属性（color / bold / italic /
                             * text-align）。只存样式号，不复制字段。 */
                            e.sid = sid;
                        }
                    }
                } else if !is_close {
                    /* 空元素（`<img>` `<hr>` `<input>` `<br>`）没有子节点，可它
                     * 自己的 `style` 一样要生效：`<img style="display:none">`
                     * 的占位符以前照样画出来。临时入栈算一次样式再弹掉。 */
                    unsafe {
                        let depth = *core::ptr::addr_of!(NOPEN);
                        if depth < 16 {
                            open_fill(depth, name, raw);
                            *core::ptr::addr_of_mut!(NOPEN) = depth + 1;
                            sid = with_parent_hidden(effective_style(apply));
                            *core::ptr::addr_of_mut!(NOPEN) = depth;
                        }
                    }
                }

                for b in BLOCK_TAGS {
                    if tag_is(name, b) {
                        push_styled_nl(out, &mut n, sid);
                    }
                }
                /* 记下 `<pre>` 正文的起点：紧跟其后的第一个换行是排版噪音。 */
                if !is_close && tag_is(name, b"pre") {
                    pre_open_at = n;
                }
                /* 列表项自己的记号：`<ul>` 里是 `- `，`<ol>` 里是 `1. `，嵌套层
                 * 还要带前导空格缩进。放在块级换行之后，记号才落在这一项的
                 * 行首；换行已经由上面那一轮 `<li>` 是块级标签时推过，
                 * `push_nl` 不会重复。 */
                if !is_close && tag_is(name, b"li") {
                    /* `<li value="7">` 先把这一项的编号改掉，再取记号。 */
                    lists.item(attrs);
                    let mut mark = [0u8; 32];
                    let mn = lists.marker(&mut mark);
                    if mn > 0 {
                        bq_indent(out, &mut n, bq, sid);
                        push_lit_styled(out, &mut n, &mark[..mn], sid);
                    }
                }
                /* `<hr>`：两个章节之间的一条横线。以前它只是 BLOCK_TAGS 里
                 * 的一个「块级换行」，页面上除了多一个空行什么都没有——
                 * 作者用它分隔的内容于是连成一片。横线以 html_rule::MARK
                 * 单独占一行存进正文，wrap 认出这一行、draw 改画 1 px 的线；
                 * 引用块里的缩进空格照常写在记号前面，线从缩进处起。 */
                if !is_close && tag_is(name, b"hr") {
                    bq_indent(out, &mut n, bq, sid);
                    push_styled(out, &mut n, html_rule::MARK, sid);
                    push_styled_nl(out, &mut n, sid);
                }
                /* 页内锚点：任意元素的 id、<a name> 都记下名字和它所在的正文
                 * 偏移。记在块级换行之后，锚点才落在标题自己那一行的行首，
                 * 而不是上一段的末尾。 */
                if !is_close {
                    let mut anb = [0u8; ANCHOR_NAME];
                    let an = html_tag::anchor_name(name, attrs, &mut anb);
                    if an > 0 {
                        anchor_add(&anb[..an], n);
                    }
                }
                /* 不画出来的元素也要留个记号（html_tag::placeholder）：以前
                 * <img> 和 <input> 整段消失，图片站是一页空白，登录页只剩
                 * "用户名 密码 登录"，看不出哪里能输入。占位是正文的一部分，
                 * 所以放在锚点的 span 里——<a href="/big.png"><img …></a>
                 * 这种只有图的链接因此也点得动了。 */
                if !is_close {
                    let mut ph = [0u8; 64];
                    let pn = html_tag::placeholder(name, attrs, &mut ph);
                    if pn > 0 {
                        bq_indent(out, &mut n, bq, sid);
                        push_lit_styled(out, &mut n, &ph[..pn], sid);
                    }
                }
                if tag_is(name, b"td") || tag_is(name, b"th") {
                    push_styled(out, &mut n, b' ', sid);
                }
                i += len + 1;
            }
            b'&' => {
                let sid = effective_style(apply);
                bq_indent(out, &mut n, bq, sid);
                let before = n;
                decode_entity(src, &mut i, out, &mut n);
                /* `decode_entity()` 直接写 `out`（它要按字符写多字节），
                 * 所以隐藏判定只能在这里做：解出字符把游标推进过引用之后，
                 * 把落下的字节退回去。退游标是不行的——那会让同一个引用
                 * 被反复解析。 */
                if styled_hidden(sid) {
                    n = before;
                } else {
                    unsafe { for k in before..n { STYLE[k] = sid; } }
                }
            }
            b'\r' => i += 1,
            b'\n' | b'\t' | b' ' => {
                let sid = effective_style(apply);
                if pre > 0 {
                    /* 原样搬进去：空行是空行，缩进是缩进。`\t` 按 HTML 的
                     * 「制表位」折成 4 个空格——字体是等宽的，4 格刚好是一级
                     * 缩进，8 格会把 1024 宽的窗口里半个代码块推出去。 */
                    match src[i] {
                        b'\n' if n == pre_open_at => {
                            /* 只丢紧跟开标签的那一个；第二个才是真空行。 */
                            pre_open_at = usize::MAX;
                        }
                        b'\n' => push_styled(out, &mut n, b'\n', sid),
                        b'\t' => {
                            for _ in 0..4 {
                                push_styled(out, &mut n, b' ', sid);
                            }
                        }
                        _ => push_styled(out, &mut n, b' ', sid),
                    }
                } else if n > 0 && out[n - 1] != b' ' && out[n - 1] != b'\n' {
                    push_styled(out, &mut n, b' ', sid);
                }
                i += 1;
            }
            c if c < 0x20 => i += 1,
            c => {
                let sid = effective_style(apply);
                bq_indent(out, &mut n, bq, sid);
                push_styled(out, &mut n, c, sid);
                i += 1;
            }
        }
    }
    n
}

/* ---- layout ------------------------------------------------------------ */

fn measured(bytes: &[u8]) -> i16 {
    ui::width(core::str::from_utf8(bytes).unwrap_or(""))
}

/* 一行正文的宽度。`big` 是这一行的字号倍率：`<h1>` / `<h2>` 按 2 倍画，折行
 * 也必须按 2 倍量，否则标题会按小字的进尺切行，画出来顶出右边界。
 *
 * 倍率是**整行**的属性（标题里的 `<span>` 继承同一倍率，见
 * `effective_style`），所以切片不需要带绝对偏移就能量准——这也是为什么
 * `html_break::cut_fill` 的测宽闭包仍然只吃一段字节。 */
fn measured_at(bytes: &[u8], big: bool) -> i16 {
    let s = core::str::from_utf8(bytes).unwrap_or("");
    if big { ui::width_big(s) } else { ui::width(s) }
}

/* Greedy word wrap against the painter's own measurement. A word that does not
 * fit on a fresh line is split at a character boundary, so a long URL or a
 * Chinese run without spaces still makes progress.
 *
 * The line length is decided by the *width* alone. It used to be capped at
 * LINE_BYTES (92) because a single WM text op carries at most NWM_TEXT_MAX
 * (96) bytes, and that cap, not the column, was cutting words in half: on the
 * example.com page "This is not a service" came out as "…not a s" / "ervice…"
 * with 160 px of the line unused. Long lines are now painted in several ops
 * (paint() below), so wrapping and drawing agree on the only limit that
 * matters - the available width. */
fn utf8_next(src: &[u8], i: usize) -> usize {
    (i + utf8_len(src[i])).min(src.len())
}

/* 一行开头的「记号宽度」：前导空格 + `- ` 或 `12. `。折行后续行要跳过这么
 * 宽，文字才和第一行的文字对齐（悬挂缩进）。前缀的字节数由
 * html_list::hang_len 判定（纯字节逻辑，宿主机用例覆盖），这里只把它换成
 * 像素。顶格行是 0。 */
fn hang_px(src: &[u8], start: usize) -> i16 {
    let k = html_list::hang_len(&src[start..]);
    if k == 0 {
        return 0;
    }
    measured(&src[start..start + k]).max(0)
}

/* 这一行的对齐度：行内第一个非空格字节的样式号。行首空格是缩进（引用块
 * 与 `<pre>` 的行首空白），不参与判定——否则缩进的一行会被当成左对齐。
 * 整行只有空格时返回 UNSET。 */
fn line_align(src: &[u8], start: usize, end: usize) -> u8 {
    let mut i = start;

    while i < end && src[i] == b' ' {
        i += 1;
    }
    if i >= end {
        return html_align::UNSET;
    }
    style_of(style_at(i)).align
}

fn wrap(_w: &wm::Win, src: &[u8], width: i16) -> usize {
    let table = lines();
    let ind = indents();
    let rule = rules();
    let align = aligns();
    let mut n = 0usize;
    let mut pos = 0usize;
    /* 这一轮是不是「新的一行」：上一行由硬换行结束时为 true，由宽度折断时
     * 为 false（续行）。只有新行才重算悬挂缩进。 */
    let mut fresh = true;
    let mut hang: i16 = 0;

    while pos < src.len() && n < MAX_LINES {
        /* 行首只跳过硬换行，不跳过空格：`strip_html` 已经把正文里的空白压成
         * 单个空格、并且不会在换行后面再塞一个，所以行首的空格只可能来自
         * 嵌套列表记号的缩进（html_list::marker）。以前这里连空格一起跳掉，
         * 缩进在绘制前就被吃干净了，`<ul><ul><li>` 于是和外层一样顶格。 */
        if pos < src.len() && src[pos] == b'\n' {
            /* 恰好一个：这一个换行是上一行的结束符，已经算进上一行了。 */
            pos += 1;
            fresh = true;
        }
        /* 再往后的连续换行才是空行。普通正文的 `strip_html` 不会写出两个相邻
         * 的 '\n'（push_nl 自己就拒绝重复），所以这一支只有 `<pre>` 里的空行
         * 会走到：代码块的空行是段落分隔，吃掉它整段代码就粘在一起了。
         * 空行在 lines 表里是一条长度 0 的记录，draw 照常往下走一行。 */
        while pos < src.len() && src[pos] == b'\n' && n < MAX_LINES {
            table[n] = (pos as u16, 0);
            ind[n] = 0;
            rule[n] = 0;
            align[n] = html_align::UNSET;
            bigs()[n] = 0;
            n += 1;
            pos += 1;
        }
        if pos >= src.len() {
            break;
        }
        let start = pos;
        /* `<hr>` 的记号：整行只有缩进空格加一个 MARK。记成一条零长度、
         * 带缩进的行，交给 draw 单独画线——不能落进下面的折行逻辑，否则
         * measured() 会给这个控制字符算个宽度，行也被当成普通文字。 */
        if let Some(k) = html_rule::rule_len(&src[start..]) {
            table[n] = (start as u16, 0);
            ind[n] = measured(&src[start..start + k]).max(0) as u16;
            rule[n] = 1;
            align[n] = html_align::UNSET;
            bigs()[n] = 0;
            n += 1;
            pos = start + k + 1;
            /* 记号后面那一个换行属于这一行。 */
            if pos < src.len() && src[pos] == b'\n' {
                pos += 1;
            }
            fresh = true;
            continue;
        }
        if fresh {
            hang = hang_px(src, start);
        }
        /* 这一行的字号倍率：看行首第一个非空格字节的样式。标题整行同倍率
         * （`<h1>` 里的 `<span>` 从开元素栈继承 BIG），所以整行用一个值量宽
         * 是对的，`measured_at` 也就不需要绝对偏移。 */
        let big = {
            let mut k = start;
            while k < src.len() && src[k] == b' ' {
                k += 1;
            }
            k < src.len() && style_of(style_at(k)).big
        };
        let meas = |s: &[u8]| measured_at(s, big);
        /* 续行可用宽度要减去悬挂缩进，否则长行会顶出右边界。 */
        let limit = if fresh { width } else { (width - hang).max(12) };
        /* A hard line break ends the line; otherwise the column width does. */
        let mut ceiling = src.len();
        let mut nl = start;
        while nl < src.len() {
            if src[nl] == b'\n' {
                ceiling = nl;
                break;
            }
            nl += 1;
        }
        let mut end = start;
        let mut p = start;

        while p < ceiling {
            if src[p] == b' ' {
                p += 1;
                continue;
            }
            let ws = p;
            while p < ceiling && src[p] != b' ' && src[p] != b'\n' {
                p += 1;
            }
            if meas(&src[start..p]) <= limit {
                end = p;
                continue;
            }
            if end == start {
                /* 整行都放不下一个词：先找合法断点（别让行首出现「。」、
                 * 行尾留下「（」），找不到再按字符硬切。 */
                if let Some(cut) = html_break::cut_fill(src, start, ws, p, limit, meas) {
                    end = cut;
                } else {
                    let mut cut = ws;
                    let mut q = ws;
                    while q < p {
                        let next = utf8_next(src, q).min(p);
                        if meas(&src[start..next]) > limit && q > start {
                            break;
                        }
                        cut = next;
                        q = next;
                    }
                    end = if cut > start { cut } else { utf8_next(src, start) };
                }
            } else if let Some(cut) = html_break::cut_fill(src, start, ws, p, limit, meas) {
                /* 行里已经有内容、只是下一个词放不下：汉字之间逐字可断，
                 * 先把这一行填满再换行。以前这里直接 break，一整段没有空格的
                 * 中文被当成一个词整段挪到下一行——列表记号的 `a.` / `9.` 于是
                 * 独占一行、正文从第二行才开始，左边缩进把行宽吃掉一整行。
                 * 拉丁词内部没有断点，cut_fill 返回 None，仍照旧整词挪走。 */
                end = cut;
            }
            break;
        }
        if end <= start {
            end = utf8_next(src, start);
        }
        /* A line must not end on an opening quote or bracket. Chinese has no
         * spaces to break at, so the greedy cut strands "“" or "（" at the
         * right edge and the next line starts with its closing half (the
         * about page opened its second line with "前往”"). Pull the break
         * back one character; if that empties the line the cut stands. */
        let open = tail_len_open(src, end);
        if open > 0 && end - open > start {
            end -= open;
        }
        while end < src.len() && src[end] == b' ' {
            end += 1;
        }
        let take = end - start;
        table[n] = (start as u16, take as u16);
        ind[n] = if fresh { 0 } else { hang.max(0) as u16 };
        rule[n] = 0;
        align[n] = line_align(src, start, end);
        bigs()[n] = if big { 1 } else { 0 };
        n += 1;
        /* 标题行占两格：2 倍字号的字有 32 px 高，一行格子只有 18 px，紧接着
         * 的正文会压在字的下一半上。补一条同起点的空行把位置让出来，行号到
         * 像素的映射（`scroll`/`visible`）因此不必改成「按像素算」。 */
        if big && n < MAX_LINES {
            table[n] = (end as u16, 0);
            ind[n] = 0;
            rule[n] = 0;
            align[n] = html_align::UNSET;
            bigs()[n] = 0;
            n += 1;
        }
        pos = end;
        fresh = false;
    }
    n
}

fn utf8_len(c: u8) -> usize {
    if c < 0x80 { 1 } else if c & 0xE0 == 0xC0 { 2 } else if c & 0xF0 == 0xE0 { 3 } else { 4 }
}

/* Length of a UTF-8 sequence that must never sit at the end of a line:
 * “ U+201C, （ U+FF08, 《 U+300A, 「 U+300C. Returns 0 for anything else. */
fn tail_len_open(src: &[u8], end: usize) -> usize {
    const OPEN: [&[u8]; 4] = [
        b"\xe2\x80\x9c",
        b"\xef\xbc\x88",
        b"\xe3\x80\x8a",
        b"\xe3\x80\x8c",
    ];

    for o in OPEN {
        if end >= o.len() && &src[end - o.len()..end] == o {
            return o.len();
        }
    }
    0
}

/* The status line carries a byte count when the response was a document and
 * the reason when it was not; the field is 64 bytes and printed as-is. */
fn set_detail(p: &mut Page, s: &str) {
    p.detail_len = copy_str(&mut p.detail, s);
}

fn digits(mut v: u64, out: &mut [u8]) -> usize {
    let mut tmp = [0u8; 20];
    let mut n = 0;

    if v == 0 {
        out[0] = b'0';
        return 1;
    }
    while v > 0 && n < tmp.len() {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    for i in 0..n {
        out[i] = tmp[n - 1 - i];
    }
    n
}

/* The window title follows the page's <title>, the way a desktop browser names
 * its window; the WM cuts the text on a character boundary and to 24 bytes.
 * Tags inside the title are dropped, runs of whitespace collapse to one space
 * and character references are decoded (html_tag::title): `<title>A&amp;B</title>`
 * used to reach the title bar as the literal "A&amp;B", which is the same page
 * telling two different stories about the same bytes - the body decoded the
 * reference and the title did not. Missing title, or one that is only
 * whitespace, yields 0 and the caller keeps its own fallback. */
fn page_title(html: &[u8], out: &mut [u8]) -> usize {
    html_tag::title(html, out)
}

// Only compiled-in text is rendered. A search term is a filter, never HTML,
// an external search request, or a string to send to a feedback service.
const HELP_TOPICS: &[(&str, &str)] = &[
    ("keyboard hotkeys 快捷鍵 鍵盤", r#"<p><b>快捷鍵 / Shortcuts</b></p>
        <p>Alt+Space 開啟程式 / Launcher. Alt+Tab 切換視窗 / Switch windows.
        Alt+F4 關閉視窗 / Close. Ctrl+Space 切換輸入法 / Input method.</p>
        <p><a href="about:keys">瀏覽器快捷鍵 / Browser keys</a></p>"#),
    ("stop crash bsod 藍屏 停止碼", r#"<p><a href="about:stop">停止碼速查 / Stop codes</a>
        記下代碼和最後的操作，再按 Ctrl+Alt+R。Record the code before restarting.</p>"#),
    ("feedback bugs 回報 問題", r#"<p><a href="about:feedback">回報問題 / Report a problem</a></p>"#),
    ("install backup 安裝 備份", r#"<p><b>安裝與備份 / Installation</b></p>
        <p>先備份到其他磁碟。安裝會清除目標磁碟。Back up to another disk first.
        Installation erases the target disk. In nsh use help backup.</p>"#),
    ("update recovery 回復 更新", r#"<p><b>更新 / Updates</b></p>
        <p>先備份並接上電源，再到設定的更新頁。Back up and connect power.
        Use Settings &gt; Update. Confirm the package before applying it.</p>"#),
    ("shell terminal health 終端機 診斷", r#"<p><b>終端機 / Terminal</b></p>
        <p>按 F1 查看命令。Use help -k WORD to search. Run health for a local summary,
        top for process activity and ifconfig for adapter details.</p>"#),
    ("license version 授權 版本", r#"<p>設定的關於頁列出版本及授權。See Settings &gt; About
        or run help licenses in nsh.</p>"#),
];

fn help_page(dst: &mut [u8], query: &[u8]) -> usize {
    let mut used = 0;
    let mut append = |s: &str| {
        if s.len() <= dst.len() - used {
            dst[used..used + s.len()].copy_from_slice(s.as_bytes());
            used += s.len();
        }
    };
    append(concat!("<h1>Novus OS ", env!("NOVUS_VERSION"), " 說明 / Help</h1>"));
    append(r#"<p>在網址列輸入關鍵字。Search in the address bar, e.g.
        <a href="about:help?backup">about:help?backup</a>.
        <a href="about:help">全部主題 / All topics</a></p>"#);
    let mut found = false;
    for &(keywords, html) in HELP_TOPICS {
        if query.is_empty() || [keywords, html].iter().any(|text| {
            text.as_bytes().windows(query.len()).any(|w| w.eq_ignore_ascii_case(query))
        }) {
            append(html);
            found = true;
        }
    }
    if !found {
        append("<p>沒有符合的主題，請改用較短的關鍵字。No results. Try a shorter word.</p>");
    }
    used
}

const FEEDBACK: &str = concat!(
    "<h1>Novus OS ", env!("NOVUS_VERSION"), " 回報問題 / Feedback</h1>",
    r#"<p>這是離線說明頁。點選外部連結才會連線，系統不會自動送出診斷資料。</p>
    <p>This page is offline. Only follow the external link when ready to share.</p>
    <p>請提供版本、硬體型號、重現步驟、預期與實際結果。移除個資和未遮蔽的記錄。</p>
    <p>Include version, hardware, steps, expected and actual results. Redact private information.</p>
    <p><a href="https://github.com/chen-xin-Liam/novus-os/issues/new/choose">開啟 GitHub 回報表單 / Open GitHub issue form</a></p>
    <p>若無法登入，請在其他裝置開啟 github.com/chen-xin-Liam/novus-os/issues/new/choose</p>
    <p>安全問題請依 SECURITY.md 私下回報。For security issues follow SECURITY.md privately.</p>
    <p><a href="about:help">返回說明 / Back to Help</a></p>"#
);

const STOP_CODES: &str = r#"<h1>停止碼 / Stop codes</h1>
    <p>0x0000000A IRQL_NOT_LESS_OR_EQUAL</p>
    <p>0x0000001E KMODE_EXCEPTION_NOT_HANDLED</p>
    <p>0x00000050 PAGE_FAULT_IN_NONPAGED_AREA</p>
    <p>0x000000C2 BAD_POOL_CALLER</p>
    <p>0x000000E3 MANUAL_STOP</p>
    <p>0x00000124 WHEA_UNCORRECTABLE_ERROR</p>
    <p>記下代碼、例外向量和最後的操作，再按 Ctrl+Alt+R 重新啟動。</p>
    <p>Record the stop code, exception vector and last action. After restarting, try dmesg --previous in nsh.</p>
    <p><a href="about:help">返回說明 / Back to Help</a></p>"#;

const ABOUT: &[u8] = b"<h1>Novus Web</h1>\
<p><a href=\x22about:help\x22>Novus OS Help (F1)</a> | <a href=\x22about:feedback\x22>Feedback</a></p>\
<p>\xe8\xbf\x99\xe6\x98\xaf Novus OS \xe7\x9a\x84\xe6\xb5\x8f\xe8\xa7\x88\xe5\x99\xa8\xe3\x80\x82\
\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe9\x87\x8c\xe7\x9b\xb4\xe6\x8e\xa5\xe8\xbe\x93\xe5\x85\xa5\xe5\x9c\xb0\xe5\x9d\x80\xe5\x8d\xb3\xe5\x8f\xaf\xef\xbc\x8chttp:// \xe5\x8f\xaf\xe4\xbb\xa5\xe7\x9c\x81\xe7\x95\xa5\xef\xbc\x8c\
\xe6\x8c\x89\xe5\x9b\x9e\xe8\xbd\xa6\xe6\x88\x96\xe2\x80\x9c\xe5\x89\x8d\xe5\xbe\x80\xe2\x80\x9d\xe9\x94\xae\xe5\xbc\x80\xe5\xa7\x8b\xe5\x8a\xa0\xe8\xbd\xbd\xe3\x80\x82</p>\
<ul><li>SYS_HTTPS \xe8\xb4\x9f\xe8\xb4\xa3 DNS \xe3\x80\x81TLS\xef\xbc\x88https\xef\xbc\x89\xe6\x88\x96\xe6\x98\x8e\xe6\x96\x87 HTTP\xef\xbc\x88http\xef\xbc\x89\xe4\xb8\x8e\xe8\xaf\xb7\xe6\xb1\x82\xe5\x8f\x91\xe9\x80\x81\xef\xbc\x9b</li>\
<li>\xe6\x9c\xac\xe9\xa1\xb5\xe5\xb1\x95\xe5\xbc\x80\xe5\xb1\x82\xe5\x9c\xa8\xe5\xba\x94\xe7\x94\xa8\xe5\x86\x85\xef\xbc\x9a\xe7\x8a\xb6\xe6\x80\x81\xe8\xa1\x8c\xe3\x80\x81 chunked \xe8\xa7\xa3\xe7\xa0\x81\xe3\x80\x81 HTML \xe5\x88\xb0\xe6\x96\x87\xe6\x9c\xac\xe3\x80\x81\xe6\x8d\xa2\xe8\xa1\x8c\xe3\x80\x82</li>\
<li>\xe4\xb8\x8a\xe4\xb8\x8b\xe9\x94\xae\xe6\xbb\x9a\xe5\x8a\xa8\xe4\xb8\x80\xe8\xa1\x8c\xef\xbc\x8cPgUp / PgDn \xe6\x95\xb4\xe5\xb1\x8f\xe7\xbf\xbb\xe9\xa1\xb5\xef\xbc\x8cHome / End \xe5\x88\xb0\xe9\xa6\x96\xe5\xb0\xbe\xef\xbc\x8cF5 \xe9\x87\x8d\xe6\x96\xb0\xe8\xbd\xbd\xe5\x85\xa5\xe3\x80\x82</li>\
<li>\xe5\xb7\xa5\xe5\x85\xb7\xe6\xa0\x8f\xe7\x9a\x84 &lt; &gt; \xe6\x88\x96\xe5\xb7\xa6\xe5\x8f\xb3\xe9\x94\xae\xe5\x9b\x9e\xe9\x80\x80\xe4\xb8\x8e\xe5\x89\x8d\xe8\xbf\x9b\xe3\x80\x82</li></ul>\
<p>\xe5\xa6\x82\xe6\x9e\x9c\xe7\xbd\x91\xe7\xbb\x9c\xe6\x88\x96\xe8\xaf\x81\xe4\xb9\xa6\xe9\x93\xbe\xe4\xb8\x8d\xe5\x8f\xaf\xe7\x94\xa8\xef\xbc\x8c\
\xe9\xa1\xb5\xe9\x9d\xa2\xe4\xbc\x9a\xe5\x81\x9c\xe5\x9c\xa8\xe8\xbf\x99\xe9\x87\x8c\xe8\x80\x8c\xe4\xb8\x8d\xe4\xbc\x9a\xe7\xa9\xba\xe7\x99\xbd\xe3\x80\x82</p>\
<p><a href=\x22about:keys\x22>\xe6\x9f\xa5\xe7\x9c\x8b\xe5\x85\xa8\xe9\x83\xa8\xe5\xbf\xab\xe6\x8d\xb7\xe9\x94\xae</a></p>";

/* A second built-in page, reachable only by following the link above: it is
 * how a link gets exercised with no network at all. */
const ABOUT_KEYS: &[u8] = b"<h1>\xe5\xbf\xab\xe6\x8d\xb7\xe9\x94\xae</h1><p>\xe4\xb8\x8b\xe9\x9d\xa2\xe8\xbf\x99\xe4\xba\x9b\xe9\x94\xae\xe5\x9c\xa8\xe4\xbb\xbb\xe4\xbd\x95\xe9\xa1\xb5\xe9\x9d\xa2\xe9\x83\xbd\xe6\x9c\x89\xe6\x95\x88\xe3\x80\x82</p><ul><li>\xe5\x9b\x9e\xe8\xbd\xa6\xef\xbc\x9a\xe5\x89\x8d\xe5\xbe\x80\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe9\x87\x8c\xe7\x9a\x84\xe5\x9c\xb0\xe5\x9d\x80</li><li>Esc\xef\xbc\x9a\xe5\x8f\x96\xe6\xb6\x88\xe5\x9c\xb0\xe5\x9d\x80\xe6\xa0\x8f\xe7\x9a\x84\xe7\xbc\x96\xe8\xbe\x91\xef\xbc\x8c\xe5\x9b\x9e\xe5\x88\xb0\xe9\xa1\xb5\xe9\x9d\xa2</li><li>\xe4\xb8\x8a\xe4\xb8\x8b\xe9\x94\xae\xef\xbc\x9a\xe6\xbb\x9a\xe5\x8a\xa8\xe4\xb8\x80\xe8\xa1\x8c</li><li>PgUp / PgDn\xef\xbc\x9a\xe6\x95\xb4\xe5\xb1\x8f\xe7\xbf\xbb\xe9\xa1\xb5</li><li>Home / End\xef\xbc\x9a\xe5\x88\xb0\xe9\xa6\x96\xe5\xb0\xbe</li><li>F5\xef\xbc\x9a\xe9\x87\x8d\xe6\x96\xb0\xe8\xbd\xbd\xe5\x85\xa5\xe5\xbd\x93\xe5\x89\x8d\xe9\xa1\xb5</li><li>\xe5\xb7\xa6\xe5\x8f\xb3\xe9\x94\xae\xef\xbc\x9a\xe5\x90\x8e\xe9\x80\x80 / \xe5\x89\x8d\xe8\xbf\x9b</li><li>\xe7\x82\xb9\xe5\x87\xbb\xe5\xb8\xa6\xe4\xb8\x8b\xe5\x88\x92\xe7\xba\xbf\xe7\x9a\x84\xe6\x96\x87\xe5\xad\x97\xef\xbc\x9a\xe8\xb7\x9f\xe9\x9a\x8f\xe9\x93\xbe\xe6\x8e\xa5</li></ul><p><a href=\x22about:novus\x22>\xe5\x9b\x9e\xe5\x88\xb0\xe5\x86\x85\xe7\xbd\xae\xe9\xa1\xb5\xe9\x9d\xa2</a></p>";

/* "http://host?q" is an ordinary URL: the query hangs off "/" and the server
 * has to see a request target. split_url() cuts the authority at '/' alone, so
 * the '?' was read as part of the host name ("8004?probe=1" is not a port) and
 * the address was refused before a socket was ever opened. Put the implied
 * path in first; a URL with no room for that one byte was already too long to
 * be a request. */
fn insert_root_path(buf: &mut [u8; URL_MAX], n: usize) -> usize {
    let b = &buf[..n];
    let start = if b.len() >= 8 && b[..8].eq_ignore_ascii_case(b"https://") {
        8
    } else if b.len() >= 7 && b[..7].eq_ignore_ascii_case(b"http://") {
        7
    } else {
        return n;
    };
    let mut q = start;

    while q < n && buf[q] != b'/' && buf[q] != b'?' {
        q += 1;
    }
    if q >= n || buf[q] != b'?' {
        return n; /* the authority is already followed by a path */
    }
    if n + 1 >= URL_MAX {
        return n;
    }
    buf.copy_within(q..n, q + 1);
    buf[q] = b'/';
    n + 1
}

/* The bar and the current history entry name the address that is actually being
 * requested. Used once, right before a search URL replaces what was typed: on a
 * page that never loads the bar still shows the search that was asked for,
 * which is also what F5 re-runs. (The load path rewrites the same two fields for
 * redirects; see the block before `final_url`.) */
fn bar_set(p: &mut Page, url: &[u8]) {
    let n = url.len();

    p.url_len = n;
    p.url[..n].copy_from_slice(url);
    p.url[n] = 0;
    if p.hcount > 0 {
        let dst = hist_url(p.hpos);
        dst[..n].copy_from_slice(url);
        dst[n] = 0;
        hist_set_len(p.hpos, n as u16);
    }
}

/* A followed `Refresh:`/meta redirect lands the user on a new address the same
 * way a 3xx does: the bar and the current history entry take the target (Back
 * goes to the page before the chain, not to the stub), and the caret moves to
 * the end so a later edit cannot insert inside the old URL. */
fn set_nav_url(p: &mut Page, url: &[u8]) {
    bar_set(p, url);
    p.caret = p.url_len;
}

/* One user navigation: the refresh budget starts over here. Every internal
 * re-entry (a followed refresh) goes through load_inner, so it spends from the
 * same budget instead of resetting it and looping forever. */
/* Fetch the stylesheets and scripts the first pass found. Each resource gets
 * one bounded request chain; a missing asset simply leaves the page unstyled
 * rather than hiding the document itself.
 *
 * A stylesheet or script is often *not* at the address the page names: CDNs
 * and http->https front ends answer `302` with the real asset in `Location`,
 * and short-lived signed URLs do the same. The document loader has followed
 * those since the redirect work, but this path used to stop at the first
 * non-200: it handed the redirect stub (`Moved Permanently`, three bytes of
 * text) to `parse_css()`, so the page rendered unstyled and the address
 * looked fine - the failure was invisible unless the site was known to be
 * styled. Follow the same `Location` chain here, bounded by MAX_REDIRECTS,
 * and keep absorbing cookies on every hop (each hop is a response of its
 * own, RFC 6265 5.3). */
fn load_resources(base: &str) {
    unsafe {
        let count = *core::ptr::addr_of!(NRES);
        for i in 0..count {
            let rl = *core::ptr::addr_of!(RES_LEN).cast::<u16>().add(i) as usize;
            let url = core::str::from_utf8(&RES_URL[i][..rl]).unwrap_or("");
            let mut cur = [0u8; URL_MAX];
            let Some(mut cur_len) = resolve_url(base, url, &mut cur) else { continue };
            let mut hops = 0usize;
            loop {
                let full = core::str::from_utf8(&cur[..cur_len]).unwrap_or("");
                let Some((host, path, port, tls)) = split_url(full) else { break };
                let buf = sub();
                let rc = fetch(host, path, port, tls, buf);
                if rc < 0 { break; }
                let got = rc as usize;
                /* Any response may set cookies, stylesheets and scripts included
                 * (RFC 6265 5.3 looks at the response, not at the document). A
                 * site that rotates its session id on a subresource used to keep
                 * the stale value until the next navigation. */
                cookie_absorb(host, path, tls, &buf[..got]);
                /* A redirect answers *where* the asset is, not what it is. The
                 * target is resolved against the URL that was just fetched, so
                 * a relative `Location: real.css` on a CDN hop lands next to
                 * that hop's directory. Bounded: a chain that never ends must
                 * not hold the page hostage. */
                if let Some((_, loc)) = http_head::redirect(&buf[..got]) {
                    if hops >= MAX_REDIRECTS { break; }
                    hops += 1;
                    let Ok(l) = core::str::from_utf8(loc) else { break };
                    let mut nxt = [0u8; URL_MAX];
                    let Some(n) = resolve_url(full, l, &mut nxt) else { break };
                    /* A Location may name a host with non-ASCII letters; the
                     * request line needs its ASCII form, same as documents. */
                    let Some(n) = ascii_url(&mut nxt, n) else { break };
                    cur = nxt;
                    cur_len = n;
                    continue;
                }
                let Some((_, body_at, chunked)) = http_head::split(&buf[..got]) else { break };
                let body_len =
                    if chunked { dechunk(buf, body_at, got - body_at) } else { got - body_at };
                if body_at + body_len > got { break; }
                /* 外链 CSS/JS 同样会被服务器 gzip/deflate 压缩（请求头里就带着
                 * Accept-Encoding）；以前直接把压缩字节交给 parse_css/JS，现代
                 * 站点的样式表几乎全是 gzip，于是页面等于没有样式。解压到独立
                 * 的 RES_PLAIN，不碰页面正文正指着的 PLAIN/DECODED。 */
                let src: &mut [u8] = if let Some(enc) =
                    http_head::value(&buf[..got], b"content-encoding:")
                {
                    if inflate::is_encoded(enc) {
                        match inflate::decode_body_fill(enc, &buf[body_at..body_at + body_len],
                                                        res_plain()) {
                            Some((n, cut)) => {
                                if cut { sys::write(b"[APP] resource truncated at cap\n"); }
                                &mut res_plain()[..n]
                            }
                            None => break,
                        }
                    } else {
                        &mut buf[body_at..body_at + body_len]
                    }
                } else {
                    &mut buf[body_at..body_at + body_len]
                };
                let kind = *core::ptr::addr_of!(RES_KIND).cast::<u8>().add(i);
                if kind == 1 {
                    /* 外链样式表同样要先摘注释（与内联 <style> 同一条理由：
                     * 注释里的 `}` 会让块提前结束、注释里的 `;` 会切碎声明）。 */
                    let kept = html_css_decl::strip_comments_in_place(src);
                    parse_css(&src[..kept]);
                } else if kind == 2 {
                    js_append(src);
                }
                break;
            }
        }
    }
}
fn load(w: &mut wm::Win, p: &mut Page) {
    unsafe { AUTO_DEPTH = 0; }
    load_inner(w, p);
}

fn load_inner(w: &mut wm::Win, p: &mut Page) {
    /* The address is copied out of the page record first: the load then
     * mutates that record (status, detail, scroll) while the parsed host and
     * path borrow this stack copy. */
    let mut ubuf = [0u8; URL_MAX];
    let mut sbuf = [0u8; URL_MAX];
    let mut un = p.url_len.min(URL_MAX);

    ubuf[..un].copy_from_slice(&p.url[..un]);
    /* Cleared before anything can fail: a page that dies on the way keeps no
     * link base from the page before it. */
    p.base_len = 0;
    /* Same for the "explain the empty body" flag: only the document that
     * asked for an empty body (`about:blank`) clears it, and the next load
     * has to start from the default again. */
    p.body_msg = true;
    /* ASCII whitespace around a typed address is not part of it: every browser
     * trims it, because the most common way to get one is a copy-paste that
     * brought a trailing space or newline along. The rule itself lives in
     * url::trim_url_space() so the host test can drive it with the bytes a
     * paste actually carries. The bar and the history entry are rewritten to
     * the trimmed form so a reload stays consistent. */
    un = trim_url_space(&mut ubuf, un);
    if un != p.url_len {
        p.url_len = un;
        p.url[..un].copy_from_slice(&ubuf[..un]);
        p.url[un] = 0;
        if p.hcount > 0 {
            let dst = hist_url(p.hpos);
            dst[..un].copy_from_slice(&ubuf[..un]);
            dst[un] = 0;
            hist_set_len(p.hpos, un as u16);
        }
    }
    /* Address bar, then search box: a word or a phrase that is not an address
     * goes to the default engine (url::SEARCH_BASE, Bing). This is decided
     * before ensure_scheme() because that one answers "http://bing", which then
     * dies in DNS - the browser used to accept text in its bar and report
     * "cannot parse that address", blaming the user for the only thing the bar
     * could not do. A scheme the user did type (ftp:, mailto:, about:) is left
     * to the branches below, which say precisely what is unsupported. */
    if un > 0 {
        let typed = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
        let address = strip_prefix_ci(typed, b"about:").is_some()
            || scheme_of(typed).is_some()
            || looks_like_address(&ubuf[..un]);

        if !address {
            let Some(n) = search_url(&ubuf[..un], &mut sbuf) else {
                p.ok = false;
                p.status = ui::l("搜索词过长", "Search phrase too long");
                set_detail(p, "");
                p.nlines = 0;
                return;
            };
            ubuf[..n].copy_from_slice(&sbuf[..n]);
            un = n;
            bar_set(p, &ubuf[..un]);
        }
    }
    let (un2, sfix) = ensure_scheme(&mut ubuf, un);
    un = un2;
    if sfix == SCHEME_UNKNOWN {
        p.ok = false;
        p.status = ui::l("不支持的协议，只支持 http 与 https", "Unsupported scheme: only http and https");
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    if sfix == SCHEME_NOROOM {
        p.ok = false;
        p.status = ui::l("地址过长", "Address too long");
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    un = insert_root_path(&mut ubuf, un);
    /* A typed address can carry dot segments too ("http://h/a/../b"), and the
     * address bar must end up showing what was fetched. */
    un = norm_url(&mut ubuf, un);
    /* A host name typed the way it is written ("中文.example") cannot go on the
     * wire as UTF-8: DNS and the Host header carry ASCII, so it becomes its
     * punycode form here, after the address is final and before any request is
     * built. The bar keeps what the user typed; only the request changes. */
    match ascii_url(&mut ubuf, un) {
        Some(k) => un = k,
        None => {
            p.ok = false;
            p.status = ui::l(
                "域名无法转换为 ASCII",
                "Host name is not encodable as ASCII",
            );
            set_detail(p, "");
            p.nlines = 0;
            return;
        }
    }
    let url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");

    /* The title names what is on screen. Until the document supplies its own
     * <title>, show the address that is being opened: a load that dies here
     * (unknown built-in page, unsupported scheme, DNS, TLS) leaves an empty
     * page, and the window used to keep the title of the page before it - so
     * after `about:key` the title still read `about:blank`. */
    if !url.is_empty() {
        w.set_title(url);
    }

    p.scroll = 0;
    link_reset();
    css_reset();
    if let Some(rest) = strip_prefix_ci(url, b"about:") {
        /* Which built-in page this address names. The old code had exactly
         * two answers - keys or everything else - so `about:blank` rendered
         * the welcome page under the label `about:novus`, and any typo
         * ("about:key") did the same: a page that loaded and a name that does
         * not exist looked identical. `about:blank` is the empty document a
         * browser has to have (it is what tools and tests point at), so it is
         * a real page here, and a name that is not in the table is refused. */
        let which = about_page(rest);
        if which == ABOUT_PAGE_NONE {
            p.ok = false;
            p.status = ui::l("没有这个内置页面", "No such built-in page");
            set_detail(p, "");
            p.nlines = 0;
            return;
        }
        p.ok = true;
        p.status = ui::l("内置页面", "Built-in page");
        set_detail(p, match which {
            ABOUT_PAGE_KEYS => "about:keys",
            ABOUT_PAGE_BLANK => "about:blank",
            ABOUT_PAGE_HELP => "about:help",
            ABOUT_PAGE_FEEDBACK => "about:feedback",
            ABOUT_PAGE_STOP => "about:stop",
            _ => "about:novus",
        });
        if which == ABOUT_PAGE_BLANK {
            /* Nothing to strip and nothing to wrap: the document is empty.
             * The body stays blank on purpose - the strip at the bottom is
             * where the page says what it is. */
            p.nlines = 0;
            p.scroll = 0;
            p.body_msg = false;
            w.set_title("about:blank");
            return;
        }
        w.set_title(ui::l("Novus 浏览器", "Novus Web"));
        let mut help = [0u8; 4096];
        let page = match which {
            ABOUT_PAGE_KEYS => ABOUT_KEYS,
            ABOUT_PAGE_HELP => {
                let query = strip_prefix_ci(rest, b"help?").unwrap_or("").trim();
                let n = help_page(&mut help, query.as_bytes());
                &help[..n]
            }
            ABOUT_PAGE_FEEDBACK => FEEDBACK.as_bytes(),
            ABOUT_PAGE_STOP => STOP_CODES.as_bytes(),
            _ => ABOUT,
        };
        let mut t = text();
        let tl = strip_html(page, &mut t, false);
        p.nlines = wrap(w, &t[..tl], body_w());
        p.scroll = 0;
        scroll_to_frag(p, &ubuf[..un]);
        return;
    }
    if strip_scheme(url).is_none() {
        p.ok = false;
        p.status = if un == 0 {
            ui::l("请输入地址", "Type an address")
        } else {
            ui::l("地址无法解析", "Cannot parse that address")
        };
        set_detail(p, "");
        p.nlines = 0;
        return;
    }
    /* IPv6 字面量: 这一层的网栈只有 IPv4 (kernel/trap.c 的 host 解析只认点分
     * 十进制), 而 "[::1]:8000" 进 split_url 会被 rfind(':') 当成坏端口, 用户看到
     * 的是"地址无法解析" - 像是自己写错了. 明确说清这一层不支持, 而不是让一个
     * 合法地址背锅。 */
    if let Some((rest, _, _)) = strip_scheme(url) {
        if rest.starts_with('[') {
            p.ok = false;
            p.status = ui::l("暂不支持 IPv6 地址", "IPv6 addresses are not supported yet");
            set_detail(p, "");
            p.nlines = 0;
            return;
        }
    }
    p.status = ui::l("正在加载…", "Loading…");
    let buf = raw();
    let mut hops = 0usize;
    /* Each of these is written once, on the iteration that ends the redirect
     * chain, so none of them needs `mut` - the compiler said so and warning
     * noise in this build is how a real one gets missed. */
    let code: i32;
    let body_at: usize;
    let chunked: bool;
    let mut got: usize;

    loop {
        let url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
        let Some((host, path, port, tls)) = split_url(url) else {
            p.ok = false;
            p.status = ui::l("地址无法解析", "Cannot parse that address");
            set_detail(p, "");
            p.nlines = 0;
            return;
        };

        if hops == 0 {
            /* While loading, and on every failure path below, the title bar
             * names the host being fetched. Without this a failed load left the
             * previous page's title over an empty body, which reads as "that
             * page is still here". A rendered page replaces it with <title>. */
            w.set_title(host);
            set_detail(p, host);
            draw(w, p);
        }
        let rc = fetch(host, path, port, tls, buf);

        if rc < 0 {
            p.ok = false;
            p.status = match rc {
                -2 => ui::l("地址过长", "Address too long"),
                /* The kernel resolves the name before it opens a socket, and a
                 * name that does not resolve is not the same failure as a dead
                 * link or a certificate the bundle cannot chain. It came back
                 * as a bare -1 until now, so the bar blamed the network for a
                 * typo in the host or a link that simply has no resolver. */
                -3 => ui::l(
                    "域名解析失败",
                    "Host name did not resolve",
                ),
                _ => ui::l("连接失败：网络或证书链不可用", "Connection failed: network or CA bundle"),
            };
            p.nlines = 0;
            return;
        }
        got = rc as usize;
        cookie_absorb(host, path, tls, &buf[..got]);
        let Some((c, b, ch)) = http_head::split(&buf[..got]) else {
            p.ok = false;
            p.status = ui::l("响应不是 HTTP", "Response is not HTTP");
            p.nlines = 0;
            return;
        };
        /* 301/302/303/307/308 carry no page: the body is at best a short
         * "moved here" stub, so rendering it left the window blank under a
         * "Done" status. Follow the Location instead, up to a bounded chain.
         *
         * *Which* 3xx may be followed is `http_head::redirect()`'s job, not a
         * second copy of `300 <= c < 400` here. That range test also caught
         * 300 (Multiple Choices names several targets; the body chooses, not
         * us), 304 (a cache revalidation answer with no body and no target)
         * and the deprecated 305 / unused 306, and any non-standard 309..399 -
         * a single Location header was enough to send the browser to an
         * address the server never named as the successor. The asset loader
         * already used the shared rule, so the same response meant two
         * different things depending on who asked for it. */
        if let Some((_, loc)) = http_head::redirect(&buf[..got]) {
            /* The chain bound is the only reason to ignore a followable code;
             * the status line below names that case instead of following
             * forever. */
            if hops < MAX_REDIRECTS {
                let mut nbuf = [0u8; URL_MAX];
                let mut next: Option<usize> = None;
                let mut bad_host = false;

                if let Ok(l) = core::str::from_utf8(loc) {
                    next = resolve_url(url, l, &mut nbuf);
                    /* A Location can name a host in its own script as well, so
                     * the same mapping runs here: otherwise one redirect takes
                     * the request back to a UTF-8 host name. */
                    if let Some(n) = next {
                        match ascii_url(&mut nbuf, n) {
                            Some(k) => next = Some(k),
                            None => {
                                next = None;
                                bad_host = true;
                            }
                        }
                    }
                    if bad_host {
                        p.ok = false;
                        p.status = ui::l(
                            "重定向到的域名无法转换为 ASCII",
                            "Redirect host is not encodable as ASCII",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
                    /* A redirect to a scheme this browser cannot fetch is a
                     * definite stop, not a page to render: the stub body of a
                     * 302 says nothing, and rendering it put the user on a
                     * blank page under "Done". */
                    if next.is_none() && scheme_of(l).is_some() {
                        p.ok = false;
                        p.status = ui::l(
                            "重定向到不受支持的协议",
                            "Redirected to an unsupported scheme",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
                }
                if let Some(n) = next {
                    ubuf[..n].copy_from_slice(&nbuf[..n]);
                    un = n;
                    hops += 1;
                    p.status = ui::l("正在跟随重定向…", "Following a redirect…");
                    set_detail(p, "");
                    draw(w, p);
                    continue;
                }
            }
        }
        code = c;
        body_at = b;
        chunked = ch;
        break;
    }

    /* The bar names the page that is actually on screen, so a chain leaves the
     * final address behind. The history entry is rewritten instead of added:
     * Back goes to the page before the chain, not to its first hop. */
    if un != p.url_len || ubuf[..un] != p.url[..p.url_len] {
        p.url_len = un;
        p.url[..un].copy_from_slice(&ubuf[..un]);
        p.url[un] = 0;
        if p.hcount > 0 {
            let dst = hist_url(p.hpos);
            dst[..un].copy_from_slice(&ubuf[..un]);
            dst[un] = 0;
            hist_set_len(p.hpos, un as u16);
        }
    }
    let final_url = core::str::from_utf8(&ubuf[..un]).unwrap_or("");
    /* A redirect chain rewrote the address, so put the caret at its end: an
     * edit that starts right after a page loads must not insert in the middle
     * of the old URL. */
    p.caret = p.url_len;
    let host = split_url(final_url).map(|(h, _, _, _)| h).unwrap_or("");
    let mut body_len = if chunked {
        dechunk(buf, body_at, got - body_at)
    } else {
        got - body_at
    };
    /* A server answering our Accept-Encoding (or one that compresses without
     * waiting to be asked) sends deflate/gzip. Painting those bytes as text is
     * a wall of mojibake with no title and no links; decoding here is also what
     * lets the 16 KB response buffer carry a whole page rather than one
     * screen. A body that claims to be compressed and then fails to decode is
     * an error to report, not binary to render. */
    let mut body: &[u8] = &buf[body_at..body_at + body_len];
    if let Some(enc) = http_head::value(&buf[..got], b"content-encoding:") {
        if inflate::is_encoded(enc) {
            let scr = plain();
            /* Truncating at the 16 KB page buffer is the normal case for a
             * compressed page, not an error: what is left is exactly what the
             * window can show. */
            match inflate::decode_body_fill(enc, body, scr) {
                Some((n, cut)) => {
                    body = &scr[..n];
                    body_len = n;
                    if cut {
                        sys::write(b"[APP] http body truncated at cap\n");
                    }
                }
                None => {
                    p.ok = false;
                    p.status = ui::l("正文解压失败", "Could not decompress the page body");
                    set_detail(p, "");
                    p.nlines = 0;
                    return;
                }
            }
        }
    }
    /* A Chinese page that says it is GB2312/GBK is not UTF-8 and never was:
     * the body is decoded before anything reads it (the refresh target, the
     * <title>, the link table and the text all come from these bytes). A body
     * that is valid UTF-8 despite the declaration is left alone - servers do
     * put `charset=gb2312` on pages they encode as UTF-8, and mis-decoding
     * those would break pages that render correctly today.
     *
     * Only the head is handed over for the header half of the decision: the
     * whole response used to go in, so a GB2312 page whose own prose mentioned
     * "charset=utf-8" (an encoding tutorial, a JS string, a help comment) was
     * read as UTF-8 and skipped the transcode - the header scan found the word
     * in the body first. A `Content-Type` that really names a charset still
     * wins, because the head is where it lives. */
    /* 字节序标记优先于任何声明：Windows 编辑器存出来的「Unicode」页面是
     * UTF-16，整份正文没有几个 0x00 之外的 ASCII 字节，按 UTF-8 画就是满屏
     * 乱码；带 BOM 的 UTF-8 页面则会在第一行前面多出一个 U+FEFF —— 字体里
     * 没有这个字形，但它照样占一格，标题因此整体右移一格。BOM 只在正文最
     * 前面算数，正文中间的 EF BB BF 是零宽空格，照常留给绘制层。 */
    let bom = charset::bom(body);
    if bom == charset::BOM_UTF16LE || bom == charset::BOM_UTF16BE {
        let scr = decoded();
        let n = charset::utf16_to_utf8(
            &body[charset::bom_len(bom)..],
            bom == charset::BOM_UTF16BE,
            scr,
        );
        body = &scr[..n];
        body_len = n;
    } else if bom == charset::BOM_UTF8 {
        body = &body[charset::bom_len(bom)..];
        body_len -= charset::bom_len(bom);
    }
    let head_for_charset: &[u8] = match http_head::response_head(&buf[..got]) {
        Some((head_start, head_end, _)) => &buf[head_start..head_end],
        None => &buf[..got],
    };
    if charset::declared(head_for_charset, body) && core::str::from_utf8(body).is_err() {
        let scr = decoded();
        let n = charset::to_utf8(body, scr);
        body = &scr[..n];
        body_len = n;
    }
    /* PHP answers a redirect with 200 and puts the target in a `Refresh:`
     * header or a `<meta http-equiv=refresh>` in the body; every "正在跳转…"
     * stub from Discuz/phpBB is this shape, and it carries no link to click.
     * Rendering the stub left the user parked on it forever. A delay of 0
     * means "now"; a page that asks to wait is left on screen, because there
     * is no timer here and jumping over a page the site meant to show for a
     * few seconds is worse than staying on it. */
    if code >= 200 && code < 300 {
        /* meta 那条通道要把属性值里的字符引用解掉（`&amp;` 不是地址的一部分），
         * 所以目标写在一块调用方的缓冲里；头那条通道的值本来就是裸地址。 */
        let mut meta = [0u8; URL_MAX];
        let want = http_head::value(&buf[..got], b"refresh:")
            .and_then(html_redirect::parse_refresh)
            .filter(|v| v.0 == 0 && !v.1.is_empty())
            .map(|v| v.1)
            .or_else(|| {
                html_redirect::meta_target(body, &mut meta).map(|n| &meta[..n])
            });
        if let Some(target) = want {
            if let Ok(link) = core::str::from_utf8(target) {
                let mut rbuf = [0u8; URL_MAX];
                if let Some(off) = resolve_url(final_url, link, &mut rbuf) {
                    let depth = unsafe { AUTO_DEPTH };
                    if depth >= MAX_REFRESH {
                        p.ok = false;
                        p.status = ui::l(
                            "自动跳转次数过多",
                            "Too many automatic redirects",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    }
                    let Some(n) = ascii_url(&mut rbuf, off) else {
                        p.ok = false;
                        p.status = ui::l(
                            "跳转地址的域名无法转换为 ASCII",
                            "Refresh target host is not encodable as ASCII",
                        );
                        set_detail(p, "");
                        p.nlines = 0;
                        return;
                    };
                    unsafe { AUTO_DEPTH = depth + 1; }
                    set_nav_url(p, &rbuf[..n]);
                    p.status = ui::l("正在跳转…", "Following the page's redirect…");
                    draw(w, p);
                    load_inner(w, p);
                    return;
                }
            }
        }
    }
    /* `<base href>`：页面用一行声明把所有相对链接的根挪到别处。不信这一行
     * 的话，同一份模板发在两个深度上（首页在 `/b/`、文档在 `/deep/sub/`）时，
     * `href="a.html"` 一律按页面自己那一级解析，链接整批指到不存在的文件。
     * base 本身也可能是相对的，仍按文档地址解析；解析不出来或域名不能转成
     * ASCII 就当没有声明——退回页面地址是旧行为，不会更糟。 */
    p.base_len = 0;
    {
        let mut bh = [0u8; URL_MAX];
        let bn = html_tag::base_href(body, &mut bh);

        if bn > 0 {
            if let Ok(link) = core::str::from_utf8(&bh[..bn]) {
                let mut rbuf = [0u8; URL_MAX];
                if let Some(off) = resolve_url(final_url, link, &mut rbuf) {
                    if let Some(off) = ascii_url(&mut rbuf, off) {
                        p.base[..off].copy_from_slice(&rbuf[..off]);
                        p.base_len = off;
                    }
                }
            }
        }
    }
    /* The title bar names the page; a page without a usable title is named by
     * its host, which is what the address already shows. */
    let mut tb = [0u8; 32];
    let tn = page_title(body, &mut tb);
    let title = if tn > 0 {
        core::str::from_utf8(&tb[..tn]).unwrap_or(host)
    } else {
        host
    };
    w.set_title(title);
    let mut t = text();
    /* `body` 在这里必须保持上面解压/转码之后的切片：再从 `buf` 按 `body_len`
     * 切一次是用「转码后的长度」去量「转码前的原始字节」，UTF-16/GBK 页面因
     * 此又退回原始字节，正文变成空白或乱码（标题走的是另一个变量，所以只有
     * 正文坏，字节数还是转码后的数）。 */

    /* Pass one finds inline CSS/JS and <link>/<script src> URLs; pass two
     * paints with the rules now known. A stylesheet after the body therefore
     * still styles the body, the way the browser would apply a document's
     * complete style sheet before laying it out. */
    let _ = strip_html(body, &mut t, false);
    load_resources(final_url);
    /* 注释要在解析之前摘掉：`parse_css()` 只在规则之间跳注释，进了
     * `{ … }` 之后正文是按 `;` 切的，`/* 说明 */ text-align:center` 会
     * 变成一个属性名叫 `/* 说明 */ text-align` 的声明被整条丢掉；注释里的
     * `}` 还会让块提前结束。CSS Syntax 里注释就是空白，摘掉不影响别的语义。
     * `<style>` 已经全部收进 CSS_SRC，所以跨块的半个注释在这里也已完整。 */
    unsafe {
        let len = *core::ptr::addr_of!(CSS_LEN);
        let p = core::ptr::addr_of_mut!(CSS_SRC).cast::<u8>();
        let s = core::slice::from_raw_parts_mut(p, len);
        let kept = html_css_decl::strip_comments_in_place(s);
        let s = core::slice::from_raw_parts(p as *const u8, kept);
        parse_css(s);
    }
    let tl = strip_html(body, &mut t, true);
    unsafe { *core::ptr::addr_of_mut!(PAGE_TLEN) = tl; }
    run_js(w, p);
    let tl = unsafe { *core::ptr::addr_of!(PAGE_TLEN) };    p.nlines = wrap(w, &t[..tl], body_w());
    p.ok = code >= 200 && code < 300;
    /* A typed or linked "page.html#part2" opens on the anchor, not on the
     * first line: the anchor table was just filled by strip_html(). */
    if !scroll_to_frag(p, &ubuf[..un]) {
        p.scroll = 0;
    }

    let mut d = [0u8; 64];
    let mut n = 0;
    n += digits(code.max(0) as u64, &mut d[n..]);
    d[n] = b' ';
    n += 1;
    n += digits(body_len as u64, &mut d[n..]);
    d[n] = b' ';
    n += 1;
    let n2 = copy_str(&mut d[n..], ui::l("字节", "bytes"));
    n += n2;
    d[n] = b' ';
    n += 1;
    let hn = host.len().min(48);
    d[n..n + hn].copy_from_slice(&host.as_bytes()[..hn]);
    n += hn;
    p.detail_len = copy_str(&mut p.detail, core::str::from_utf8(&d[..n]).unwrap_or(""));
    p.status = if p.ok {
        ui::l("已完成", "Done")
    } else if code >= 300 && code < 400 {
        /* A 3xx that reached the painter was not followed, and "Redirect
         * without a Location" was the only thing we used to say. Three
         * different answers share this path: 304 is a revalidation reply and
         * this browser keeps no cache to revalidate, 300/305/306 and the
         * non-standard 3xx are statuses the shared rule refuses on purpose,
         * and a followable code may simply have run out of hops. */
        if code == 304 {
            ui::l("页面未修改，本地没有缓存", "Not modified, and nothing is cached")
        } else if !matches!(code, 301 | 302 | 303 | 307 | 308) {
            ui::l(
                "服务器返回的重定向不能自动跟随",
                "This redirect status cannot be followed",
            )
        } else if hops >= MAX_REDIRECTS {
            ui::l("重定向次数过多", "Too many redirects")
        } else if http_head::value(&buf[..got], b"location:")
            .map(|v| v.is_empty())
            .unwrap_or(true)
        {
            ui::l("重定向缺少 Location", "Redirect without a Location")
        } else {
            ui::l("重定向地址无法解析", "Redirect address could not be parsed")
        }
    } else {
        ui::l("服务器返回错误", "The server returned an error")
    };
}

/* ---- a deliberately small JavaScript subset --------------------------- *
 * Enough for the scripts that ship with a static page: variables, string
 * concatenation, document.write, alert/console.log and DOM text/style writes
 * through getElementById. Anything else is logged and ignored rather than
 * failing the whole page load. */
fn js_get_var(name: &[u8]) -> Option<(usize, usize)> {
    unsafe {
        let n = *core::ptr::addr_of!(NJVAR);
        for i in 0..n {
            let v = &*core::ptr::addr_of!(JS_VARS).cast::<JsVar>().add(i);
            let nl = v.name_len as usize;
            if nl == name.len() && eq_ci(&v.name[..nl], name) {
                return Some((i, v.val_len as usize));
            }
        }
    }
    None
}

fn js_var_value(name: &[u8], out: &mut [u8]) -> Option<usize> {
    let (i, n) = js_get_var(name)?;
    unsafe {
        let v = &*core::ptr::addr_of!(JS_VARS).cast::<JsVar>().add(i);
        let take = n.min(out.len());
        out[..take].copy_from_slice(&v.val[..take]);
        Some(take)
    }
}

fn js_set_var(name: &[u8], val: &[u8]) {
    if name.is_empty() || name.len() > 16 { return; }
    unsafe {
        if let Some((i, _)) = js_get_var(name) {
            let v = &mut *core::ptr::addr_of_mut!(JS_VARS).cast::<JsVar>().add(i);
            let n = val.len().min(JS_VAL_MAX);
            v.val[..n].copy_from_slice(&val[..n]);
            v.val_len = n as u8;
            return;
        }
        let i = *core::ptr::addr_of!(NJVAR);
        if i >= JS_VAR_MAX { return; }
        let v = &mut *core::ptr::addr_of_mut!(JS_VARS).cast::<JsVar>().add(i);
        v.name[..name.len()].copy_from_slice(name);
        v.name_len = name.len() as u8;
        let n = val.len().min(JS_VAL_MAX);
        v.val[..n].copy_from_slice(&val[..n]);
        v.val_len = n as u8;
        *core::ptr::addr_of_mut!(NJVAR) = i + 1;
    }
}

fn dom_find(name: &[u8]) -> Option<usize> {
    unsafe {
        let n = *core::ptr::addr_of!(NID);
        for i in 0..n {
            let d = &*core::ptr::addr_of!(IDS).cast::<DomId>().add(i);
            let nl = d.name_len as usize;
            if nl == name.len() && eq_ci(&d.name[..nl], name) { return Some(i); }
        }
    }
    None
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
            b'&' => {
                let before = n;
                decode_entity(src, &mut i, out, &mut n);
                if n == before { out[n] = b'&'; n += 1; }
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

fn dom_replace(idx: usize, val: &[u8], as_html: bool) {
    let mut buf = [0u8; 512];
    let frag_len = if as_html { html_fragment(val, &mut buf) } else { 0 };
    let text = if as_html { &buf[..frag_len] } else { val };
    if text.len() >= TEXT_CAP { return; }
    unsafe {
        let tlen = *core::ptr::addr_of!(PAGE_TLEN);
        let d = &*core::ptr::addr_of!(IDS).cast::<DomId>().add(idx);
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
            let text_src = core::ptr::addr_of!(TEXT).cast::<u8>().add(b);
            let text_dst = core::ptr::addr_of_mut!(TEXT).cast::<u8>().add(to);
            let style_src = core::ptr::addr_of!(STYLE).cast::<u8>().add(b);
            let style_dst = core::ptr::addr_of_mut!(STYLE).cast::<u8>().add(to);
            core::ptr::copy(text_src, text_dst, count);
            core::ptr::copy(style_src, style_dst, count);
        }
        TEXT[a..a + new].copy_from_slice(text);
        for k in a..a + new { STYLE[k] = 0; }
        let nt = (tlen as isize + delta) as usize;
        *core::ptr::addr_of_mut!(PAGE_TLEN) = nt;

        let ni = *core::ptr::addr_of!(NID);
        for k in 0..ni {
            let e = &mut *core::ptr::addr_of_mut!(IDS).cast::<DomId>().add(k);
            let (s0, e0) = (e.start as usize, e.end as usize);
            if k == idx {
                e.end = (a + new) as u16;
            } else if s0 >= b {
                e.start = (s0 as isize + delta) as u16;
                e.end = (e0 as isize + delta) as u16;
            } else if e0 > a {
                e.end = a as u16;
            }
        }
        let ns = *core::ptr::addr_of!(NSPAN);
        for k in 0..ns as usize {
            let p = core::ptr::addr_of_mut!(SPANS).cast::<(u16, u16, u8)>().add(k);
            let (s0, e0, li) = *p;
            let (s0, e0) = (s0 as usize, e0 as usize);
            if s0 >= b {
                *p = ((s0 as isize + delta) as u16, (e0 as isize + delta) as u16, li);
            } else if e0 > a {
                *p = (s0 as u16, (a + new) as u16, li);
            }
        }
    }
}

fn dom_style_range(idx: usize, color: u32, bg: u32, bold: bool, underline: bool) {
    unsafe {
        let tlen = *core::ptr::addr_of!(PAGE_TLEN);
        let d = &*core::ptr::addr_of!(IDS).cast::<DomId>().add(idx);
        let a = d.start as usize;
        let b = (d.end as usize).min(tlen);
        for i in a..b {
            let mut st = style_of(STYLE[i]);
            if color != 0 { st.color = color; }
            if bg != 0 { st.bg = bg; }
            st.bold |= bold;
            st.underline |= underline;
            STYLE[i] = intern_style(st);
        }
    }
}

fn js_write_text(val: &[u8]) {
    let mut buf = [0u8; 512];
    let n = html_fragment(val, &mut buf);
    let s = &buf[..n];
    unsafe {
        let n = *core::ptr::addr_of!(PAGE_TLEN);
        let take = s.len().min(TEXT_CAP - n);
        TEXT[n..n + take].copy_from_slice(&s[..take]);
        for i in n..n + take { STYLE[i] = 0; }
        *core::ptr::addr_of_mut!(PAGE_TLEN) = n + take;
    }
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
                i += 1;
                continue;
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
    /* A read of an element's text is common enough to support: it makes
     * `var s = document.getElementById("x").textContent` useful. */
    if starts_ci(t, b"document.getElementById(") {
        if let Some(id) = js_id_arg(t) {
            if let Some(i) = dom_find(id) {
                unsafe {
                    let d = &*core::ptr::addr_of!(IDS).cast::<DomId>().add(i);
                    let a = d.start as usize;
                    let b = (d.end as usize).min(*core::ptr::addr_of!(PAGE_TLEN));
                    let n = (b - a).min(out.len());
                    out[..n].copy_from_slice(&TEXT[a..a + n]);
                    return Some(n);
                }
            }
        }
    }
    None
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
        } else if c == b'"' || c == b'\'' {
            quote = c;
        } else if c == b'(' {
            depth += 1;
        } else if c == b')' {
            depth -= 1;
        } else if c == b'+' && depth == 0 && count < parts.len() {
            let v = js_term(&src[start..i], &mut parts[count])?;
            lens[count] = v;
            count += 1;
            start = i + 1;
        }
        i += 1;
    }
    if count == 0 {
        let n = js_term(src, out)?;
        return Some(n);
    }
    let mut total = 0usize;
    let mut number = true;
    for k in 0..count {
        total += lens[k];
        if parts[k][..lens[k]].iter().any(|c| !c.is_ascii_digit() && *c != b'-') {
            number = false;
        }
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
            let mut tmp = [0u8; 10];
            let mut t = 0;
            if v == 0 { tmp[t] = b'0'; t += 1; }
            while v > 0 { tmp[t] = b'0' + (v % 10) as u8; v /= 10; t += 1; }
            while t > 0 { t -= 1; d[k] = tmp[t]; k += 1; }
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

fn js_assign(lhs: &[u8], val: &[u8], w: &mut wm::Win, p: &mut Page) {
    let lhs = trim_ws(lhs);
    if lhs.is_empty() { return; }
    if eq_ci(lhs, b"document.title") {
        w.set_title(core::str::from_utf8(val).unwrap_or(""));
        return;
    }
    if starts_ci(lhs, b"document.body.style.") {
        let prop = &lhs[b"document.body.style.".len()..];
        unsafe {
            let tlen = *core::ptr::addr_of!(PAGE_TLEN);
            let mut st = CssStyle::new();
            if eq_ci(prop, b"color") { st.color = parse_color(val).unwrap_or(0); }
            else if eq_ci(prop, b"backgroundColor") || eq_ci(prop, b"background-color") {
                st.bg = parse_color(val).unwrap_or(0);
            } else if eq_ci(prop, b"fontWeight") { st.bold = true; }
            else { return; }
            let sid = intern_style(st);
            for i in 0..tlen { STYLE[i] = sid; }
        }
        return;
    }
    if starts_ci(lhs, b"document.getElementById(") {
        let Some(id) = js_id_arg(lhs) else { return };
        let Some(i) = dom_find(id) else { return };
        let prop = lhs.iter().position(|c| *c == b')').map(|k| &lhs[k + 1..]).unwrap_or(b"");
        let mut prop = trim_ws(prop);
        while prop.first() == Some(&b'.') { prop = &prop[1..]; }
        if eq_ci(prop, b"innerHTML") || eq_ci(prop, b"textContent") {
            dom_replace(i, val, eq_ci(prop, b"innerHTML"));
        } else if prop.starts_with(b"style.") {
            let key = &prop[b"style.".len()..];
            if eq_ci(key, b"color") {
                dom_style_range(i, parse_color(val).unwrap_or(0), 0, false, false);
            } else if eq_ci(key, b"backgroundColor") || eq_ci(key, b"background-color") {
                dom_style_range(i, 0, parse_color(val).unwrap_or(0), false, false);
            } else if eq_ci(key, b"fontWeight") {
                dom_style_range(i, 0, 0, true, false);
            } else if eq_ci(key, b"textDecoration") || eq_ci(key, b"text-decoration") {
                dom_style_range(i, 0, 0, false, true);
            }
        }
        return;
    }
    js_set_var(lhs, val);
    let _ = p;
}

fn js_statement(s: &[u8], w: &mut wm::Win, p: &mut Page) {
    let mut s = trim_ws(s);
    if s.starts_with(b"//") { return; }
    if s.starts_with(b"/*") {
        let Some(end) = s.windows(2).position(|x| x == b"*/") else { return };
        s = trim_ws(&s[end + 2..]);
    }
    if s.starts_with(b"var ") { s = trim_ws(&s[4..]); }
    if s.is_empty() { return; }

    if let Some(rest) = s.strip_prefix(b"alert(").or_else(|| s.strip_prefix(b"console.log(")) {
        let arg = rest.strip_suffix(b")").unwrap_or(rest);
        let mut v = [0u8; JS_VAL_MAX];
        if let Some(n) = js_expr(arg, &mut v) {
            let mut line = [0u8; JS_VAL_MAX + 16];
            let k = copy_str(&mut line, "[WEB] js: ");
            line[k..k + n].copy_from_slice(&v[..n]);
            line[k + n] = b'\n';
            sys::write(&line[..k + n + 1]);
        }
        return;
    }
    if let Some(rest) = s.strip_prefix(b"document.write(") {
        let arg = rest.strip_suffix(b")").unwrap_or(rest);
        let mut v = [0u8; JS_VAL_MAX];
        if let Some(n) = js_expr(arg, &mut v) {
            js_write_text(&v[..n]);
            p.detail_len = copy_str(&mut p.detail, "script ran");
        }
        return;
    }

    let mut quote = 0u8;
    let mut depth = 0i32;
    let mut eq = None;
    for (i, &c) in s.iter().enumerate() {
        if quote != 0 {
            if c == quote && (i == 0 || s[i - 1] != b'\\') { quote = 0; }
        } else if c == b'"' || c == b'\'' {
            quote = c;
        } else if c == b'(' {
            depth += 1;
        } else if c == b')' {
            depth -= 1;
        } else if c == b'=' && depth == 0 {
            eq = Some(i);
            break;
        }
    }
    let Some(at) = eq else { return };
    let mut v = [0u8; JS_VAL_MAX];
    if let Some(n) = js_expr(&s[at + 1..], &mut v) {
        js_assign(&s[..at], &v[..n], w, p);
    }
}

fn run_js(w: &mut wm::Win, p: &mut Page) {
    unsafe {
        let n = *core::ptr::addr_of!(JS_LEN);
        if n == 0 { return; }
        let mut i = 0;
        let mut start = 0;
        let mut quote = 0u8;
        let mut depth = 0i32;
        while i <= n {
            let c = if i < n { JS_SRC[i] } else { b';' };
            if quote != 0 {
                if c == quote && (i == 0 || JS_SRC[i - 1] != b'\\') { quote = 0; }
            } else if c == b'"' || c == b'\'' {
                quote = c;
            } else if c == b'(' {
                depth += 1;
            } else if c == b')' {
                depth -= 1;
            } else if (c == b';' || c == b'\n') && depth == 0 {
                js_statement(&JS_SRC[start..i], w, p);
                start = i + 1;
            }
            i += 1;
        }
    }
}

/* ---- geometry ---------------------------------------------------------- */

fn bar_h() -> i16 {
    ui::px(44)
}

fn back_rect() -> (i16, i16, i16, i16) {
    (ui::px(12), ui::px(8), ui::px(28), ui::px(28))
}

fn fwd_rect() -> (i16, i16, i16, i16) {
    (back_rect().0 + back_rect().2 + ui::px(4), ui::px(8), ui::px(28), ui::px(28))
}

fn addr_rect() -> (i16, i16, i16, i16) {
    (fwd_rect().0 + fwd_rect().2 + ui::px(8), ui::px(8),
     ui::cw() - (fwd_rect().0 + fwd_rect().2 + ui::px(8)) - ui::px(96 + 12 + 12),
     ui::px(28))
}

fn go_rect() -> (i16, i16, i16, i16) {
    let (ax, ay, aw, ah) = addr_rect();
    (ax + aw + ui::px(8), ay, ui::px(88), ah)
}

fn body_x() -> i16 {
    ui::px(16)
}

fn body_w() -> i16 {
    ui::cw() - ui::px(32)
}

fn body_y() -> i16 {
    bar_h() + ui::px(6)
}

/* 一行真正开始画的字节与左缘：`(起点字节, 字节数, 横坐标)`。
 *
 * 居中/右对齐的行先跳过行首空白（引用块、`<pre>` 的行首空格都算缩进），
 * 再按对齐度右移；左对齐的行原样从缩进处开始。绘制和点击命中都调这一个
 * 函数——以前点击只按「正文左缘 + 缩进」算，画的时候却还加了行首空白的
 * 像素和居中的偏移，于是居中/右对齐行上的链接，字画在哪儿点不着，反而
 * 点到左边的空白里去。 */
fn line_origin(i: usize) -> (u16, u16, i16) {
    let (s, len) = lines()[i];
    let al = aligns()[i];
    let ind = indents()[i] as i16;
    let big = bigs()[i] != 0;

    if al < html_align::CENTER {
        return (s, len, body_x() + ind);
    }
    let t = text();
    let base = s as usize;
    let mut lead = 0usize;

    while lead < len as usize && t[base + lead] == b' ' {
        lead += 1;
    }
    let take = len as usize - lead;
    let ind = ind + measured_at(&t[base..base + lead], big).max(0);
    let lw = if take > 0 { measured_at(&t[base + lead..base + len as usize], big) } else { 0 };
    (s + lead as u16, take as u16,
     body_x() + html_align::offset(al, ind, lw, body_w()))
}

/* 两端对齐的一行要摊多少：每个词间空隙多几像素，`0` 表示这行不撑。
 *
 * 撑满不需要动折行——折行只看宽度，剩下的空白只是落笔位置的问题。真正需
 * 要判断的只有一件事：这一行是不是段落的最后一行。硬换行结束的行，以及正
 * 文的最后一行，都是段末；浏览器不撑段末行，把一段的末行拉成整行宽比右边
 * 不齐更难看。
 *
 * 中文整行没有空格可摊（这个浏览器不做字间距），于是 `justify` 的中文段落
 * 退回左对齐，只把有英文/数字行的那几行撑开。 */
fn line_just(i: usize) -> i16 {
    let (s, len) = lines()[i];

    if aligns()[i] != html_align::JUSTIFY || len == 0 || rules()[i] != 0 {
        return 0;
    }
    let t = text();
    let tl = unsafe { *core::ptr::addr_of!(PAGE_TLEN) };
    let base = s as usize;
    let hi = base + len as usize;

    if hi >= tl || t[hi] == b'\n' {
        return 0;
    }
    /* 行首空白是缩进（引用块、`<pre>`），和 `line_origin` 里算进 `ind` 的
     * 是同一段，不能当成词间空隙再摊一次。 */
    let mut a = base;
    while a < hi && t[a] == b' ' {
        a += 1;
    }
    let mut gaps = 0i16;
    let mut k = a;
    while k < hi {
        if t[k] == b' ' {
            gaps += 1;
        }
        k += 1;
    }
    if gaps == 0 {
        return 0;
    }
    let big = bigs()[i] != 0;
    let ind = indents()[i] as i16 + measured_at(&t[base..a], big).max(0);
    html_align::gap(html_align::JUSTIFY, ind, measured_at(&t[a..hi], big), body_w(), gaps)
}

/* Bottom strip for the response line. Nothing used to reserve it: the last
 * body line ran underneath and the status text - the only place a failure
 * explains itself - was drawn at `ch - 14`, half of it below the client area. */
const STATUS_H: i16 = 24;

fn status_y() -> i16 {
    ui::ch() - ui::px(STATUS_H) + ui::px(6)
}

fn line_h() -> i16 {
    /* Glyphs are painted at 1x (12 px tall), so a scaled pitch below 16 packs
     * the lines into each other on a small screen. 18 leaves six pixels of
     * leading at 1x, which keeps a dense Chinese paragraph from reading as one
     * grey block now that the glyph edges are antialiased. The wrap width
     * (body_w) does not depend on this, so the break points do not move. */
    let h = ui::px(18);

    if h < 16 { 16 } else { h }
}

fn visible() -> usize {
    (((ui::ch() - body_y() - ui::px(STATUS_H)) / line_h()).max(1)) as usize
}

/* ---- painting ---------------------------------------------------------- */

/* One text op carries at most NWM_TEXT_MAX (96) bytes; keep a little headroom
 * for the terminating NUL. A body line is now as wide as the column, so it is
 * painted in several ops, each cut on a character boundary. */
const OP_BYTES: usize = 92;

/* Paint `s` starting at (x, y) and return the x where the next run goes.
 * `slant` leans the glyphs (italic); the advance it returns is the upright
 * one, because the pitch of the face does not change when it leans.
 *
 * `big` selects the 2x font (`<h1>`/`<h2>`): the same op carries the scale, so
 * a heading is one text run at twice the size rather than two runs stacked. */
fn paint_font(w: &mut wm::Win, x: i16, y: i16, color: u32, s: &str, slant: bool,
              big: bool) -> i16 {
    let mut x = x;
    let mut rest = s;

    while !rest.is_empty() {
        /* A 2x op carries half as many characters in the same 96-byte window,
         * so the chunk is cut by bytes as before and the op budget check is
         * the same one the WM already makes. */
        let mut n = rest.len().min(OP_BYTES);
        while n > 0 && !rest.is_char_boundary(n) {
            n -= 1;
        }
        if n == 0 {
            break;
        }
        let part = &rest[..n];
        match (big, slant) {
            (false, false) => w.text(x, y, color, part),
            (false, true) => w.text_slant(x, y, color, part),
            (true, false) => w.text_big(x, y, color, part),
            (true, true) => w.text_big_slant(x, y, color, part),
        }
        x += if big { ui::width_big(part) } else { ui::width(part) }.max(0);
        rest = &rest[n..];
    }
    x
}

fn paint(w: &mut wm::Win, x: i16, y: i16, color: u32, s: &str, slant: bool) -> i16 {
    paint_font(w, x, y, color, s, slant, false)
}

/* The address field: fill, border, the tail of the URL that fits, the
 * selection and the caret. Split out of draw() so an edit can repaint just
 * this strip instead of the whole page (see patch_addr). */
fn draw_addr(w: &mut wm::Win, p: &Page) {
    let (ax, ay, aw, ah) = addr_rect();

    w.fill(ax, ay, aw, ah, ui::bg());
    w.frame(ax, ay, aw, ah, if p.focused { ui::accent() } else { ui::line() });
    let url = core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("");
    let avail = (aw - ui::px(16)).max(0);
    /* The address shows its tail: drop characters from the front until what
     * is left fits the box and stays inside one text op (the WM carries 96
     * bytes). That is the right window for a caret at the end, which is where
     * the field starts and where most typing happens. It was the wrong window
     * for every other caret position: Home, or a click that left the caret in
     * the head of a long address, drew the caret on the left edge while the
     * bar went on showing the far end of the string, so the characters being
     * edited were not on screen at all. When the caret sits left of the tail
     * window, the window starts at the caret and is cut at the right edge
     * instead, the way the caret-visible scrolling in a desktop browser works. */
    let mut shown = url;
    let mut skip = 0usize;
    while !shown.is_empty()
        && (ui::width(shown) > avail || shown.len() > OP_BYTES)
    {
        let step = utf8_next(shown.as_bytes(), 0);
        skip += step;
        shown = &shown[step..];
    }
    if p.focused && !p.sel {
        let c = p.caret.min(p.url_len);
        if c < skip {
            skip = c;
            shown = ui::fit(&url[skip..], avail);
            if shown.len() > OP_BYTES {
                let mut n = OP_BYTES;
                while n > 0 && !shown.is_char_boundary(n) {
                    n -= 1;
                }
                shown = &shown[..n];
            }
        }
    }
    /* A click on the field selects the whole address, the way a desktop
     * browser does, so the next keystroke starts a new address instead of
     * appending to the one already there. */
    if p.sel && !shown.is_empty() {
        let ink = ui::width(shown).min(avail).max(0);
        w.fill(ax + ui::px(8), ay + ui::px(5), ink, ah - ui::px(10), ui::accent());
    }
    w.text(ax + ui::px(8), ay + ui::px(7),
           if p.sel { ui::bg() } else { ui::text() }, shown);
    if p.focused && !p.sel {
        /* The bar shows a window into a long address, so the caret is
         * measured from the first visible character, not from the start of
         * the string, and stays inside the field even when it sits past the
         * last visible one. */
        let c = p.caret.min(p.url_len).max(skip);
        let ink = ui::width(&url[skip..c]).min(avail).max(0);
        w.fill(ax + ui::px(8) + ink, ay + ui::px(5), ui::px(2), ah - ui::px(10), ui::accent());
    }
}

/* Repaint only the address field. There is deliberately no clear(): the WM
 * appends these items to the list it already published and replays it in
 * submission order, so the fill below covers the field's old contents and
 * everything after it lands on top. The page underneath keeps its pixels,
 * which is what makes typing cheap. */
fn patch_addr(w: &mut wm::Win, p: &Page) {
    draw_addr(w, p);
    w.invalidate();
}

fn draw_status(w: &mut wm::Win, p: &Page) {
    let by = status_y();
    w.fill(0, ui::ch() - ui::px(STATUS_H), ui::cw(), 1, ui::line());
    let sw = ui::width(p.status).max(0);
    w.text(body_x(), by, if p.ok { ui::dim() } else { ui::warn() }, p.status);
    if p.detail_len > 0 {
        w.text(body_x() + sw + ui::px(14), by, ui::dim(),
               core::str::from_utf8(&p.detail[..p.detail_len]).unwrap_or(""));
    }
}

fn default_fg() -> u32 {
    let bg = unsafe { *core::ptr::addr_of!(PAGE_BG) };
    /* 浅画布配深字，深画布沿用界面主题的前景色。判据在 html_css_color 里
     * （宿主机用例直接驱动那份），这里只决定用哪个值。 */
    if bg != 0 && novus_apps::html_css_color::is_light(bg) {
        return 0x1A1A1A;
    }
    ui::text()
}

fn draw(w: &mut wm::Win, p: &Page) {
    w.clear();
    w.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    /* 页面画布：地址栏与状态条之间铺 `body`/`html` 的背景色。这条必须画在
     * 工具栏之前、正文之前——工具栏与状态条自己带底色，正文画在画布上。
     * 没有这一层，`body { background: #fff }` 的站点依旧是深色背景，作者写的
     * 深色前景字整页看不清（浅色画布 + 浅色字）。 */
    let page_bg = unsafe { *core::ptr::addr_of!(PAGE_BG) };
    if page_bg != 0 {
        let top = bar_h();
        let bottom = ui::ch() - ui::px(STATUS_H);
        if bottom > top {
            w.fill(0, top, ui::cw(), bottom - top, page_bg);
        }
    }
    w.fill(0, 0, ui::cw(), bar_h(), ui::card_bg());
    w.fill(0, bar_h() - 1, ui::cw(), 1, ui::line());

    /* Back / forward: filled when the entry exists, outlined otherwise, so the
     * toolbar still reads as two buttons on the first page. */
    let (bx, by, bw, bh) = back_rect();
    let back_on = p.hpos > 0;
    w.fill(bx, by, bw, bh, if back_on { ui::card_bg() } else { ui::bg() });
    w.frame(bx, by, bw, bh, if back_on { ui::line() } else { ui::dim() });
    w.text(bx + ui::px(10), by + ui::px(6),
           if back_on { ui::text() } else { ui::dim() }, "<");
    let (fx, fy, fw, fh) = fwd_rect();
    let fwd_on = p.hpos + 1 < p.hcount;
    w.fill(fx, fy, fw, fh, if fwd_on { ui::card_bg() } else { ui::bg() });
    w.frame(fx, fy, fw, fh, if fwd_on { ui::line() } else { ui::dim() });
    w.text(fx + ui::px(10), fy + ui::px(6),
           if fwd_on { ui::text() } else { ui::dim() }, ">");

    draw_addr(w, p);
    let (gx, gy, gw, gh) = go_rect();
    ui::button(w, gx, gy, gw, gh, ui::l("前往", "Go"), ui::accent());

    if p.nlines == 0 {
        /* A failed load explains itself in the body, because the body is
         * empty otherwise. `about:blank` asked for an empty document and does
         * not get a label written across it. Either way the strip below
         * belongs to every page: it used to be skipped for empty documents,
         * so the one place that says what happened vanished exactly when
         * something had gone wrong. */
        if p.body_msg {
            w.text(body_x(), body_y() + ui::px(8), ui::dim(),
                   if p.status.is_empty() { ui::l("输入地址后按回车", "Type an address and press Enter") }
                   else { p.status });
            if p.detail_len > 0 {
                w.text(body_x(), body_y() + ui::px(8) + line_h(), ui::dim(),
                       core::str::from_utf8(&p.detail[..p.detail_len]).unwrap_or(""));
            }
        }
        draw_status(w, p);
        w.invalidate();
        return;
    }

    let t = text();
    let per = visible();
    let mut y = body_y();

    /* The visible span is walked by index only: the text of each line comes
     * from `line_origin()`, which also carries the hanging-indent origin. The
     * old loop destructured `lines()[i]` into `(s, len)` and then drew from
     * `line_origin()` anyway, so both halves were dead and the build warned
     * about them on every compile. */
    for i in p.scroll..p.nlines.min(p.scroll + per) {
        if rules()[i] != 0 {
            /* `<hr>`：行高正中一条 1 px 的横线，从缩进（引用块）处拉到正文
             * 右缘。以前这一行只是空行，两个章节之间什么都没有。 */
            let x0 = body_x() + indents()[i] as i16;
            let x1 = body_x() + body_w() - ui::px(2);
            /* `<hr style="visibility:hidden">` 同样只是不画：行还是占着，
             * 后面的内容不会往上顶。判定取记号那一个字节的样式。 */
            if x1 > x0 && !style_of(style_at(lines()[i].0 as usize)).invisible {
                w.fill(x0, y + line_h() / 2, x1 - x0, 1, ui::line());
            }
            y += line_h();
            continue;
        }
        /* 悬挂缩进：续行从上一行文字的左缘开始，而不是回到第 0 列；
         * 居中/右对齐的起点也是同一个函数算出来的，见 `line_origin`。 */
        let (bs, blen, bx) = line_origin(i);

        if blen > 0 {
            paint_line(w, t, bx, y, bs, blen, line_just(i), bigs()[i] != 0);
        }
        y += line_h();
    }
    /* Scroll position, right aligned in the status strip. */
    if p.nlines > per {
        let mut d = [0u8; 32];
        let mut n = 0;
        n += digits((p.scroll + 1) as u64, &mut d[n..]);
        d[n] = b'/';
        n += 1;
        n += digits(p.nlines as u64, &mut d[n..]);
        let s = core::str::from_utf8(&d[..n]).unwrap_or("");
        w.text(ui::cw() - ui::px(16) - ui::width(s).max(0),
               status_y(), ui::dim(), s);
    }
    /* One status row along the bottom: what happened, then the response
     * facts. It used to sit at the top right, on top of the Go button. */
    draw_status(w, p);
    w.invalidate();
}

/* Insert a character at the caret. The buffer keeps one spare byte for the
 * terminator, so a full-length address still ends in NUL after the shift. */
fn insert_char(buf: &mut [u8], len: &mut usize, caret: &mut usize, key: u32, cap: usize) {
    if key < 0x20 || key > 0x10FFFF {
        return;
    }
    let Some(ch) = core::char::from_u32(key) else { return };
    let mut enc = [0u8; 4];
    let s = ch.encode_utf8(&mut enc);
    let n = s.len();

    if *len + n > cap {
        return;
    }
    let at = (*caret).min(*len);
    let mut i = *len;
    while i > at {
        buf[i - 1 + n] = buf[i - 1];
        i -= 1;
    }
    buf[at..at + n].copy_from_slice(s.as_bytes());
    *len += n;
    *caret = at + n;
    buf[*len] = 0;
}

/* Drop `a..b` and close the gap. */
fn remove_range(buf: &mut [u8], len: &mut usize, a: usize, b: usize) {
    if a >= b || b > *len {
        return;
    }
    let mut i = b;
    while i < *len {
        buf[i - (b - a)] = buf[i];
        i += 1;
    }
    *len -= b - a;
    buf[*len] = 0;
}

/* The character boundary before `caret` and after it, so one Backspace or
 * Delete removes a whole UTF-8 character and never splits a multi-byte one. */
fn boundary_before(buf: &[u8], caret: usize) -> usize {
    let mut a = caret;
    if a == 0 || a > buf.len() {
        return 0;
    }
    a -= 1;
    while a > 0 && (buf[a] & 0xC0) == 0x80 {
        a -= 1;
    }
    a
}

fn boundary_after(buf: &[u8], len: usize, caret: usize) -> usize {
    let mut b = caret;
    if b >= len {
        return len;
    }
    b += 1;
    while b < len && (buf[b] & 0xC0) == 0x80 {
        b += 1;
    }
    b
}

/* Backspace: erase the character left of the caret. */
fn erase_before(buf: &mut [u8], len: &mut usize, caret: &mut usize) {
    if *caret == 0 {
        return;
    }
    let a = boundary_before(buf, *caret);
    remove_range(buf, len, a, *caret);
    *caret = a;
}

/* Delete: erase the character right of the caret. */
fn erase_at(buf: &mut [u8], len: &mut usize, caret: usize) {
    if caret >= *len {
        return;
    }
    let b = boundary_after(buf, *len, caret);
    remove_range(buf, len, caret, b);
}

fn browser_menu(menu: &mut ui::Menu, p: &Page, x: i32, y: i32) {
    let back_flags = if p.hpos > 0 { 0 } else { ui::MENU_DISABLED };
    let fwd_flags = if p.hpos + 1 < p.hcount { 0 } else { ui::MENU_DISABLED };
    let last = p.nlines.saturating_sub(visible());
    let top_flags = if p.scroll > 0 { 0 } else { ui::MENU_DISABLED };
    let bottom_flags = if p.scroll < last { 0 } else { ui::MENU_DISABLED };
    menu.set(&[
        ui::MenuItem::with_hint(ui::l("后退", "Back"), "←", 1, back_flags),
        ui::MenuItem::with_hint(ui::l("前进", "Forward"), "→", 2, fwd_flags),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::with_hint(ui::l("刷新", "Reload"), "F5", 3, 0),
        ui::MenuItem::new(ui::l("主页", "Home"), 4, 0),
        ui::MenuItem::with_hint(ui::l("帮助", "Help"), "F1", 5, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::with_hint(ui::l("页首", "Top"), "Home", 6, top_flags),
        ui::MenuItem::with_hint(ui::l("页尾", "Bottom"), "End", 7, bottom_flags),
        ui::MenuItem::new(ui::l("编辑地址栏", "Edit address bar"), 8, 0),
        ui::MenuItem::new(ui::l("还原当前地址", "Restore address"), 9, 0),
    ]);
    menu.open(x, y, ui::cw(), ui::ch());
}

fn browser_menu_action(win: &mut wm::Win, p: &mut Page, action: u16) {
    match action {
        1 => {
            if p.hpos > 0 {
                let prev = p.hpos - 1;
                go_entry(win, p, prev);
            }
        }
        2 => {
            if p.hpos + 1 < p.hcount {
                let next = p.hpos + 1;
                go_entry(win, p, next);
            }
        }
        3 => load(win, p),
        4 => {
            p.focused = false;
            p.sel = false;
            set_nav_url(p, b"about:novus");
            remember(p);
            load(win, p);
        }
        5 => {
            p.focused = false;
            p.sel = false;
            set_nav_url(p, b"about:help");
            remember(p);
            load(win, p);
        }
        6 => p.scroll = 0,
        7 => p.scroll = p.nlines.saturating_sub(visible()),
        8 => {
            p.focused = true;
            p.sel = p.url_len > 0;
            p.caret = p.url_len;
        }
        9 => {
            p.focused = false;
            p.sel = false;
            restore_addr(p);
        }
        _ => {}
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] browser up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let sys_port = ipc::lookup(sinfo::PORT_NAME).unwrap_or(0);
    let (wx, wy, cw, ch) = ui::window_size(sys_port, DESIGN_W, DESIGN_H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H,
                                        ui::l("Novus 浏览器", "Novus Web")) else {
        sys::exit(2)
    };

    ui::set_layout(cw, ch, DESIGN_W, DESIGN_H);
    if sys_port != 0 {
        ui::init(sys_port);
    }
    let mut p = Page {
        url: [0; URL_MAX],
        url_len: 0,
        caret: 0,
        focused: true,
        sel: true,
        status: "",
        detail: [0; 64],
        detail_len: 0,
        base: [0; URL_MAX],
        base_len: 0,
        nlines: 0,
        scroll: 0,
        ok: true,
        body_msg: true,
        hcount: 0,
        hpos: 0,
    };
    let mut menu = ui::Menu::new();
    /* Start on the built-in page: the first frame then proves the whole
     * strip/wrap/paint path before any network is involved. */
    p.url_len = copy_str(&mut p.url, "about:novus");
    p.caret = p.url_len;
    remember(&mut p);
    load(&mut win, &mut p);
    draw(&mut win, &p);

    /* Graded repaint. A keystroke in the address bar changes about five items
     * in the display list, but a full draw() re-sends the whole page - roughly
     * 280 messages - and has the compositor replay all of it. Under TCG that
     * was close to a second per character, which is why a typed character only
     * seemed to appear after the next unrelated event. So: 2 = the page really
     * changed, redraw everything; 1 = only the field changed, append a patch
     * over it (the WM keeps the rest of the list and damages just the patch);
     * 0 = nothing to paint. */
    loop {
        let mut repaint: u8 = 0;
        /* Park on the inbox for the first event of a batch. ipc_send() wakes
         * exactly this task, so the next key is handled in the next slice
         * instead of waiting for this task's turn in the rotation. Draining
         * whatever is already queued afterwards keeps a burst of keystrokes to
         * one frame.
         *
         * Polling with sleep_ticks(1) - what this loop used to do - was the
         * "characters show up a second after the key" symptom in the address
         * bar: a key that arrived right after the task went to sleep waited a
         * full rotation to be looked at again, and the loop kept waking every
         * tick to re-poll three syscalls with nothing to do. */
        let mut first_ev = true;
        loop {
            let ev = if first_ev {
                first_ev = false;
                match win.wait_event() {
                    Some(e) => e,
                    None => break,
                }
            } else {
                match win.next_event() {
                    Some(e) => e,
                    None => break,
                }
            };
            match ev {
                wm::Ev::Close => {
                    let _ = win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m) if menu.is_open() && m.kind == wm::MOUSE_MOVE => {
                    menu.motion(m.x, m.y);
                    repaint = 2;
                }
                wm::Ev::Mouse(m) if menu.is_open() && m.kind == wm::MOUSE_WHEEL => {
                    menu.close();
                    repaint = 2;
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(a) = menu.click(m.x, m.y) {
                        browser_menu_action(&mut win, &mut p, a);
                    }
                    menu.close();
                    repaint = 2;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    browser_menu(&mut menu, &p, m.x, m.y);
                    repaint = 2;
                }
                wm::Ev::Key(k, _) if k == KEY_ESC && menu.is_open() => {
                    menu.close();
                    repaint = 2;
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_WHEEL => {
                    /* The wheel scrolls the page, three lines a notch, and
                     * never touches the field: a reader who rolls while the
                     * address bar has the keyboard keeps both. */
                    let notches = m.wheel as i32;

                    if notches != 0 && p.nlines > 0 {
                        let last = p.nlines.saturating_sub(visible()) as i32;
                        let mut next = p.scroll as i32 - notches * 3;

                        if next < 0 {
                            next = 0;
                        }
                        if next > last {
                            next = last;
                        }
                        trace_wheel(m.x, m.y, notches, p.scroll as i32, next);
                        p.scroll = next as usize;
                    }
                    repaint = 2;
                }
                wm::Ev::Mouse(m) if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT => {
                    if ui::inside(back_rect(), m.x, m.y) {
                        if p.hpos > 0 {
                            let prev = p.hpos - 1; go_entry(&mut win, &mut p, prev);
                        }
                    } else if ui::inside(fwd_rect(), m.x, m.y) {
                        if p.hpos + 1 < p.hcount {
                            let next = p.hpos + 1; go_entry(&mut win, &mut p, next);
                        }
                    } else if ui::inside(addr_rect(), m.x, m.y) {
                        p.focused = true;
                        p.sel = p.url_len > 0;
                        p.caret = p.url_len;
                    } else if ui::inside(go_rect(), m.x, m.y) {
                        p.focused = false;
                        p.sel = false;
                        remember(&mut p);
                        load(&mut win, &mut p);
                    } else if m.y >= body_y() as i32 {
                        /* A click on the page follows the link under it. The
                         * href goes through the same resolver a redirect does,
                         * so a relative target lands on the site that served
                         * the page instead of being ignored - which is what
                         * made every ordinary <a href="page.html"> a dead
                         * link. */
                        let row = ((m.y - body_y() as i32) / line_h() as i32).max(0) as usize;
                        let idx = p.scroll + row;
                        let mut target = [0u8; URL_MAX];
                        let mut tlen = 0;
                        if idx < p.nlines {
                            let (bs, blen, bx) = line_origin(idx);
                            if let Some(li) = link_at(m.x, bs, blen, bx, line_just(idx)) {
                                let u = link_url(li as usize);
                                let href_text = core::str::from_utf8(u).unwrap_or("");
                                if u.starts_with(b"javascript:") {
                                    /* A javascript: href is code, not an
                                     * address: run it against the page that
                                     * is already on screen, then relayout. */
                                    js_statement(&u[11..], &mut win, &mut p);
                                    unsafe {
                                        let tl = *core::ptr::addr_of!(PAGE_TLEN);
                                        p.nlines = wrap(&win, &text()[..tl], body_w());
                                    }
                                    p.status = ui::l("脚本已运行", "Script ran");
                                } else if u.starts_with(b"about:") {
                                    tlen = copy_str(&mut target, href_text);
                                } else {
                                    /* Resolved against the page on screen:
                                     * "docs/x.html" belongs to the site that
                                     * served the page, and hrefs are mostly
                                     * written that way. A page that declares
                                     * `<base href>` moves that root, and every
                                     * relative href on it means the declared
                                     * base instead. */
                                    let base = if p.base_len > 0 {
                                        core::str::from_utf8(&p.base[..p.base_len]).unwrap_or("")
                                    } else {
                                        core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("")
                                    };
                                    tlen = resolve_url(base, href_text, &mut target).unwrap_or(0);                                    /* A link this browser cannot fetch
                                     * (mailto:, ftp: ...) is not a dead link:
                                     * say why nothing happened instead of
                                     * leaving the row looking broken. */
                                    if tlen == 0 && scheme_of(href_text).is_some() {
                                        p.status = ui::l(
                                            "此链接的协议不受支持（只支持 http / https / about）",
                                            "Link scheme not supported (http / https / about only)",
                                        );
                                    }
                                }
                            }
                        }
                        if tlen > 0 {
                            let target_s = core::str::from_utf8(&target[..tlen]).unwrap_or("");
                            let cur_s = core::str::from_utf8(&p.url[..p.url_len]).unwrap_or("");
                            /* 页内目录（<a href="#part2">）的目标就是眼前这份
                             * 文档：重新请求一遍等于把整页从网上下第二遍，
                             * 而且停在顶部——目录点下去像没反应。这里只改
                             * 地址并把滚动位置移到锚点。 */
                            let hash_here = target_s.contains('#')
                                && same_document(target_s, cur_s)
                                && p.nlines > 0;

                            p.url[..tlen].copy_from_slice(&target[..tlen]);
                            p.url[tlen] = 0;
                            p.url_len = tlen;
                            p.focused = false;
                            p.sel = false;
                            remember(&mut p);
                            if hash_here {
                                scroll_to_frag(&mut p, &target[..tlen]);
                            } else {
                                load(&mut win, &mut p);
                            }
                        } else {
                            p.focused = false;
                            p.sel = false;
                        }
                    } else {
                        p.focused = false;
                        p.sel = false;
                    }
                    repaint = 2;
                }
                wm::Ev::Key(key, mods) => {
                    let _ = mods;
                    /* Which parts of the window this key can touch. Anything
                     * that loads, scrolls or walks history repaints the page;
                     * an edit of the field only needs its strip. */
                    let mut key_repaint: u8 = 1;

                    match key {
                        KEY_ENTER => {
                            /* Enter commits the address: the field gives up
                             * focus, so the page keeps the keyboard and the
                             * arrows walk history (or scroll, for up/down)
                             * instead of moving a caret nobody is watching.
                             *
                             * It commits only what the user is editing. With
                             * the page focused there is no address to commit,
                             * and the old code reloaded anyway: `remember()`
                             * appended the very entry being shown a second
                             * time and the load then trimmed the forward
                             * entries, so a stray Enter in the document threw
                             * away the history the reader had walked back
                             * from. */
                            if !p.focused {
                                key_repaint = 0;
                            } else if p.url_len == 0 {
                                /* An emptied bar names no page. Loading it
                                 * wiped the document the reader was on and
                                 * left `请输入地址` behind an empty body; a
                                 * browser keeps the page and puts its address
                                 * back. */
                                p.focused = false;
                                p.sel = false;
                                restore_addr(&mut p);
                            } else {
                                p.focused = false;
                                p.sel = false;
                                remember(&mut p);
                                load(&mut win, &mut p);
                                key_repaint = 2;
                            }
                        }
                        KEY_ESC => {
                            /* Esc cancels the edit rather than keeping the
                             * fragment the user typed: the bar must keep
                             * naming the page it is showing. */
                            if p.focused {
                                p.sel = false;
                                restore_addr(&mut p);
                            }
                            p.focused = false;
                            p.sel = false;
                        }
                        KEY_BACK => {
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    erase_before(&mut p.url, &mut p.url_len, &mut p.caret);
                                }
                            } else if p.scroll > 0 {
                                p.scroll -= 1;
                                key_repaint = 2;
                            }
                        }
                        KEY_UP => {
                            /* Scrolling is the page's job. While the address
                             * bar owns the keyboard the keys that move a
                             * document (up/down, page up/down) must not move
                             * one behind the caret the user is looking at -
                             * the reader types, the page jumps, and the caret
                             * stays where it was. Home/End already draw this
                             * line; these four follow it. */
                            if p.focused {
                                key_repaint = 0;
                            } else {
                                key_repaint = 2;
                                if p.scroll > 0 {
                                    p.scroll -= 1;
                                }
                            }
                        }
                        KEY_DOWN => {
                            if p.focused {
                                key_repaint = 0;
                            } else {
                                key_repaint = 2;
                                if p.scroll + visible() < p.nlines {
                                    p.scroll += 1;
                                }
                            }
                        }
                        KEY_HOME => {
                            /* Home / End belong to the page only once the
                             * address bar has given up the keyboard; while it
                             * is being edited they move the caret instead. */
                            if p.focused {
                                p.caret = 0;
                                p.sel = false;
                            } else {
                                p.scroll = 0;
                                key_repaint = 2;
                            }
                        }
                        KEY_END => {
                            if p.focused {
                                p.caret = p.url_len;
                                p.sel = false;
                            } else {
                                p.scroll = p.nlines.saturating_sub(visible());
                                key_repaint = 2;
                            }
                        }
                        KEY_PGUP => {
                            if p.focused {
                                key_repaint = 0;
                            } else {
                                /* A page is one screen minus a line of
                                 * overlap, so the reader can keep their place
                                 * across the jump. */
                                let step = visible().saturating_sub(1).max(1);
                                p.scroll = p.scroll.saturating_sub(step);
                                key_repaint = 2;
                            }
                        }
                        KEY_PGDN => {
                            if p.focused {
                                key_repaint = 0;
                            } else {
                                let step = visible().saturating_sub(1).max(1);
                                let last = p.nlines.saturating_sub(visible());
                                p.scroll = (p.scroll + step).min(last);
                                key_repaint = 2;
                            }
                        }
                        wm::KEY_F1 => {
                            p.focused = false;
                            p.sel = false;
                            if !p.url[..p.url_len].eq_ignore_ascii_case(b"about:help") {
                                set_nav_url(&mut p, b"about:help");
                                remember(&mut p);
                            }
                            load(&mut win, &mut p);
                            key_repaint = 2;
                        }
                        KEY_F5 => {
                            /* Reload the current page in place: no new history
                             * entry, no change to the address field. */
                            load(&mut win, &mut p);
                            key_repaint = 2;
                        }
                        KEY_LEFT => {
                            /* Inside the address field the arrow walks the
                             * caret; outside it walks the history, the way a
                             * viewer expects. */
                            key_repaint = if p.focused { 1 } else { 2 };
                            if p.focused {
                                if p.sel {
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    p.caret = boundary_before(&p.url, p.caret);
                                }
                            } else if p.hpos > 0 {
                                let prev = p.hpos - 1; go_entry(&mut win, &mut p, prev);
                            }
                        }
                        KEY_RIGHT => {
                            key_repaint = if p.focused { 1 } else { 2 };
                            if p.focused {
                                if p.sel {
                                    p.caret = p.url_len;
                                    p.sel = false;
                                } else {
                                    p.caret = boundary_after(&p.url, p.url_len, p.caret);
                                }
                            } else if p.hpos + 1 < p.hcount {
                                let next = p.hpos + 1; go_entry(&mut win, &mut p, next);
                            }
                        }
                        KEY_DELETE => {
                            /* Delete only means something while editing: with
                             * the page focused there is nothing to cut. */
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                } else {
                                    erase_at(&mut p.url, &mut p.url_len, p.caret);
                                }
                            }
                        }
                        _ => {
                            if p.focused {
                                if p.sel {
                                    p.url_len = 0;
                                    p.caret = 0;
                                    p.sel = false;
                                }
                                insert_char(&mut p.url, &mut p.url_len, &mut p.caret,
                                            key, URL_MAX - 1);
                            } else {
                                key_repaint = 0;
                            }
                        }
                    }
                    if key_repaint > repaint {
                        repaint = key_repaint;
                    }
                }
                /* Maximized / restored: the column width and the number of
                   visible rows both follow the new client area, so the page
                   has to be rewrapped or a window that grew keeps its old
                   break points and its old scroll range. */
                wm::Ev::Resize(w, h) => {
                    menu.close();
                    if ui::adopt_client_size(w as i16, h as i16) {
                        if p.nlines > 0 {
                            let tl = unsafe { *core::ptr::addr_of!(PAGE_TLEN) };
                            p.nlines = wrap(&win, &text()[..tl], body_w());
                            let last = p.nlines.saturating_sub(visible());
                            if p.scroll > last {
                                p.scroll = last;
                            }
                        }
                        repaint = 2;
                    }
                }
                _ => {}
            }
        }
        /* A patch keeps growing the committed list, and the WM drops items past
         * its budget: rebuild from a full frame while there is still room, so
         * a long typing session can never start losing the field. */
        let (used_s, used_t) = win.list_used();
        let room = used_s + 10 <= wm::MAX_SHAPES && used_t + 6 <= wm::MAX_TEXTS;

        if menu.is_open() {
            repaint = 2;
        }
        if repaint == 2 || (repaint == 1 && !room) {
            draw(&mut win, &p);
            if menu.is_open() {
                menu.draw(&mut win);
            }
        } else if repaint == 1 {
            patch_addr(&mut win, &p);
        }
        if sys_port != 0 && ui::poll(sys_port) {
            draw(&mut win, &p);
            if menu.is_open() {
                menu.draw(&mut win);
            }
        }
        /* No sleep here: the loop parks on the inbox at the top, so an idle
         * browser costs nothing and the next key wakes it directly. The wait
         * above still returns empty every few seconds, which is what keeps the
         * ui::poll() above alive without a per-tick poll. */
    }
}

