//! Host test for `apps/src/html_css_media.rs`: does a CSS `@media` query
//! match the desktop viewport? Pins the common forms modern stylesheets use.

#[path = "../apps/src/html_css_media.rs"]
mod html_css_media;

use html_css_media::{matches, VIEWPORT_H, VIEWPORT_W};

fn main() {
    let w = VIEWPORT_W;
    let h = VIEWPORT_H;
    let mut checks = 0u32;
    let mut fails = 0u32;
    let mut t = |q: &str, want: bool| {
        checks += 1;
        let got = matches(q.as_bytes(), w, h);
        if got != want {
            fails += 1;
            println!("FAIL {:?}: got {}, want {}", q, got, want);
        }
    };

    t("", true);
    t("all", true);
    t("screen", true);
    t("SCREEN", true);
    t("print", false);
    t("speech", false);
    t("only screen", true);
    t("not print", true);
    t("not screen", false);
    t("not all and (min-width: 768px)", false);
    t("not all and (max-width: 768px)", true);
    t("screen and (min-width: 768px)", true);
    t("SCREEN AND (MIN-WIDTH: 768PX)", true);
    t("(min-width: 768px)", true);
    t("(min-width: 1280px)", true);
    t("(min-width: 1281px)", false);
    t("(max-width: 768px)", false);
    t("(max-width: 1280px)", true);
    t("(min-width: 48em)", true);
    t("(min-width: 80.1rem)", false);
    t("(min-width: 767.5px)", true);
    t("only screen and (min-width: 1024px)", true);
    t("(min-width: 768px) and (max-width: 1023px)", false);
    t("(min-width: 768px) and (max-width: 1280px)", true);
    t("(min-height: 800px)", true);
    t("(max-height: 799px)", false);
    t("(orientation: landscape)", true);
    t("(orientation: portrait)", false);
    t("(prefers-color-scheme: light)", true);
    t("(prefers-color-scheme: dark)", false);
    t("(prefers-color-scheme: dark), (min-width: 2000px)", false);
    t("(prefers-color-scheme: dark), print", false);
    t("print, screen", true);
    t("(prefers-reduced-motion: no-preference)", true);
    t("(prefers-reduced-motion: reduce)", false);
    t("(hover: hover)", true);
    t("(pointer: coarse)", false);
    t("(pointer: fine)", true);
    t("(color)", true);
    t("(monochrome)", false);
    t("(min-resolution: 2dppx)", false);
    t("(width >= 768px)", true);
    t("(width < 768px)", false);
    t("(width > 1000px)", true);
    t("(768px <= width <= 1024px)", false);
    t("(1024px <= width <= 1280px)", true);
    t("(height >= 800px)", true);
    t("screen and (min-width: 600px), print", true);

    println!("browser-css-media: {} checks, {} failures", checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}
