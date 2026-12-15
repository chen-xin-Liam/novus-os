//! 宿主机用例：文件管理器列表的滚轮滚动与选中锚定。
//!
//! 直接编译 `apps/src/listview.rs`（文件管理器实际用的同一份代码）。
//! 每条都对应一个真会遇到的场景：
//! - 一格滚轮三行；向上滚到顶停在 0，向下滚到底停在「最后一屏」的起点，
//!   再滚不会把最后一屏滚出画面（露出空白）；
//! - 条目数少于一屏时怎么滚都不动；空目录不动；
//! - 一屏算 0 行（窗口极矮）按 1 行处理，不能除零也不能把 offset 顶到 dn；
//! - 滚完之后选中行若还在画面里就不动，滚出画面就锚到可见窗口第一行，
//!   空列表归 0。
//!
//! 编译方式见 scripts/listview-selftest.sh。

#[path = "../apps/src/listview.rs"]
mod listview;

use listview::{anchored, wheel_offset};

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

fn main() {
    let mut bad = 0u32;

    /* 一屏 10 行、20 个条目：offset 的合法区间是 0..=10。 */
    eq("down-one", wheel_offset(0, 20, 10, -1), 3, &mut bad);
    eq("down-two", wheel_offset(0, 20, 10, -2), 6, &mut bad);
    eq("up-one", wheel_offset(3, 20, 10, 1), 0, &mut bad);
    eq("up-past-top", wheel_offset(3, 20, 10, 5), 0, &mut bad);
    eq("down-past-bottom", wheel_offset(0, 20, 10, -5), 10, &mut bad);
    eq("bottom-stays", wheel_offset(10, 20, 10, -1), 10, &mut bad);
    eq("bottom-up", wheel_offset(10, 20, 10, 1), 7, &mut bad);

    /* 最后一屏刚好填满：21 个条目，max_off = 11。 */
    eq("odd-dn", wheel_offset(0, 21, 10, -4), 11, &mut bad);
    eq("odd-dn-up", wheel_offset(11, 21, 10, 1), 8, &mut bad);

    /* 条目少于一屏：任何方向都不动。 */
    eq("short-list", wheel_offset(0, 4, 10, -1), 0, &mut bad);
    eq("exact-screen", wheel_offset(0, 10, 10, -1), 0, &mut bad);

    /* 空目录、没有一屏、零格。 */
    eq("empty", wheel_offset(0, 0, 10, -1), 0, &mut bad);
    eq("no-room", wheel_offset(0, 20, 0, -1), 3, &mut bad);
    eq("no-room-bottom", wheel_offset(0, 20, 0, -100), 19, &mut bad);
    eq("zero-notch", wheel_offset(7, 20, 10, 0), 7, &mut bad);

    /* 陈旧 offset（目录刚被清空/重建）也要钳回合法区间。 */
    eq("stale-offset", wheel_offset(30, 20, 10, 1), 10, &mut bad);

    /* 选中行锚定：在画面里不动，滚出画面锚到可见窗口第一行。 */
    eq("sel-visible", anchored(5, 0, 10, 20), 5, &mut bad);
    eq("sel-last-visible", anchored(9, 0, 10, 10), 9, &mut bad);
    eq("sel-above", anchored(0, 3, 10, 20), 3, &mut bad);
    eq("sel-below", anchored(15, 0, 10, 20), 0, &mut bad);
    eq("sel-below-mid", anchored(15, 3, 10, 20), 3, &mut bad);
    eq("sel-empty", anchored(4, 0, 10, 0), 0, &mut bad);
    eq("sel-stale-offset", anchored(0, 12, 10, 20), 12, &mut bad);

    let checks = unsafe { CHECKS };
    println!("listview-selftest: {} checks, {} failures", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
}
