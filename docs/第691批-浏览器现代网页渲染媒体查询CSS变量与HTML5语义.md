# 第 691 批：浏览器现代网页渲染（HTTP/1.1、128KB 载入、@media/CSS 变量、语义隐藏与外链解压）

- 日期：2026-12-31
- 分支：`feat/browser-modern`
- 上游：本地 `upstream/main=b623cbde648c7166c57877de6e0b6055ab6e3881`；PR 提交时在签名环境重新 fetch 上游 `main` 并以最新提交为父提交

## 本轮范围

1. 解除浏览器/内核 HTTP 的 16KB 硬截断并发送现代请求头，让现代站点返回桌面 HTML/CSS。
2. 重写 CSS 解析器：支持 `@media` 求值、`@supports/@layer/@container/@scope` 透传、其余带块 at-rule 跳过；支持 CSS 自定义属性与 `var(--x, fallback)` 递归展开；扩充现代容量。
3. 补齐现代选择器与层叠：`:root`、`:not()/:is()/:where()`、Tailwind 反斜杠转义类名、`font-weight:normal`/`font-style:normal`/`font-size` 对 UA 粗斜体与标题字号的覆盖、`background` 简写取色、`.sr-only` 裁剪隐藏。
4. 隐藏现代 HTML 语义节点：`hidden`/`inert`/`aria-hidden="true"`、未打开 `<dialog>`；跳过 `<template>/<svg>/<canvas>` 子树；为 `<iframe>/<video>/<audio>` 给出可见占位。
5. 外链 CSS/JS 按 `Content-Encoding` 解压到独立缓冲，修复 gzip 样式表被当成二进制吞掉的问题；增加宿主机媒体查询与 CSS 变量测试并登记 `ci_host.py`。

## 修复/实现要点

1. **16KB 响应硬截断**：`drivers/net/net_http.h` 的 `NET_HTTP_MAX` 从 `16384u` 提到 `131072u`，内核 `g_https_buf` 与系统服务静态缓冲随之扩容；浏览器 `BODY_CAP=131072`、`TEXT_CAP=65536`、`MAX_LINES=3000`、`CSS_MAX=98304`、`SUB_CAP=131072`、`STYLE_CAP=128`、`RULE_CAP=1024`。普通现代站点首页不再在 16KB 处被截断成半截 HTML。
2. **HTTP/1.1 与请求头**：`build_request` 请求行改为 `HTTP/1.1`，补充 `User-Agent`（桌面 Chrome 兼容串）、`Accept`、`Accept-Language: zh-CN,zh;q=0.9,en;q=0.8`；请求缓冲 `640→1024`；TLS 读取总超时 30s→60s、空闲 3s→6s，慢站点不再提前放弃。
3. **现代 CSS 解析**：`parse_css` 改为有界递归块扫描（`css_parse_block`/`css_scan_prelude`/`css_block_end`/`css_handle_at`），字符串、注释、括号、嵌套花括号正确配对；`@media` 用新模块 `html_css_media` 按 1280×800 视口求值后解析内层，`@supports/@layer/@container/@scope/@starting-style` 继续解析内层，`@keyframes/@font-face/@page/@property` 整块跳过；顶层逗号拆分选择器保护 `:is(.a,.b)` 参数内逗号；规则块内嵌套规则整段跳过。
4. **CSS 变量**：新增 `apps/src/html_css_var.rs` 固定容量变量表（64 个变量、名 40B、值 96B、深度 8）与 `var()` 展开：支持顶层逗号 fallback、嵌套括号/引号、大小写不敏感 `var(`、缺失/自引用/超长返回 None；`parse_css` 两遍扫描，第一遍收集 `:root`/`html` 上的 `--x`（`html_css_decl::is_custom_prop`/`root_selector`），第二遍生成规则时在 `apply_decl` 展开，失败整条声明作废并保留前值。
5. **选择器与层叠**：`simple_match` 升级为有界递归匹配，支持 `:root`/`:link/:any-link/:visited`、`:not()/:is()/:where()`；`split_selector` 感知括号/方括号/引号，不在伪类参数内切空格或 `>`；`class_has` 前先按 `css_unescape` 解反斜杠与十六进制转义，匹配 Tailwind 的 `hover\:bg-blue-500`、`md\:flex`、`w-1\/2`；`CssStyle` 新增 `bold_set/italic_set/big_set`，作者规则和内联的 `font-weight:normal`、`font-style:normal`、`font-size` 现在能覆盖 `h1`/`b`/`i` 的 UA 样式，继承按 `*_set` 判定。
6. **声明解析扩充**：`html_css_color::parse_shorthand` 从 `background` 简写括号外记号提取颜色（`#fff url(...) no-repeat`、`url(...) #336699`）；`html_css_decl::font_size_big` 将 ≥24px（含 rem/em/pt 换算与 larger/x-large 关键词）映射大字号；`clip_hides` 识别 `clip: rect(0,0,0,0)` 与 `clip-path: inset(50%)` 隐藏 `.sr-only`；另处理 `content-visibility:hidden` 与 `opacity:0`。
7. **HTML 现代语义**：`html_tag::has_attr` 解析布尔属性（大小写不敏感、不把 `data-hidden` 当 `hidden`、跳过引号值）；`effective_style` 对 `hidden`/`inert`/`aria-hidden="true"`/无 `open` 的 `<dialog>` 整棵子树隐藏；`strip_html` 跳过 `<template>/<svg>/<canvas>` 子树；`html_tag::placeholder` 为 `<iframe>`/`<video>`/`<audio>` 输出 `[内嵌内容]`/`[视频]`/`[音频]`。
8. **外链资源解压**：`load_resources` 新增独立 `RES_PLAIN[SUB_CAP]`，外链 CSS/JS 按 `Content-Encoding` 调 `inflate::decode_body_fill` 解压（截断打印 `[APP] resource truncated at cap`），CSS 摘注释后解析、JS 追加；不再把 gzip 样式表当文本解析，也不覆盖页面正文正在使用的 `PLAIN/DECODED`。

## 测试与验证

- 新宿主机用例：`scripts/browser-css-media-selftest.rs` 48 checks 0 failures（screen/print/not/only、min/max-width/height、范围语法、em/rem/px、orientation、prefers-*、hover/pointer、布尔特性、逗号列表与畸形查询）；`scripts/browser-css-var-selftest.rs` 31 checks 0 failures（变量表覆盖、空白裁剪、链式展开、fallback 嵌套、大小写、自引用/深链、输出溢出、`has_var`）。两者 `.sh` 已登记 `scripts/ci_host.py`。
- 既有宿主机用例扩充并通过：`browser-css-color-selftest.sh` 277 checks 0 failures（新增 `parse_shorthand` 7 例）；`browser-display-selftest.sh` 110 checks 0 failures（新增 `root_selector`/`font_size_big`（含 px/rem/em/pt/关键词）/`clip_hides`/`css_unescape`/`is_custom_prop`）；`browser-tag-selftest.sh` 108 checks 0 failures（新增 `has_attr` 与 iframe/video/audio 占位）。
- `HOSTCC=/home/user/.novus-tools/ccwrapbin/cc make precheck`：4/4 PASS（18 文件，静态分析 0 finding）。
- 全量宿主机测试：`PATH=$HOME/.cargo/bin:$PATH HOSTCC=/home/user/.novus-tools/ccwrapbin/cc python3 scripts/ci_host.py` → 183 PASS / 0 FAIL（含新增 2 个浏览器用例；`display-selftest.sh` 需从主工作树 build 复制 `icons_blobs.h`/`nd_font_fallback.h` 后通过）。
- Rust 编译：`CLANG=/home/user/.novus-tools/clangwrap CARGO_TARGET_DIR=/tmp/novus-browser/apps/target cargo check --bin browser` 与 `cargo build --release --bin browser` exit=0（仅既有 lib 5 条 warning + 既有 `paint` dead_code warning）。
- C 语法检查：`gcc -fsyntax-only ... -Wall -Wextra -Werror drivers/net/net_http.c` exit=0。
- 文档校验：`check_ui_copy.py` 0 FAIL、`check_docs_links.py` 0 broken、`check_version_consistency.py` 16/16 PASS。
- 环境边界：Linux 云主机无 `x86_64-w64-mingw32-gcc` 与 QEMU，未执行完整 NOVUS.EFI/ISO 构建和 QEMU 截图实测；外链解压与 CSS 视图求值仅由宿主机模块用例与编译检查验证，需在后续含 mingw/QEMU 环境补端到端截图。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/bin/browser.rs` | 5268 | `c94e79e9c0e44cd26fc432d0922c3864` |
| `apps/src/html_css_color.rs` | 287 | `b94dcc047e59c3db632eee28850e2827` |
| `apps/src/html_css_decl.rs` | 525 | `c69ea3f15ee4e1b90f4752104117cea9` |
| `apps/src/html_tag.rs` | 576 | `1a15299b8e9ea9c52ede02e5bf1a3476` |
| `apps/src/lib.rs` | 81 | `124a62cd67e6c928f891865647849a26` |
| `apps/src/html_css_media.rs` | 435 | `a51c6c21124bcfdce3774cc4873c09aa` |
| `apps/src/html_css_var.rs` | 227 | `fe71972ebfea65121b6cd544678ed7af` |
| `drivers/net/net_http.c` | 525 | `7c9c10cf92d6ed7ebb3f8b1c705f9439` |
| `drivers/net/net_http.h` | 63 | `aac677fd04564d78edfc65ff2e4f1229` |
| `scripts/browser-css-color-selftest.rs` | 273 | `7dc1bf3b656628b089dd93412f068820` |
| `scripts/browser-css-media-selftest.rs` | 76 | `3cc0df3c7894ee93326da44ac3ae1b28` |
| `scripts/browser-css-media-selftest.sh` | 26 | `0be0f3bbbd520b46eb3efbb0f1191246` |
| `scripts/browser-css-var-selftest.rs` | 119 | `2a11f7e46698d843313b3136cf138e9b` |
| `scripts/browser-css-var-selftest.sh` | 26 | `4ff346a2fc69eea351bf34da2407fd59` |
| `scripts/browser-display-selftest.rs` | 274 | `45dbb7bc36db986415fbbdb446d87c21` |
| `scripts/browser-tag-selftest.rs` | 423 | `85f179a850d184f8e3b3346c1ad43188` |
| `scripts/ci_host.py` | 584 | `d543067a4e930b78a706e8ec690a5f94` |
