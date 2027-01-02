//! Host regression test for apps/src/explorer.rs: collapsible navigation tree
//! rows, deepest-folder highlighting, and large-icon grid geometry.

#[path = "../apps/src/explorer.rs"]
mod explorer;

use explorer::*;

static mut CHECKS: u32 = 0;

fn tick() {
    unsafe { CHECKS += 1 }
}

fn eq(name: &str, got: usize, want: usize, bad: &mut u32) {
    tick();
    if got != want {
        *bad += 1;
        println!("FAIL {}: got {}, want {}", name, got, want);
    }
}

fn eq_opt(name: &str, got: Option<u8>, want: Option<u8>, bad: &mut u32) {
    tick();
    if got != want {
        *bad += 1;
        println!("FAIL {}: got {:?}, want {:?}", name, got, want);
    }
}

fn main() {
    let mut bad = 0u32;
    let mut rows = [NavRow::Item(0); NAV_MAX];

    let n = nav_rows(&[true, true, false], &mut rows);
    eq("nav.default.rows", n, 16, &mut bad);
    tick();
    if rows[0] != NavRow::Item(ITEM_HOME) {
        bad += 1;
        println!("FAIL nav.first");
    }
    tick();
    if rows[1] != NavRow::Header(GROUP_QUICK) {
        bad += 1;
        println!("FAIL nav.quick-header");
    }
    eq("nav.default.pc-header", match rows[8] {
        NavRow::Header(g) => g as usize,
        _ => 99,
    }, GROUP_PC as usize, &mut bad);

    let n = nav_rows(&[false, false, false], &mut rows);
    eq("nav.all-collapsed", n, 4, &mut bad);
    let n = nav_rows(&[true, true, true], &mut rows);
    eq("nav.all-open", n, 21, &mut bad);
    tick();
    if rows[20] != NavRow::Item(ITEM_META) {
        bad += 1;
        println!("FAIL nav.all-open.last");
    }

    eq_opt("path.docs", item_for_path("/Users/alice/Documents/a.txt"), Some(ITEM_DOCUMENTS), &mut bad);
    eq_opt("path.home-child", item_for_path("/Users/alice/foo"), Some(ITEM_HOME), &mut bad);
    eq_opt("path.disk", item_for_path("/disk2/sub"), Some(ITEM_DISK2), &mut bad);
    eq_opt("path.root", item_for_path("/"), Some(ITEM_ROOT), &mut bad);
    eq_opt("path.meta", item_for_path("/.novusfs/fsinfo"), Some(ITEM_META), &mut bad);
    eq_opt("path.none", item_for_path("/other"), None, &mut bad);
    eq_opt("view.apps", item_for_view(false, "/", 0), Some(ITEM_APPS), &mut bad);
    eq_opt("item.virt", item_virt(ITEM_PROGRAMS), Some(3), &mut bad);
    eq_opt("item.virt.none", item_virt(ITEM_HOME), None, &mut bad);
    eq("grid.cols", GRID_COLS, 4, &mut bad);
    tick();
    if item_path(ITEM_DOCUMENTS) != Some("/Users/alice/Documents")
        || item_path(ITEM_APPS).is_some()
    {
        bad += 1;
        println!("FAIL item.path");
    }

    /* 10 items, 4 columns, 2 visible rows: page 0 = 0..7, page 1 = 4..9. */
    eq("grid.rows", grid_rows(10, 4), 3, &mut bad);
    eq("grid.rows.empty", grid_rows(0, 4), 0, &mut bad);
    eq("grid.down-one", grid_offset(0, 10, 4, 2, -1), 4, &mut bad);
    eq("grid.down-past", grid_offset(0, 10, 4, 2, -9), 4, &mut bad);
    eq("grid.up", grid_offset(4, 10, 4, 2, 1), 0, &mut bad);
    eq("grid.zero", grid_offset(4, 10, 4, 2, 0), 4, &mut bad);
    eq("grid.short", grid_offset(0, 4, 4, 2, -1), 0, &mut bad);
    eq("grid.hit", grid_hit(410, 10, 100, 0, 100, 80, 4, 2, 4, 10).unwrap_or(99), 7, &mut bad);
    eq("grid.hit.cell0", grid_hit(110, 10, 100, 0, 100, 80, 4, 2, 4, 10).unwrap_or(99), 4, &mut bad);
    eq("grid.hit.empty", grid_hit(110, 10, 100, 0, 100, 80, 4, 2, 12, 10).unwrap_or(99), 99, &mut bad);
    eq("grid.hit.outside", grid_hit(500, 10, 100, 0, 100, 80, 4, 2, 0, 10).unwrap_or(99), 99, &mut bad);

    let (s, o) = grid_show_selected(9, 0, 4, 2, 10);
    eq("grid.show.sel", s, 9, &mut bad);
    eq("grid.show.off", o, 4, &mut bad);
    let (_, o) = grid_show_selected(0, 4, 4, 2, 10);
    eq("grid.show.up", o, 0, &mut bad);
    eq("grid.anchor.visible", grid_anchor(5, 4, 4, 2, 10), 5, &mut bad);
    eq("grid.anchor.offscreen", grid_anchor(0, 4, 4, 2, 10), 4, &mut bad);
    eq("grid.anchor.empty", grid_anchor(0, 0, 4, 2, 0), 0, &mut bad);

    let checks = unsafe { CHECKS };
    println!("explorer-selftest: {} checks, {} failures", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
}
