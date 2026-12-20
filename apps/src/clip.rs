//! 文件管理器的剪贴板策略（纯逻辑，宿主机可测）。
//!
//! 这里只放「这一下该不该动手、不该动手时该说什么」这两件事：
//! 快捷键映射、以及复制/粘贴被挡住时的原因文案。真正的搬运在
//! `bin/fileman.rs` 里，和 fs 绑死，搬不出来也不需要搬。
//!
//! 分成独立模块是因为此前的两处文案都在骗人：在「应用/进程」这类
//! 虚目录里按复制，提示「当前项不能复制」——听起来像这一项坏了，
//! 其实是整个视图不能写；剪贴板里明明有东西，只是当前视图不是磁盘，
//! 粘贴却报「剪贴板为空」——用户会去重新复制一遍，然后再被同一个
//! 谎话挡一次。这两种情况下正确的提示都只和「视图是不是磁盘目录」
//! 有关，是纯函数，能直接测。

/// 剪贴板动作。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Action {
    Copy,
    Cut,
    Paste,
}

/// Ctrl+字母 → 动作。只认 C/X/V，其它字母返回 None，让调用方继续做
/// 自己的判断（例如 Ctrl+L 跳地址栏）。
pub fn ctrl_action(key: u32) -> Option<Action> {
    match key {
        k if k == 'c' as u32 || k == 'C' as u32 => Some(Action::Copy),
        k if k == 'x' as u32 || k == 'X' as u32 => Some(Action::Cut),
        k if k == 'v' as u32 || k == 'V' as u32 => Some(Action::Paste),
        _ => None,
    }
}

/// 复制/剪切能否进行。三种失败原因分开说，都不含具体文件名——文件名
/// 由调用方自己拼。
pub fn copy_guard(disk: bool, has_row: bool, path_ok: bool) -> Result<(), &'static str> {
    if !disk {
        return Err("这个位置只能浏览：请先打开一个磁盘目录");
    }
    if !has_row {
        return Err("没有选中项");
    }
    if !path_ok {
        return Err("路径过长");
    }
    Ok(())
}

/// 粘贴能否进行。剪贴板为空和「视图不能写」是两件事，必须分开报，
/// 否则用户会一直去复制，永远看不到真正的原因。
pub fn paste_guard(clip_valid: bool, disk: bool) -> Result<(), &'static str> {
    if !clip_valid {
        return Err("剪贴板为空");
    }
    if !disk {
        return Err("这个位置不能粘贴：请先打开一个磁盘目录");
    }
    Ok(())
}

/// 复制/剪切成功后状态栏的话。
pub fn copied_note(cut: bool) -> &'static str {
    if cut {
        "已剪切到剪贴板"
    } else {
        "已复制到剪贴板"
    }
}
