//! Novus OS - 系统备份（整机快照、校验、列出与恢复）。
//!
//! 界面按键：1 创建整机快照（/Novus/backups/snapshot.nvbk），2 校验快照，
//! 3 统计条目，4 后按 Y 确认恢复到根文件系统。选择性目录备份与按路径恢复
//! 在终端使用 `backup dir` / `backup restore --path` 完成。

#![no_std]
#![no_main]

use novus_apps::backup::{self, BackupError, BackupKind, BackupInfo};
use novus_apps::backup_fs::SysFs;
use novus_apps::{ipc, sinfo, sys, ui, wm};

const SNAP_PATH: &str = "/Novus/backups/snapshot.nvbk";

#[derive(Clone, Copy)]
enum Status {
    Idle,
    Created { files: u64, dirs: u64, bytes: u64, archive: u64 },
    Verified { info: BackupInfo },
    Listed { entries: u64, files: u64, dirs: u64 },
    Restored { files: u64, dirs: u64, bytes: u64 },
    Error(BackupError),
    ConfirmRestore,
}

fn hex_prefix(digest: &[u8; 32]) -> [u8; 16] {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = [0u8; 16];
    let mut i = 0usize;
    while i < 8 {
        out[i * 2] = HEX[(digest[i] >> 4) as usize];
        out[i * 2 + 1] = HEX[(digest[i] & 0xf) as usize];
        i += 1;
    }
    out
}

fn draw_status(win: &mut wm::Win, accent: u32, status: Status) {
    match status {
        Status::Idle => {
            win.text(26, 128, ui::text(), ui::l("就绪：按 1 创建快照", "Ready: press 1 to create"));
        }
        Status::Created { files, dirs, bytes, archive } => {
            win.text(26, 124, accent, ui::l("已创建整机快照", "Snapshot created"));
            let mut b = ui::Buf::new();
            b.s(ui::l("文件 ", "files ")).num(files as u32)
                .s(ui::l("  目录 ", "  dirs ")).num(dirs as u32);
            win.text(26, 146, ui::text(), b.str());
            let mut b2 = ui::Buf::new();
            b2.s(ui::l("数据 ", "data ")).num(bytes as u32)
                .s(ui::l(" 字节  归档 ", " B  archive ")).num(archive as u32)
                .s(ui::l(" 字节", " B"));
            win.text(26, 164, ui::dim(), b2.str());
        }
        Status::Verified { info } => {
            win.text(26, 124, accent, ui::l("校验通过", "Verification OK"));
            let mut b = ui::Buf::new();
            b.s(ui::l("文件 ", "files ")).num(info.files as u32)
                .s(ui::l("  目录 ", "  dirs ")).num(info.dirs as u32)
                .s(ui::l("  数据 ", "  data ")).num(info.data_bytes as u32);
            win.text(26, 146, ui::text(), b.str());
            let hex = hex_prefix(&info.digest);
            let s = core::str::from_utf8(&hex).unwrap_or("");
            let mut b2 = ui::Buf::new();
            b2.s("SHA-256 ").s(s).s("...");
            win.text(26, 164, ui::dim(), b2.str());
        }
        Status::Listed { entries, files, dirs } => {
            win.text(26, 124, accent, ui::l("条目统计", "Entry list"));
            let mut b = ui::Buf::new();
            b.s(ui::l("条目 ", "entries ")).num(entries as u32)
                .s(ui::l("  文件 ", "  files ")).num(files as u32)
                .s(ui::l("  目录 ", "  dirs ")).num(dirs as u32);
            win.text(26, 146, ui::text(), b.str());
        }
        Status::Restored { files, dirs, bytes } => {
            win.text(26, 124, accent, ui::l("恢复完成", "Restore complete"));
            let mut b = ui::Buf::new();
            b.s(ui::l("文件 ", "files ")).num(files as u32)
                .s(ui::l("  目录 ", "  dirs ")).num(dirs as u32)
                .s(ui::l("  字节 ", "  bytes ")).num(bytes as u32);
            win.text(26, 146, ui::text(), b.str());
        }
        Status::Error(e) => {
            win.text(26, 124, 0x00d04040u32, ui::l("备份错误", "Backup error"));
            win.text(26, 146, ui::text(), e.text());
        }
        Status::ConfirmRestore => {
            win.text(26, 124, 0x00d08020u32,
                     ui::l("再按 Y 确认恢复整机快照，N 取消",
                           "Press Y to restore snapshot, N to cancel"));
        }
    }
}

fn draw(win: &mut wm::Win, accent: u32, status: Status) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    win.fill(0, 0, ui::cw(), 64, accent);
    win.text_big(20, 18, ui::on_color(accent), ui::l("系统备份", "System Backup"));
    win.text(20, 78, ui::dim(), SNAP_PATH);

    /* Key buttons. */
    let labels = [
        ui::l("1 创建快照", "1 Snapshot"),
        ui::l("2 校验", "2 Verify"),
        ui::l("3 条目", "3 List"),
        ui::l("4 恢复", "4 Restore"),
    ];
    let mut i = 0u32;
    while i < 4 {
        let x = 16 + (i as i16) * 110;
        win.fill(x, 94, 104, 26, ui::card_bg());
        win.text(x + 8, 100, ui::text(), labels[i as usize]);
        i += 1;
    }

    ui::card(win, 12, 130, ui::cw() - 24, 92);
    draw_status(win, accent, status);
    win.text(16, ui::ch() - 34, ui::dim(),
             ui::l("选择性目录备份：终端运行 backup dir ARCHIVE PATH...",
                   "Selective backup: run backup dir ARCHIVE PATH... in terminal"));
    win.text(16, ui::ch() - 18, ui::dim(),
             ui::l("恢复前自动校验全部内容哈希；Esc 退出", "Restore verifies all hashes first; Esc quits"));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] backup up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, 460, 300);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("系统备份", "System Backup"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, 460, 300);
    ui::init(sys_port);
    let mut accent = ui::accent();
    let mut status = Status::Idle;
    draw(&mut win, accent, status);

    loop {
        let mut redraw = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        win.destroy();
                        sys::exit(0);
                    }
                    match status {
                        Status::ConfirmRestore => {
                            if k == b'y' as u32 || k == b'Y' as u32 {
                                let mut fs = SysFs;
                                status = match backup::restore_backup(
                                    &mut fs, SNAP_PATH, "/", None,
                                ) {
                                    Ok(r) => Status::Restored {
                                        files: r.files, dirs: r.dirs, bytes: r.bytes,
                                    },
                                    Err(e) => Status::Error(e),
                                };
                            } else if k == b'n' as u32 || k == b'N' as u32 {
                                status = Status::Idle;
                            }
                            redraw = true;
                        }
                        _ => {
                            if k == b'1' as u32 {
                                let mut fs = SysFs;
                                status = match backup::create_snapshot(
                                    &mut fs, SNAP_PATH, BackupKind::Full, &[],
                                ) {
                                    Ok(s) => Status::Created {
                                        files: s.files, dirs: s.dirs,
                                        bytes: s.data_bytes, archive: s.archive_bytes,
                                    },
                                    Err(e) => Status::Error(e),
                                };
                                redraw = true;
                            } else if k == b'2' as u32 {
                                let mut fs = SysFs;
                                status = match backup::verify_backup(&mut fs, SNAP_PATH) {
                                    Ok(info) => Status::Verified { info },
                                    Err(e) => Status::Error(e),
                                };
                                redraw = true;
                            } else if k == b'3' as u32 {
                                let mut fs = SysFs;
                                let mut entries = 0u64;
                                let res = backup::list_backup(
                                    &mut fs, SNAP_PATH,
                                    &mut |_d, _m, _s, _p| { entries += 1; },
                                );
                                status = match res {
                                    Ok(info) => Status::Listed {
                                        entries, files: info.files, dirs: info.dirs,
                                    },
                                    Err(e) => Status::Error(e),
                                };
                                redraw = true;
                            } else if k == b'4' as u32 {
                                status = Status::ConfirmRestore;
                                redraw = true;
                            }
                        }
                    }
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, status);
        }
        sys::sleep_ticks(1);
    }
}
