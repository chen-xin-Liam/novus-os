//! 文件操作失败的「说人话」层。
//!
//! 内核从 `kernel/errno.h` 起就有一套可区分的错误码（EEXIST、EROFS、EXDEV、
//! ENOTSUP……），但文件管理器原来把每个失败都折成一句
//! 「操作失败：名称已存在或文件系统不支持」，让用户自己去猜是哪一种。
//! 猜错的代价很实在：新建文件夹时名字重复，用户会去怀疑磁盘坏了；剪切粘贴
//! 跨卷失败，用户会去反复重试同一件事。
//!
//! 这一层只做一件事：把内核返回的码翻成一句能指导下一步的话。它不碰文件
//! 系统，也没有 `std`，所以宿主机用例可以用 `#[path]` 直接编这一份文件，
//! 断言文案和映射（见 `scripts/fsmsg-selftest.rs`）。
//!
//! 码值与 `kernel/errno.h` 一一对应；这里抄一份而不是引用，是因为这个 crate
//! 是 `no_std` 且不依赖内核头文件。

pub const OK: i64 = 0;
pub const EINVAL: i64 = -2; /* malformed argument / not permitted here */
pub const EACCES: i64 = -5; /* refused by the kernel (program tree)   */
pub const ENOSPC: i64 = -8; /* no space left on device          */
pub const EBUSY: i64 = -9; /* object still in use                */
pub const EEXIST: i64 = -12; /* object already exists            */
pub const ENOENT: i64 = -13; /* object does not exist             */
pub const ENOTSUP: i64 = -18; /* operation not supported        */
pub const ENOTDIR: i64 = -24; /* a directory was required          */
pub const EXDEV: i64 = -26; /* the two are on different volumes */
pub const ENOTEMPTY: i64 = -27; /* the directory is not empty      */
pub const EIO: i64 = -29; /* the device reported an error       */
pub const EROFS: i64 = -32; /* read-only volume                 */

/// 「新建文件夹」的结果文案。`code` 是 `fs::mkdir_code()` 的返回值。
pub fn mkdir_note(code: i64) -> &'static str {
    match code {
        OK => "已新建文件夹",
        EEXIST => "名称已存在，换个名字",
        EROFS => "只读文件系统，不能新建文件夹",
        ENOSPC => "空间不足，无法新建文件夹",
        /* 剩下的 -1 是内核没有更具体原因的那一类（后端返回失败但没带
         * errno）。两种可能都摆出来，比只写「失败」有用，也不会撒谎说成
         * 其中确定的一种。 */
        _ => "新建文件夹失败：空间不足或文件系统不支持",
    }
}

/// 「新建文件」的结果文案。已经存在的名字由调用方先用 stat 判出来，
/// 因为 `open(O_CREAT)` 成功路径不返回码；`EEXIST` 传进来时直接说清楚。
pub fn newfile_note(code: i64) -> &'static str {
    match code {
        OK => "已新建文件",
        EEXIST => "名称已存在，换个名字",
        EROFS => "只读文件系统，不能新建文件",
        ENOSPC => "空间不足，无法新建文件",
        _ => "新建文件失败：空间不足或文件系统不支持",
    }
}

/// 剪切后粘贴（真正的 rename）的结果文案。
///
/// 跨卷和「后端不支持 rename」（FAT / ISO9660 / exFAT）是两条完全不同的
/// 出路：前者该改用复制，后者该换目标卷。原来两者共用一句「移动失败：
/// 目标已存在或文件系统不支持」，把可以继续操作的用户挡在门外。
pub fn move_note(code: i64) -> &'static str {
    match code {
        OK => "已移动",
        EXDEV => "移动失败：目标在不同卷，请改用复制",
        ENOTSUP => "移动失败：该文件系统不支持重命名，请改用复制",
        EEXIST => "移动失败：目标已存在",
        EROFS => "移动失败：目标为只读",
        _ => "移动失败：文件系统不支持或空间不足",
    }
}

/// F2 重命名的结果文案。
pub fn rename_note(code: i64) -> &'static str {
    match code {
        OK => "已重命名",
        EEXIST => "名称已存在，未做替换",
        EXDEV => "重命名失败：目标在不同卷",
        ENOTSUP => "重命名失败：该文件系统不支持重命名",
        EROFS => "重命名失败：只读文件系统",
        _ => "重命名失败：文件系统不支持",
    }
}

/// 删除的结果文案。`code` 是 `fs::unlink_code()` 的返回值。
///
/// 删除是四件完全不同的事走到了同一个对话框：目录里还有东西（该先清空）、
/// 这个卷只读（换个位置保存）、这是内置程序（根本不该删）、文件还开着
/// （先关掉）。原来它们共用一句「删除失败：目录非空或文件系统不支持」，
/// 用户照着「清空目录」去试，其实卡在只读卷上，试几次都不会成功。
pub fn delete_note(code: i64) -> &'static str {
    match code {
        OK => "已删除",
        ENOTEMPTY => "目录里还有内容，无法删除",
        ENOTDIR => "这是一个文件，不能按目录删除",
        EROFS => "只读文件系统，不能删除",
        EACCES | EINVAL => "这个位置受保护，不能删除",
        EBUSY => "正在使用中（或是一个挂载点），无法删除",
        ENOENT => "已经不在了，可能已被删掉",
        ENOTSUP => "该文件系统不支持删除",
        EIO => "设备读写失败，删除没有完成",
        /* -1 是内核没给出具体原因的那一类：两种可能都摆出来，不假装知道。 */
        _ => "删除失败：目录非空或文件系统不支持",
    }
}
