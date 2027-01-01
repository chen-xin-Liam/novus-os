//! Windows-Explorer-style navigation tree and icon-view geometry.
//!
//! Pure logic used by `bin/fileman`: the navigation pane is a real,
//! collapsible tree (Home, Quick access, This PC, system locations) instead
//! of a flat sidebar, and the large-icon view lays entries out on a grid.
//! Keeping the row order and hit/scroll math here lets the host tests pin
//! the behaviour without booting QEMU.

/// A navigation tree row: either a collapsible group header or a destination.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum NavRow {
    Header(u8),
    Item(u8),
}

pub const NAV_MAX: usize = 32;
pub const NAV_GROUP_COUNT: usize = 3;

pub const GROUP_QUICK: u8 = 0;
pub const GROUP_PC: u8 = 1;
pub const GROUP_SYS: u8 = 2;

pub const ITEM_HOME: u8 = 0;
pub const ITEM_DESKTOP: u8 = 1;
pub const ITEM_DOWNLOADS: u8 = 2;
pub const ITEM_DOCUMENTS: u8 = 3;
pub const ITEM_PICTURES: u8 = 4;
pub const ITEM_MUSIC: u8 = 5;
pub const ITEM_VIDEOS: u8 = 6;
pub const ITEM_ROOT: u8 = 7;
pub const ITEM_DISK0: u8 = 8;
pub const ITEM_DISK1: u8 = 9;
pub const ITEM_DISK2: u8 = 10;
pub const ITEM_DISK3: u8 = 11;
pub const ITEM_MEDIA: u8 = 12;
pub const ITEM_APPS: u8 = 13;
pub const ITEM_DEVICES: u8 = 14;
pub const ITEM_PROCESSES: u8 = 15;
pub const ITEM_PROGRAMS: u8 = 16;
pub const ITEM_META: u8 = 17;
pub const ITEM_COUNT: u8 = 18;

/// Flatten the tree into visible rows. `open[g]` controls whether the items
/// below group header `g` are shown; headers themselves are always visible.
/// Home is pinned above the groups, matching Windows 11 Explorer.
pub fn nav_rows(open: &[bool; NAV_GROUP_COUNT], out: &mut [NavRow; NAV_MAX]) -> usize {
    let mut n = 0usize;

    out[n] = NavRow::Item(ITEM_HOME);
    n += 1;

    out[n] = NavRow::Header(GROUP_QUICK);
    n += 1;
    if open[GROUP_QUICK as usize] {
        for id in ITEM_DESKTOP..=ITEM_VIDEOS {
            out[n] = NavRow::Item(id);
            n += 1;
        }
    }

    out[n] = NavRow::Header(GROUP_PC);
    n += 1;
    if open[GROUP_PC as usize] {
        for id in ITEM_ROOT..=ITEM_MEDIA {
            out[n] = NavRow::Item(id);
            n += 1;
        }
    }

    out[n] = NavRow::Header(GROUP_SYS);
    n += 1;
    if open[GROUP_SYS as usize] {
        for id in ITEM_APPS..=ITEM_META {
            out[n] = NavRow::Item(id);
            n += 1;
        }
    }

    n
}

/// Disk path shown by a navigation item, if it is a real location.
pub fn item_path(id: u8) -> Option<&'static str> {
    match id {
        ITEM_HOME => Some("/Users/alice"),
        ITEM_DESKTOP => Some("/Users/alice/Desktop"),
        ITEM_DOWNLOADS => Some("/Users/alice/Downloads"),
        ITEM_DOCUMENTS => Some("/Users/alice/Documents"),
        ITEM_PICTURES => Some("/Users/alice/Pictures"),
        ITEM_MUSIC => Some("/Users/alice/Music"),
        ITEM_VIDEOS => Some("/Users/alice/Videos"),
        ITEM_ROOT => Some("/"),
        ITEM_DISK0 => Some("/disk0"),
        ITEM_DISK1 => Some("/disk1"),
        ITEM_DISK2 => Some("/disk2"),
        ITEM_DISK3 => Some("/disk3"),
        ITEM_MEDIA => Some("/media"),
        ITEM_META => Some("/.novusfs"),
        _ => None,
    }
}

/// Virtual sysinfo directory id for items backed by the system service.
pub fn item_virt(id: u8) -> Option<u8> {
    match id {
        ITEM_APPS => Some(0),
        ITEM_DEVICES => Some(1),
        ITEM_PROCESSES => Some(2),
        ITEM_PROGRAMS => Some(3),
        _ => None,
    }
}

/// Best navigation item for a disk path: exact match or a parent-folder
/// prefix, preferring the most specific folder (Documents beats Home).
pub fn item_for_path(path: &str) -> Option<u8> {
    let mut best = None;
    let mut best_len = 0usize;

    for id in 0..ITEM_COUNT {
        if item_path(id).is_none() {
            continue;
        }
        let p = item_path(id).unwrap();
        if p == "/" {
            if path == "/" {
                return Some(id);
            }
            continue;
        }
        let hit = path == p
            || (path.starts_with(p)
                && path.as_bytes().get(p.len()).copied() == Some(b'/'));
        if hit && p.len() >= best_len {
            best = Some(id);
            best_len = p.len();
        }
    }
    best
}

/// Highlight the item matching the current view (disk path or virtual dir).
pub fn item_for_view(disk: bool, path: &str, dir: u8) -> Option<u8> {
    if disk {
        item_for_path(path)
    } else {
        match dir {
            0 => Some(ITEM_APPS),
            1 => Some(ITEM_DEVICES),
            2 => Some(ITEM_PROCESSES),
            3 => Some(ITEM_PROGRAMS),
            _ => None,
        }
    }
}

/// Large-icon view column count.
pub const GRID_COLS: usize = 4;

pub fn grid_rows(dn: usize, cols: usize) -> usize {
    if cols == 0 {
        return 0;
    }
    (dn + cols - 1) / cols
}

/// Scroll a grid by whole rows. `offset` is kept aligned to a row start and
/// `notches` follows the rest of the system: positive is away from the user.
pub fn grid_offset(offset: usize, dn: usize, cols: usize, shown_rows: usize, notches: i32) -> usize {
    if cols == 0 {
        return 0;
    }
    let rows = grid_rows(dn, cols);
    let visible = if shown_rows == 0 { 1 } else { shown_rows };
    let max_row = rows.saturating_sub(visible);
    let cur = (offset / cols).min(max_row);
    let next = cur as i32 - notches;
    let next = if next < 0 {
        0
    } else if next as usize > max_row {
        max_row
    } else {
        next as usize
    };
    next * cols
}

/// Return the entry index under (x, y) in the icon grid.
pub fn grid_hit(
    x: i32,
    y: i32,
    x0: i16,
    y0: i16,
    cell_w: i16,
    cell_h: i16,
    cols: usize,
    shown_rows: usize,
    offset: usize,
    dn: usize,
) -> Option<usize> {
    if cols == 0 || cell_w <= 0 || cell_h <= 0 || shown_rows == 0 {
        return None;
    }
    if x < x0 as i32 || y < y0 as i32 {
        return None;
    }
    let col = ((x - x0 as i32) / cell_w as i32) as usize;
    let row = ((y - y0 as i32) / cell_h as i32) as usize;
    if col >= cols || row >= shown_rows {
        return None;
    }
    let base_row = offset / cols;
    let pos = (base_row + row) * cols + col;
    if pos < dn {
        Some(pos)
    } else {
        None
    }
}

/// Keep the selected icon visible: adjust the row-aligned offset only when
/// the selection leaves the current page.
pub fn grid_show_selected(
    sel: usize,
    offset: usize,
    cols: usize,
    shown_rows: usize,
    dn: usize,
) -> (usize, usize) {
    if dn == 0 || cols == 0 {
        return (0, 0);
    }
    let sel = sel.min(dn - 1);
    let visible = if shown_rows == 0 { 1 } else { shown_rows };
    let rows = grid_rows(dn, cols);
    let max_row = rows.saturating_sub(visible);
    let mut off_row = (offset / cols).min(max_row);
    let sel_row = sel / cols;
    if sel_row < off_row {
        off_row = sel_row;
    } else if sel_row >= off_row + visible {
        off_row = sel_row + 1 - visible;
    }
    if off_row > max_row {
        off_row = max_row;
    }
    (sel, off_row * cols)
}

/// Pull a scrolled-away selection back to the first visible grid row.
pub fn grid_anchor(sel: usize, offset: usize, cols: usize, shown_rows: usize, dn: usize) -> usize {
    if dn == 0 || cols == 0 {
        return 0;
    }
    let visible = if shown_rows == 0 { 1 } else { shown_rows };
    let off_row = offset / cols;
    let sel_row = sel / cols;
    if sel_row < off_row || sel_row >= off_row + visible {
        offset.min(dn - 1)
    } else {
        sel.min(dn - 1)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tree_collapses_groups() {
        let mut rows = [NavRow::Item(0); NAV_MAX];
        let n = nav_rows(&[true, true, false], &mut rows);
        assert_eq!(n, 1 + 1 + 6 + 1 + 6 + 1);
        assert_eq!(rows[0], NavRow::Item(ITEM_HOME));
        assert_eq!(rows[1], NavRow::Header(GROUP_QUICK));
        assert_eq!(rows[8], NavRow::Header(GROUP_PC));
    }

    #[test]
    fn path_matching_prefers_deepest_folder() {
        assert_eq!(item_for_path("/Users/alice/Documents/a.txt"), Some(ITEM_DOCUMENTS));
        assert_eq!(item_for_path("/Users/alice/other"), Some(ITEM_HOME));
        assert_eq!(item_for_path("/disk2/x"), Some(ITEM_DISK2));
        assert_eq!(item_for_path("/"), Some(ITEM_ROOT));
        assert_eq!(item_for_path("/nowhere"), None);
    }

    #[test]
    fn grid_scrolling_and_hit_test() {
        assert_eq!(grid_offset(0, 10, 4, 2, -1), 4);
        assert_eq!(grid_offset(4, 10, 4, 2, 1), 0);
        assert_eq!(grid_offset(0, 10, 4, 2, -9), 4);
        assert_eq!(grid_hit(10, 10, 0, 0, 100, 80, 4, 2, 4, 10), Some(5));
        assert_eq!(grid_hit(10, 10, 0, 0, 100, 80, 4, 2, 4, 4), None);
    }
}
