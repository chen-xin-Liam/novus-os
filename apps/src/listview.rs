//! 文件管理器详情列表的滚动与选中几何（纯逻辑，宿主机用例直接编译这一份）。
//!
//! 列表以前只认键盘：滚轮事件落到窗口里没有任何分支接手，条目超过一屏
//! 之后鼠标用户在列表上滚多久都不动，只能改用方向键或翻页键。这里把
//! 「滚一格走几行、滚到头停在哪、滚完之后选中行落在哪」收成两个纯函数，
//! 文件管理器只负责把结果写回 offset/sel，宿主机用例负责把边界钉住。
//!
//! 两条规则：
//! - 一格滚轮等于三行（和浏览器正文滚动的步长一致），向上滚不会小于 0，
//!   向下滚不会露出最后一屏之后再无内容的空白。
//! - 滚轮只挪视图，不拖选中行；选中行被滚出画面后，下一次按键或点击先
//!   把选中行拉回可见窗口的第一行，再在那个位置继续移动，这样方向键不会
//!   把画面拽回用户刚刚滚过去的位置。

/// 一格滚轮移动的行数（与浏览器正文滚动的步长一致）。
pub const WHEEL_ROWS: usize = 3;

/// 滚轮之后的视图起点。`notches` 为正表示向上（往列表开头），为负表示向下。
/// `shown` 是一屏能放下的行数，`dn` 是当前列表的条目数。
pub fn wheel_offset(offset: usize, dn: usize, shown: usize, notches: i32) -> usize {
    let shown = if shown == 0 { 1 } else { shown };
    let max_off = dn.saturating_sub(shown);
    let mut next = offset as i32 - notches.saturating_mul(WHEEL_ROWS as i32);

    if next < 0 {
        next = 0;
    }
    if next as usize > max_off {
        next = max_off as i32;
    }
    next as usize
}

/// 滚轮把视图挪开之后，选中行该落在哪里：已经在画面里就不动，滚出画面
/// 就拉回可见窗口的第一行（列表为空时归 0）。
pub fn anchored(sel: usize, offset: usize, shown: usize, dn: usize) -> usize {
    if dn == 0 {
        return 0;
    }
    if sel < offset || sel >= offset + shown {
        offset.min(dn - 1)
    } else {
        sel
    }
}
