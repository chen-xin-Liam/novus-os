//! Host-side test for apps/src/fsmsg.rs: the wording layer between the kernel
//! errno set and the file manager's status bar.
//!
//! build: rustc --edition 2021 -O scripts/fsmsg-selftest.rs -o /tmp/fsmsg-selftest
//!
//! Why this exists: every one of these messages used to be a single sentence
//! ("操作失败：名称已存在或文件系统不支持") that covered mutually exclusive
//! causes. The test pins down that each code now produces its own, actionable
//! sentence, that no message leaks a raw negative number to the user, and that
//! an unknown code still gets a sentence that does not claim a cause it cannot
//! know.

#[path = "../apps/src/fsmsg.rs"]
mod fsmsg;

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

    /* 成功文案就是用户看到的那一句，改动它等于改 UI，必须显式改测试。 */
    ok!(fsmsg::mkdir_note(0) == "已新建文件夹", "mkdir.ok.text");
    ok!(fsmsg::newfile_note(0) == "已新建文件", "newfile.ok.text");
    ok!(fsmsg::rename_note(0) == "已重命名", "rename.ok.text");
    ok!(fsmsg::move_note(0) == "已移动", "move.ok.text");

    /* 名字被占用：必须直说，不再夹带「文件系统不支持」。 */
    let dup = fsmsg::mkdir_note(fsmsg::EEXIST);
    ok!(dup.contains("已存在"), "mkdir.exists.says.exists");
    ok!(!dup.contains("不支持"), "mkdir.exists.no.unsupported");
    ok!(fsmsg::newfile_note(fsmsg::EEXIST).contains("已存在"), "newfile.exists");
    ok!(fsmsg::rename_note(fsmsg::EEXIST).contains("已存在"), "rename.exists");

    /* 只读卷：必须与「名字重复」分开，否则用户会一直换名字重试。 */
    let ro = fsmsg::mkdir_note(fsmsg::EROFS);
    ok!(ro.contains("只读"), "mkdir.rofs.says.readonly");
    ok!(!ro.contains("已存在"), "mkdir.rofs.not.exists");
    ok!(fsmsg::newfile_note(fsmsg::EROFS).contains("只读"), "newfile.rofs");

    /* 跨卷与「后端不支持 rename」：两条不同的出路，不能共用一句。 */
    let dev = fsmsg::move_note(fsmsg::EXDEV);
    let nsup = fsmsg::move_note(fsmsg::ENOTSUP);
    ok!(dev != nsup, "move.exdev.vs.notsup.differ");
    ok!(dev.contains("不同卷"), "move.exdev.says.volume");
    ok!(dev.contains("复制"), "move.exdev.suggests.copy");
    ok!(nsup.contains("不支持"), "move.notsup.says.unsupported");
    ok!(fsmsg::rename_note(fsmsg::EXDEV).contains("不同卷"), "rename.exdev");

    /* 空间不足有自己的一句话；-1（内核没给原因）必须两种可能都提，
     * 不能假装知道是哪一种。 */
    ok!(fsmsg::mkdir_note(fsmsg::ENOSPC).contains("空间不足"), "mkdir.enospc");
    let unknown = fsmsg::mkdir_note(-1);
    ok!(unknown.contains("空间不足") && unknown.contains("不支持"), "mkdir.unknown.both");

    /* 删除：四种互斥原因必须各说各的。原来它们共用一句「删除失败：目录非空
     * 或文件系统不支持」，照着「清空目录」去试，其实卡在只读卷上。 */
    ok!(fsmsg::delete_note(0) == "已删除", "delete.ok.text");
    let empty = fsmsg::delete_note(fsmsg::ENOTEMPTY);
    let rof = fsmsg::delete_note(fsmsg::EROFS);
    let prot = fsmsg::delete_note(fsmsg::EACCES);
    let busy = fsmsg::delete_note(fsmsg::EBUSY);
    ok!(empty.contains("还有内容"), "delete.notempty.says.entries");
    ok!(rof.contains("只读"), "delete.rofs.says.readonly");
    ok!(prot.contains("受保护"), "delete.eacces.says.protected");
    ok!(busy.contains("使用中"), "delete.ebusy.says.in.use");
    ok!(empty != rof && rof != prot && prot != busy,
        "delete.reasons.differ");
    ok!(!rof.contains("还有内容") && !empty.contains("只读"),
        "delete.reasons.not.crossed");
    ok!(fsmsg::delete_note(fsmsg::ENOENT).contains("不在"),
        "delete.enoent.says.gone");
    ok!(fsmsg::delete_note(fsmsg::ENOTDIR).contains("文件"),
        "delete.enotdir.says.file");
    ok!(fsmsg::delete_note(fsmsg::ENOTSUP).contains("不支持"),
        "delete.enotsup.says.unsupported");
    let del_unknown = fsmsg::delete_note(-1);
    ok!(del_unknown.contains("非空") && del_unknown.contains("不支持"),
        "delete.unknown.both");

    /* 任何文案都不许把裸错误码甩给用户，也不许带换行把状态栏撑开。 */
    let codes = [-1i64, 0, fsmsg::ENOSPC, fsmsg::EEXIST, fsmsg::ENOTSUP,
                 fsmsg::EXDEV, fsmsg::EROFS, fsmsg::ENOTEMPTY, fsmsg::ENOTDIR,
                 fsmsg::EACCES, fsmsg::EBUSY, fsmsg::ENOENT, fsmsg::EIO,
                 fsmsg::EINVAL, -999];
    for &c in codes.iter() {
        for msg in [fsmsg::mkdir_note(c), fsmsg::newfile_note(c),
                    fsmsg::move_note(c), fsmsg::rename_note(c),
                    fsmsg::delete_note(c)] {
            ok!(!msg.is_empty(), "msg.nonempty");
            ok!(!msg.contains('\n'), "msg.single.line");
            ok!(!msg.contains("-1"), "msg.no.raw.negative");
            ok!(!msg.contains("0x"), "msg.no.hex");
        }
    }

    /* 同一原因在不同操作里说同一件事：三处 EEXIST 文案都要含「已存在」，
     * 不能让「新建」说一套、「重命名」说另一套，用户会以为是不同问题。 */
    let e1 = fsmsg::mkdir_note(fsmsg::EEXIST);
    let e2 = fsmsg::newfile_note(fsmsg::EEXIST);
    let e3 = fsmsg::rename_note(fsmsg::EEXIST);
    ok!(e1.contains("已存在") && e2.contains("已存在") && e3.contains("已存在"),
        "exists.wording.consistent");

    println!("fsmsg-selftest: {} checks, {} failures", checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}
