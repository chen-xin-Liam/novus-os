//! Host-side test for apps/src/clip.rs (bitwise copy of the policy).
//!
//! build: rustc --edition 2021 -O scripts/clip-selftest.rs -o /tmp/clip-selftest

#[path = "../apps/src/clip.rs"]
mod clip;

use clip::{copy_guard, copied_note, ctrl_action, paste_guard, Action};

fn main() {
    let mut checks = 0usize;
    let mut fails = 0usize;

    macro_rules! ok {
        ($cond:expr, $name:expr) => {{
            checks += 1;
            if !$cond {
                fails += 1;
                println!("FAIL {}", $name);
            }
        }};
    }

    /* ---- 快捷键：C/X/V 大小写都认 ---- */
    ok!(ctrl_action('c' as u32) == Some(Action::Copy), "key.lower.c");
    ok!(ctrl_action('C' as u32) == Some(Action::Copy), "key.upper.c");
    ok!(ctrl_action('x' as u32) == Some(Action::Cut), "key.lower.x");
    ok!(ctrl_action('X' as u32) == Some(Action::Cut), "key.upper.x");
    ok!(ctrl_action('v' as u32) == Some(Action::Paste), "key.lower.v");
    ok!(ctrl_action('V' as u32) == Some(Action::Paste), "key.upper.v");
    /* 别的键必须放行，尤其是 L（地址栏已经用它）和方向键 */
    ok!(ctrl_action('l' as u32).is_none(), "key.ctrl-l.free");
    ok!(ctrl_action('a' as u32).is_none(), "key.ctrl-a.free");
    ok!(ctrl_action(0x0D).is_none(), "key.enter.free");
    ok!(ctrl_action(0).is_none(), "key.none.free");

    /* ---- 复制：磁盘目录 + 有选中 + 路径合法 才放行 ---- */
    ok!(copy_guard(true, true, true).is_ok(), "copy.ok");
    let disk = copy_guard(false, true, true).unwrap_err();
    ok!(disk.contains("磁盘"), "copy.virtual.says.disk");
    /* 虚目录里不该再冒「当前项不能复制」那类把责任推给选中的话 */
    ok!(!disk.contains("当前项"), "copy.virtual.not.blame.item");
    ok!(copy_guard(true, false, true).unwrap_err() == "没有选中项", "copy.no.row");
    ok!(copy_guard(true, true, false).unwrap_err() == "路径过长", "copy.path.long");
    /* 虚目录且没选中时，先说视图（不然用户会以为是选中问题） */
    ok!(copy_guard(false, false, false).unwrap_err().contains("磁盘"), "copy.virtual.first");
    /* 文案不能为空，也不能带换行/裸 ASCII 错误码 */
    for msg in [
        copy_guard(false, true, true).unwrap_err(),
        copy_guard(true, false, true).unwrap_err(),
        copy_guard(true, true, false).unwrap_err(),
    ] {
        ok!(!msg.is_empty(), "copy.msg.nonempty");
        ok!(!msg.contains('\n'), "copy.msg.single.line");
    }

    /* ---- 粘贴：空剪贴板与只读视图分开报 ---- */
    ok!(paste_guard(true, true).is_ok(), "paste.ok");
    ok!(paste_guard(false, true).unwrap_err() == "剪贴板为空", "paste.empty");
    let v = paste_guard(true, false).unwrap_err();
    ok!(v.contains("磁盘"), "paste.virtual.says.disk");
    /* 关键回归：剪贴板里有东西时，绝不能再报「剪贴板为空」 */
    ok!(v != "剪贴板为空", "paste.virtual.not.report.empty");
    /* 两个都坏时先报空剪贴板：那才是用户刚做完的动作的反面 */
    ok!(paste_guard(false, false).unwrap_err() == "剪贴板为空", "paste.both.empty.first");

    /* ---- 状态栏文案 ---- */
    ok!(copied_note(false) == "已复制到剪贴板", "note.copy");
    ok!(copied_note(true) == "已剪切到剪贴板", "note.cut");
    ok!(copied_note(false) != copied_note(true), "note.distinct");

    println!("{} checks, {} failures", checks, fails);
    if fails > 0 {
        std::process::exit(1);
    }
}
