# 第 413 批：带 `!important` 的声明不再整条失效

## 1. 缺陷

`apps/src/bin/browser.rs::apply_decl()` 按属性名分派，右值直接用
`html_css_decl::split_decl()` 交出来的整串。`html_css_decl::strip_important()`
当时只有三个调用方——`is_none_value()`（display）、`visibility_value()`、
`decoration()`。其余属性的值都带着 `!important` 去比：

| 声明 | 交给谁比 | 结果 |
| --- | --- | --- |
| `color: red !important` | `html_css_color::parse(b"red !important")` | 认不出颜色名 → 整条丢弃 |
| `background-color: #ffcc00 !important` | 同上 | 认不出 hex → 整条丢弃 |
| `font-weight: bold !important` | `val.eq_ignore_ascii_case(b"bold")` | 不相等 → 不加粗 |
| `font-style: italic !important` | `eq_ignore_ascii_case(b"italic")` | 不相等 → 不斜体 |
| `text-align: center !important` | `html_align::of_value()` | 落进 `UNSET` → 继承外层 |

浏览器对认不出的值一律**静默丢弃整条声明**：不报错、不破版，只是那一处按
继承值画。作者改 CSS 改到怀疑自己，因为「同一行去掉 `!important` 就好了」。

`!important` 不是罕见写法：reset 样式表、WordPress 主题、老站点、邮件模板、
各种工具类里遍地都是（`.bold { font-weight: bold !important }` 是教科书式的
写法）。这个浏览器没有层叠权重（按文档顺序后写覆盖），`!important` 剥掉之后
值与不带它时完全一致，没有取舍空间。

## 2. 修法

`apps/src/html_css_decl.rs`：

- `strip_important()` 改成 `pub`（语义未变：只有整串尾部那一个 `important`
  记号才剥，`url(a!important)`、`red !importantx` 原样保留，`! important`
  中间带空白也照 CSS 语法认）；
- 新增 `pub fn value(v: &[u8]) -> &[u8]`：`strip_important(trim(v))`，一条声明
  右值拿去解析时的统一形态；
- 新增 `pub fn is_bold(v)` / `pub fn is_italic(v)`：把原来写在 `apply_decl()`
  里的两串比较搬进可被宿主机用例驱动的模块，先过 `value()` 再比。

`apps/src/bin/browser.rs::apply_decl()`：`split_decl()` 之后立刻
`let val = html_css_decl::value(raw);`，颜色、底色、字重、字重/斜体、对齐、
`display`、`visibility`、`text-decoration` 全部用这个 `val`。`split_decl()`
本身没改——需要原文的调用方不受影响。

`font-weight` 的取值口径不变（`bold`/`bolder`/600–900 加粗，`normal`/500 及
以下是常规），只是先剥 `!important`。

## 3. 证据

宿主机用例 `scripts/browser-display-selftest.rs`（本批从 57 扩到 **85 checks**，
新增 `html_align` / `html_color` / `html_css_color` 三个模块的 `#[path]` 包含，
直接驱动浏览器用的同一份代码）：

- `value()` 9 条：`red !important`→`red`、两端空白 + `!IMPORTANT`、
  `bold!important`（无空格）、`red ! important`、`url(a!important)` 原样、
  `red !importantx` 原样、`!important`→空、空输入；
- `is_bold()` 8 条 / `is_italic()` 4 条：带 `!important` 的真值，以及
  `normal`、`500 !important`、`boldx`、`italics`、空串这些必须为假的近邻；
- 三条集成断言：`html_css_color::parse(value(b"red !important")) == 0xFF0000`、
  `#3366ff !important`、`rgb(1,2,3) !important`；
- 两条对齐断言：`html_align::of_value(value(b"center !important")) == CENTER`、
  `justify!important == JUSTIFY`；
- 两条「旧路径确实是坏的」的锚点：`parse(b"red !important")` 与
  `of_value(b"center !important")` 都必须失败/`UNSET`——这是本条修复存在的理由。

| 项 | 结果 |
| --- | --- |
| 改后 | `html_css_decl: 85 checks, 0 failures` |
| 改前对照（同一份用例，把 `value()` 换成 `trim()`、`is_bold`/`is_italic` 不过 `value()`，等价 HEAD 行为） | `html_css_decl: 85 checks, 13 failures` |

改前对照的 13 条失败：`value strips important` / `value strips padded` /
`value strips no space` / `value bang space` / `value lone important` /
`bold important` / `bolder IMPORTANT` / `700 important` / `italic important` /
`color red important` / `color hex important` / `align center important` /
`align justify important`（对照工程 `C:\msys64\tmp\oldimp412\`）。

`apply_decl()` 本身不在宿主机用例的编译单元里（它在 `browser.rs`，依赖整个
浏览器）。本批把它的取值判断搬进 `html_css_decl`，并对 `browser.rs` 做了一次
类型检查：

```
rustc --edition 2021 --crate-name browser src\bin\browser.rs \
      --target x86_64-unknown-none -C panic=abort \
      --extern novus_apps=...\libnovus_apps.rmeta --emit=metadata
→ exit=0
```

（先编 `src/lib.rs` 的 metadata，同样 `exit=0`。）

## 4. 构建与全套用例

- `build_sync409.cmd` 末行 `exit=0`（`C:\msys64\tmp\m_sync409.log`），
  ISO `out/novus-live.iso` 72,972,288 B，md5 `F53E6008C0E49D07A59C6F1D55C9D397`
  ——与第 411/412 批逐字节相同。
- 全套 `ci_host.py`：`report.json` 的 `ok=true`，**155/155 pass**（0 条 status≠pass，
  报告 23:23:17 写入；本批用例本轮重跑日志 `browser-display-selftest.sh.log`
  23:21:02 为 `html_css_decl: 85 checks, 0 failures`）。

## 5. 如实说明（本轮没有的东西）

1. 本机 rustc 对 `apps` 这 14 个 bin 不收敛（第 409 批 §7.1 实测矩阵：fat LTO
   15 分钟 0 bin、thin 4 分钟 0 bin、LTO=false 10 分钟 0 bin）。镜像复用
   `build/ra412` 旧产物 + `apps.stamp.406`/`novusd.stamp.reuse406` 时间戳技巧，
   因此 **`apps/src` 的改动不进镜像，也没有 QEMU 截图**——ISO md5 与上一批
   逐字节一致就是这个原因，不是构建没跑（`disk-img iso` 目标确实重跑了）。
2. 因此本轮证据是「宿主机用例 + `browser.rs` metadata 编译」两层，不是像素层。
3. `gh` CLI 在本机未认证，签名用 `git verify-commit` 本地验证，没有远程 API
   的 `verified=true` 回执。
