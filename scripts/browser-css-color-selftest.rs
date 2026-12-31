//! Host-side check for `apps/src/html_css_color.rs` — the one place that turns a
//! `color:` / `background-color:` value into `0xRRGGBB`.
//!
//! Why it matters: the browser drops a colour declaration it cannot parse, with
//! no error and no broken layout. A page that writes `hsl(210 50% 40%)` or
//! `#3366ff80` used to lose the whole declaration and paint in the body colour,
//! which reads to the author as "my CSS is wrong" rather than "the browser is
//! incomplete".
//!
//! Pinned here: the four syntaxes (`#hex`, `rgb()`, `hsl()`, names), the value
//! each must produce, and the malformed inputs that must stay refused instead of
//! turning into some nearby colour.

#![allow(dead_code)]

#[path = "../apps/src/html_color.rs"]
mod html_color;
#[path = "../apps/src/html_css_color.rs"]
mod html_css_color;

use html_css_color::{is_light, parse, parse_shorthand};

static mut CHECKS: u32 = 0;
static mut FAILURES: u32 = 0;

fn check(ok: bool, what: &str) {
    unsafe {
        CHECKS += 1;
        if !ok {
            FAILURES += 1;
            println!("FAIL {}: {}", CHECKS, what);
        }
    }
}

fn is(v: &str, want: u32) {
    let got = parse(v.as_bytes());
    if got != Some(want) {
        unsafe { CHECKS += 1; FAILURES += 1 };
        println!("FAIL {}: {:?} -> {:?}, want {:06X}", unsafe { CHECKS }, v, got, want);
    } else {
        unsafe { CHECKS += 1 };
    }
}

fn is_none(v: &str) {
    let got = parse(v.as_bytes());
    check(got.is_none(), &format!("{:?} must be refused, got {:?}", v, got));
}

fn main() {
    /* ---- names still go through html_color ---- */
    is("red", 0xFF0000);
    is("crimson", 0xDC143C);
    is("tomato", 0xFF6347);
    is("steelblue", 0x4682B4);
    is("whitesmoke", 0xF5F5F5);
    is("gainsboro", 0xDCDCDC);
    is("LightGray", 0xD3D3D3);
    is("  red  ", 0xFF0000);

    /* ---- the whole CSS Color 4 named table is present ----
     * 148 个标准名字，一个都不能少：漏掉哪个名字都只是让那条声明被静默
     * 丢弃，作者看不出区别。这里只钉"名字能被认出来"，值由下面那张抽检表
     * 和用例顶部的逐值断言负责；重名和大小写由结构检查兜住。 */
    const NAMES: [&str; 148] = [
    "aliceblue", "antiquewhite", "aqua", "aquamarine", "azure", "beige",
    "bisque", "black", "blanchedalmond", "blue", "blueviolet", "brown",
    "burlywood", "cadetblue", "chartreuse", "chocolate", "coral", "cornflowerblue",
    "cornsilk", "crimson", "cyan", "darkblue", "darkcyan", "darkgoldenrod",
    "darkgray", "darkgreen", "darkgrey", "darkkhaki", "darkmagenta", "darkolivegreen",
    "darkorange", "darkorchid", "darkred", "darksalmon", "darkseagreen", "darkslateblue",
    "darkslategray", "darkslategrey", "darkturquoise", "darkviolet", "deeppink", "deepskyblue",
    "dimgray", "dimgrey", "dodgerblue", "firebrick", "floralwhite", "forestgreen",
    "fuchsia", "gainsboro", "ghostwhite", "gold", "goldenrod", "gray",
    "green", "greenyellow", "grey", "honeydew", "hotpink", "indianred",
    "indigo", "ivory", "khaki", "lavender", "lavenderblush", "lawngreen",
    "lemonchiffon", "lightblue", "lightcoral", "lightcyan", "lightgoldenrodyellow", "lightgray",
    "lightgreen", "lightgrey", "lightpink", "lightsalmon", "lightseagreen", "lightskyblue",
    "lightslategray", "lightslategrey", "lightsteelblue", "lightyellow", "lime", "limegreen",
    "linen", "magenta", "maroon", "mediumaquamarine", "mediumblue", "mediumorchid",
    "mediumpurple", "mediumseagreen", "mediumslateblue", "mediumspringgreen", "mediumturquoise", "mediumvioletred",
    "midnightblue", "mintcream", "mistyrose", "moccasin", "navajowhite", "navy",
    "oldlace", "olive", "olivedrab", "orange", "orangered", "orchid",
    "palegoldenrod", "palegreen", "paleturquoise", "palevioletred", "papayawhip", "peachpuff",
    "peru", "pink", "plum", "powderblue", "purple", "rebeccapurple",
    "red", "rosybrown", "royalblue", "saddlebrown", "salmon", "sandybrown",
    "seagreen", "seashell", "sienna", "silver", "skyblue", "slateblue",
    "slategray", "slategrey", "snow", "springgreen", "steelblue", "tan",
    "teal", "thistle", "tomato", "turquoise", "violet", "wheat",
    "white", "whitesmoke", "yellow", "yellowgreen",
    ];
    for n in NAMES.iter() {
        let got = parse(n.as_bytes());
        check(got.is_some(), &format!("{:?} must parse to a colour, got {:?}", n, got));
    }
    check(html_color::count() == 148, "table holds 148 names");
    /* 每个名字都小写、长度合理，且表里没有重名：查表是线性 eq_ci 扫描，
     * 一个重复条目只会在 148 次比较里多花一次，但重复意味着有人手抄了一行，
     * 抄错的那行永远不会被用到。 */
    let mut lower_ok = true;
    let mut dup = false;
    for (i, a) in NAMES.iter().enumerate() {
        let a: &str = a;
        if a.bytes().any(|c| c.is_ascii_uppercase()) || a.is_empty() {
            lower_ok = false;
        }
        for b in NAMES.iter().skip(i + 1) {
            if a.eq_ignore_ascii_case(b) {
                dup = true;
            }
        }
    }
    check(lower_ok, "every name in the table is lower case");
    check(!dup, "no name appears twice");
    /* 同色异名和英美拼写双份必须给出同一个值，否则页面在 gray/grey 之间
     * 换了写法就会换颜色。 */
    for (x, y) in [
        ("gray", "grey"), ("dimgray", "dimgrey"), ("lightgray", "lightgrey"),
        ("darkgray", "darkgrey"), ("slategray", "slategrey"),
        ("darkslategray", "darkslategrey"), ("dimgrey", "dimgray"),
        ("aqua", "cyan"), ("fuchsia", "magenta"),
    ] {
        check(parse(x.as_bytes()) == parse(y.as_bytes()), &format!("{} == {}", x, y));
    }

    /* ---- names added past the old 65-entry table (spot values) ---- */
    is("rebeccapurple", 0x663399);
    is("indigo", 0x4B0082);
    is("teal", 0x008080);
    is("gold", 0xFFD700);
    is("salmon", 0xFA8072);
    is("tan", 0xD2B48C);
    is("chocolate", 0xD2691E);
    is("coral", 0xFF7F50);
    is("khaki", 0xF0E68C);
    is("orchid", 0xDA70D6);
    is("sienna", 0xA0522D);
    is("plum", 0xDDA0DD);
    is("violet", 0xEE82EE);
    is("wheat", 0xF5DEB3);
    is("beige", 0xF5F5DC);
    is("ivory", 0xFFFFF0);
    is("linen", 0xFAF0E6);
    is("azure", 0xF0FFFF);
    is("aliceblue", 0xF0F8FF);
    is("darkolivegreen", 0x556B2F);
    is("mediumseagreen", 0x3CB371);
    is("navajowhite", 0xFFDEAD);
    is("papayawhip", 0xFFEFD5);
    is("peru", 0xCD853F);
    is("rosybrown", 0xBC8F8F);
    is("seagreen", 0x2E8B57);
    is("springgreen", 0x00FF7F);
    is("thistle", 0xD8BFD8);
    is("tomato", 0xFF6347);
    is("turquoise", 0x40E0D0);
    is("REBECCAPURPLE", 0x663399);
    is("RebeccaPurple", 0x663399);
    /* ---- #hex: 3, 4, 6, 8 digits, with or without '#' ---- */
    is("#f00", 0xFF0000);
    is("#F00", 0xFF0000);
    is("f00", 0xFF0000);
    is("#ff0000", 0xFF0000);
    is("ff0000", 0xFF0000);
    is("#fff", 0xFFFFFF);
    is("#123456", 0x123456);
    /* 4 and 8 digits carry alpha; the canvas has no compositing, so the colour
     * is still worth painting — dropping it entirely is strictly worse. */
    is("#f00a", 0xFF0000);
    is("#0f08", 0x00FF00);
    is("#ff000080", 0xFF0000);
    is("#12345678", 0x123456);
    is_none("#ff");
    is_none("#12345");
    is_none("#ggg");
    is_none("#");
    is_none("# 123456");

    /* ---- rgb()/rgba(): commas, spaces, slash-alpha, percent, clamp ---- */
    is("rgb(255,0,0)", 0xFF0000);
    is("rgb(255 0 0)", 0xFF0000);
    is("rgb( 255 , 0 , 0 )", 0xFF0000);
    is("RGB(0,0,255)", 0x0000FF);
    is("rgb(100%,0%,0%)", 0xFF0000);
    is("rgb(50%,50%,50%)", 0x808080);
    is("rgba(0,128,255,0.5)", 0x0080FF);
    is("rgb(0 128 255 / 50%)", 0x0080FF);
    is("rgb(300,0,0)", 0xFF0000);
    is("rgba(1,2,3,1)", 0x010203);
    is_none("rgb(1,2)");
    is_none("rgb()");
    is_none("rgb(a,b,c)");
    is_none("rgb(1,2,3");

    /* ---- hsl()/hsla(): the hue wheel, greys, units, wraps ---- */
    is("hsl(0,100%,50%)", 0xFF0000);
    is("hsl(60,100%,50%)", 0xFFFF00);
    is("hsl(120,100%,50%)", 0x00FF00);
    is("hsl(180,100%,50%)", 0x00FFFF);
    is("hsl(240,100%,50%)", 0x0000FF);
    is("hsl(300,100%,50%)", 0xFF00FF);
    /* 30 deg is the middle of the first sector: half chroma, half green. */
    is("hsl(30,100%,50%)", 0xFF8000);
    /* 210 deg at half saturation / 40% lightness: #336699 is the CSS value. */
    is("hsl(210,50%,40%)", 0x336699);
    is("hsl(210 50% 40%)", 0x336699);
    is("hsla(210,50%,40%,0.5)", 0x336699);
    /* zero saturation is a pure grey, independent of hue */
    is("hsl(0,0%,50%)", 0x808080);
    is("hsl(200,0%,50%)", 0x808080);
    is("hsl(0,0%,100%)", 0xFFFFFF);
    is("hsl(0,0%,0%)", 0x000000);
    is("hsl(120,100%,25%)", 0x008000);
    /* `deg` suffix and hues outside 0..360 wrap */
    is("hsl(120deg,100%,50%)", 0x00FF00);
    is("hsl(480,100%,50%)", 0x00FF00);
    is("hsl(-120,100%,50%)", 0x0000FF);
    is_none("hsl(120,50)");
    is_none("hsl(120,50%,)");
    is_none("hsl()");

    /* ---- transparent is "paint nothing", not a colour name ---- */
    check(parse(b"transparent") == Some(0), "transparent -> 0");

    /* ---- background shorthand: first top-level colour token ---- */
    check(parse_shorthand(b"#ffffff") == Some(0xFFFFFF), "shorthand solid hex");
    check(parse_shorthand(b"#fff url(bg.png) no-repeat") == Some(0xFFFFFF),
          "shorthand colour before url");
    check(parse_shorthand(b"url(a.png) center/cover no-repeat #336699") == Some(0x336699),
          "shorthand colour after url");
    check(parse_shorthand(b"transparent linear-gradient(red, blue)") == Some(0),
          "shorthand transparent");
    check(parse_shorthand(b"linear-gradient(red, blue)") == None,
          "gradient only is not a solid background");
    check(parse_shorthand(b"url(no-color.png) no-repeat") == None,
          "no colour token");
    check(parse_shorthand(b"rgb(1, 2, 3) url(x)") == Some(0x010203),
          "shorthand functional colour");

    /* ---- unknown words stay unknown: no guessing ---- */
    is_none("nosuchcolor");
    is_none("");
    is_none("   ");
    is_none("crimso");

    /* ---- is_light(): 页面画布该配深字还是浅字 ----
     * 只判「浅/深」这一位。阈值 140（感知亮度），正红 76、正绿 150、
     * 正蓝 29 都在阈值两侧，正好卡住两种极端。 */
    check(!is_light(0x000000), "black is dark");
    check(is_light(0xFFFFFF), "white is light");
    check(is_light(0xF5F5F5), "#f5f5f5 page canvas is light");
    check(is_light(0xEEEEEE), "#eee is light");
    check(!is_light(0x010101), "#010101 is dark");
    check(is_light(0xCCCCCC), "#ccc is light");
    check(!is_light(0x666666), "#666 is dark");
    check(!is_light(0x808080), "mid grey (128) stays on the dark side");
    check(!is_light(0xFF0000), "pure red is dark (76)");
    check(is_light(0x00FF00), "pure green is light (150)");
    check(!is_light(0x0000FF), "pure blue is dark (29)");
    check(!is_light(0x1E90FF), "dodgerblue (122) stays on the dark side");
    check(is_light(0xFFFF00), "yellow is light");
    check(!is_light(0x000080), "navy is dark");

    unsafe {
        if FAILURES == 0 {
            println!("[BROWSER-CSS-COLOR-TEST] {} checks, 0 failures", CHECKS);
        } else {
            println!("[BROWSER-CSS-COLOR-TEST] {} checks, {} failures", CHECKS, FAILURES);
            std::process::exit(1);
        }
    }
}
