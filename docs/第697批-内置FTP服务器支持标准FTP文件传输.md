# 第 697 批：内置 FTP 服务器（标准 FTP 被动模式文件传输）

## 背景

Novus OS 已有 TCP/UDP 客户端能力，但系统本身不能作为 FTP 服务器被外部标准 FTP 客户端访问。本批内置一个运行在内核网络轮询中的轻量 FTP 服务器，让 `ftp`/`lftp`/`curl`/FileZilla 等标准客户端在局域网内登录并上传、下载、管理文件。

## 实现内容

- **内核 FTP 服务器** `drivers/net/net_ftp.c`
  - 内置轮询式 TCP 服务器核心（控制连接 + 一个被动数据连接），随 `net_tick()` 在后台运行，支持三次握手、ACK、按序接收、FIN 关闭。
  - FTP 命令：`USER`/`PASS`（匿名登录：`anonymous` 或 `ftp`，任意密码）、`SYST`、`FEAT`、`NOOP`、`HELP`、`OPTS UTF8 ON`、`QUIT`、`PWD`、`CWD`/`CDUP`、`TYPE`/`MODE`/`STRU`/`ALLO`、`PASV`/`EPSV`、`LIST`/`NLST`、`RETR`/`STOR`、`SIZE`、`MDTM`、`DELE`、`MKD`/`RMD`、`RNFR`/`RNTO`、`ABOR`。
  - 文件操作直接通过内核 VFS 根文件系统完成：目录枚举、读文件、创建/截断/写入文件、建目录、删文件/空目录、重命名，STOR 完成后同步卷。
  - 每次传输给出标准 150/226 应答；错误给出 425/451/550/502/530 等标准状态码。
- **系统调用** `SYS_FTPD=86`：`op 0` 启动（可指定端口，默认 21）、`op 1` 停止、`op 2` 查询状态；接入 `SVC_OP_MAX=86`、`UID_CAP_NET` 权限与 `DENY_NET` 强制沙盒拦截，ABI 检查脚本同步更新。
- **shell 命令 `ftpd`**：`ftpd` / `ftpd start [PORT]` 后台启动，`ftpd stop` 停止，`ftpd status` 查看活动端口、数据连接、命令数、已发送/接收文件数；已注册 `BUILTINS` 与帮助主题。
- **宿主机回归** `scripts/ftp-srv-selftest.c/.sh`：使用内存 VFS 和回环 TCP 线束驱动真实 `net_ftp.c`，覆盖启动/220 横幅、匿名登录、PASV、RETR（数据内容与 FIN）、STOR（落盘内容）、LIST、目录切换/创建/删除、SIZE、RNFR/RNTO、DELE、FEAT、PORT 拒绝与 QUIT，共 35 项检查，全部通过；已登记 `scripts/ci_host.py`。

## 验证结果

- Windows MSYS2 `make all -j4`：exit=0，`drivers/net/net_ftp.c` 编译无警告，产出 `out/NOVUS.EFI`。
- `python3 scripts/check_svc_abi.py`：17/17 PASS。
- `HOSTCC=gcc bash scripts/ftp-srv-selftest.sh`：`ftp-srv-selftest: 35 checks passed, 0 failed`。
- 本批无 UI 改动，未做 QEMU 截图；未在真实 QEMU 镜像中启动 `ftpd` 并用外部 FTP 客户端做端到端联调，也未在公网环境验证。

## 边界与后续

- 仅支持被动模式（PASV/EPSV）；主动模式 `PORT`/`EPRT` 明确返回 502，TLS（`AUTH TLS`/FTPS）返回 502；明文传输。
- 仅匿名登录，同一时间一个控制连接与一个被动数据连接；每次传输为顺序发送、未实现完整 TCP 重传/拥塞控制，适合局域网/本机使用。
- 服务对象为内核 VFS 根文件系统（不含跨挂载点路径）；MDTM 返回固定时间戳，LIST 时间列固定，不反映真实 mtime。
- 仍需在真实 QEMU 镜像中完成 `ftpd` 启动 + 外部 `ftp`/`curl` 端到端上传下载验证，并评估大文件、并发连接和错误注入场景。

## 变更文件

- `drivers/net/net_ftp.c`（新增）、`drivers/net/net.h`、`drivers/net/net.c`、`Makefile`
- `kernel/svc.h`、`kernel/svc.c`、`kernel/trap.c`、`scripts/check_svc_abi.py`
- `apps/src/sys.rs`、`apps/src/shell/applets.rs`、`apps/src/shell/cmds.rs`、`apps/src/shell/help.rs`
- `scripts/ftp-srv-selftest.c`（新增）、`scripts/ftp-srv-selftest.sh`（新增）、`scripts/ci_host.py`
- `docs/第697批-内置FTP服务器支持标准FTP文件传输.md`、`docs/系统能力完成度总表.md`、`ROADMAP.md`
