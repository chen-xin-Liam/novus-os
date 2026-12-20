//! Host-side check for `apps/src/html_color.rs` (the CSS colour names the
//! browser accepts from `style=""`, a stylesheet or a legacy `color=`).
//!
//! Before the table existed the browser knew 21 names. Anything else - which
//! is most of what a real page writes - made `parse_color()` return None and
//! the declaration was dropped without a word: a crimson heading, a
//! whitesmoke card and a tomato warning line all rendered in the body colour.
//! Nothing on the page says a style went missing; it just looks flatter than
//! the author meant.
//!
//! Three things are pinned: every name the old code knew still resolves to the
//! same value, a representative set of names that used to fail now resolve to
//! their CSS Color 3 value, and a name that is not in the table is still
//! refused rather than guessed at.

#[path = "../apps/src/html_color.rs"]
mod html_color;

use html_color::rgb;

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

fn is(name: &str, want: u32) {
    let got = rgb(name.as_bytes());
    check(got == Some(want), name);
}

fn main() {
    /* the 21 names the browser already knew: same value, byte for byte */
    is("black", 0x000000);
    is("white", 0xFFFFFF);
    is("red", 0xFF0000);
    is("green", 0x008000);
    is("blue", 0x0000FF);
    is("yellow", 0xFFFF00);
    is("cyan", 0x00FFFF);
    is("aqua", 0x00FFFF);
    is("magenta", 0xFF00FF);
    is("fuchsia", 0xFF00FF);
    is("gray", 0x808080);
    is("grey", 0x808080);
    is("silver", 0xC0C0C0);
    is("orange", 0xFFA500);
    is("purple", 0x800080);
    is("navy", 0x000080);
    is("teal", 0x008080);
    is("olive", 0x808000);
    is("maroon", 0x800000);
    is("lime", 0x00FF00);

    /* names that used to resolve to nothing */
    is("crimson", 0xDC143C);
    is("tomato", 0xFF6347);
    is("coral", 0xFF7F50);
    is("firebrick", 0xB22222);
    is("whitesmoke", 0xF5F5F5);
    is("gainsboro", 0xDCDCDC);
    is("lightgray", 0xD3D3D3);
    is("darkgray", 0xA9A9A9);
    is("dimgray", 0x696969);
    is("slategray", 0x708090);
    is("steelblue", 0x4682B4);
    is("royalblue", 0x4169E1);
    is("dodgerblue", 0x1E90FF);
    is("skyblue", 0x87CEEB);
    is("seagreen", 0x2E8B57);
    is("forestgreen", 0x228B22);
    is("gold", 0xFFD700);
    is("khaki", 0xF0E68C);
    is("hotpink", 0xFF69B4);
    is("plum", 0xDDA0DD);
    is("ivory", 0xFFFFF0);
    is("aliceblue", 0xF0F8FF);

    /* the American/British spelling pairs are the same colour */
    check(rgb(b"lightgrey") == rgb(b"lightgray"), "lightgrey == lightgray");
    check(rgb(b"darkgrey") == rgb(b"darkgray"), "darkgrey == darkgray");
    check(rgb(b"dimgrey") == rgb(b"dimgray"), "dimgrey == dimgray");
    check(rgb(b"slategrey") == rgb(b"slategray"), "slategrey == slategray");

    /* case-insensitive, as CSS says */
    is("Crimson", 0xDC143C);
    is("WHITESMOKE", 0xF5F5F5);
    is("LightGray", 0xD3D3D3);

    /* not a colour of ours: refused, not guessed at */
    check(rgb(b"nosuchcolor").is_none(), "nosuchcolor refused");
    check(rgb(b"").is_none(), "empty name refused");
    check(rgb(b"crimso").is_none(), "truncated name refused");
    /* `transparent` is parse_color()'s job (it means "paint nothing"), not a name */
    check(rgb(b"transparent").is_none(), "transparent is not a table name");

    /* the table has not been shortened by accident */
    check(html_color::count() >= 59, "table size");

    unsafe {
        if FAILURES == 0 {
            println!("[BROWSER-COLOR-TEST] {} checks, 0 failures", CHECKS);
        } else {
            println!("[BROWSER-COLOR-TEST] {} checks, {} failures", CHECKS, FAILURES);
            std::process::exit(1);
        }
    }
}
