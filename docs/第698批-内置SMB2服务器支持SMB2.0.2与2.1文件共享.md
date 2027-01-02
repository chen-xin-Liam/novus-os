# 第 698 批：内置 SMB2/SMB 2.1 服务器（SMB2 文件共享）

## 背景

第 697 批已经内置 FTP 服务器，但 FTP 是明文单控制连接协议，Windows、macOS 与多数 NAS/文件管理器默认使用 SMB2 共享。本批在 Novus OS 内核网络中内置一个轮询式 SMB2/SMB 2.1 服务器，让外部标准 SMB 客户端无需额外组件即可挂载内核 VFS 根文件系统。

## 实现内容

- **内核 SMB2 服务器** `drivers/net/net_smb.c`
  - 自带轮询式 TCP 服务核心（监听、三次握手、ACK、按序收包、8KB RX 缓冲、按 1000 字节分片发送、半关闭 FIN/ACK），随 `net_tick()` 在后台通过 `net_smb_tick()` 运行。
  - 传输为 4 字节 NetBIOS Session Service 头（`0x00` + 24 位大端长度）+ SMB2 消息。
  - 方言自选：从客户端 `NEGOTIATE` 方言列表中选取服务端支持的最高版本，支持 `SMB 2.0.2`（0x0202）与 `SMB 2.1`（0x0210）；仅提供 SMB3 方言的客户端返回 `STATUS_NOT_SUPPORTED`。
  - 会话：`SESSION_SETUP` 支持匿名/空安全缓冲（SessionFlags `IS_NULL`），以及 NTLMSSP Type1→Type2 challenge→Type3 握手；对裸 NTLMSSP 与 SPNEGO `NegTokenResp` 包装都能响应（Type2 带 8 字节 challenge 与 TargetInfo），Type3 凭据按 guest 接受（`SMB2_SESSION_FLAG_IS_GUEST`），不校验用户名/密码。
  - 共享与文件操作：`TREE_CONNECT`（磁盘共享、MaximalAccess 0x001F01FF）、`TREE_DISCONNECT`、`CREATE`（OPEN/CREATE/OPEN_IF/OVERWRITE 等处置、目录创建、文件创建/截断、路径穿越组件拒绝）、`CLOSE`、`FLUSH`、`READ`（≤4096）、`WRITE`（≤4096）、`QUERY_INFO`（FileBasicInformation=4、FileStandardInformation=5、FileInternalInformation=6、FileEaInformation=7、FileNetworkOpenInformation=34）、`QUERY_DIRECTORY`（FileDirectoryInformation=1、FileFullDirectoryInformation=2、FileBothDirectoryInformation=3、FileIdBothDirectoryInformation=0x25、FileNamesInformation=0x0C；大小写不敏感 `*`/`?` glob；按句柄游标分页续读，耗尽返回 `STATUS_NO_MORE_FILES`）、`ECHO`、`LOGOFF`。
  - 所有文件操作映射到内核 VFS 根文件系统，单一 disk share；导出 `net_smb_start/stop/active/port/connected/connections/requests/reads/writes/dialect/input/tick`。
- **网络接入**：`drivers/net/net.c` 在 TCP 输入分发调用 `net_smb_input()`，并在 `net_tick()` 中调用 `net_smb_tick()`；`drivers/net/net.h` 新增 `user_smb_status_t`（8 个 u32，共 32 字节）与上述接口声明；`Makefile` 加入 `drivers/net/net_smb.c`。
- **系统调用** `SYS_SMBD=87`：`op 0` 启动（可指定端口，默认 445）、`op 1` 停止、`op 2` 查询状态；`SVC_OP_MAX` 86→87，接入 `UID_CAP_NET` 与 `DENY_NET` 强制沙盒拦截，`scripts/check_svc_abi.py` 断言同步更新为 87。
- **shell 命令 `smbd`**：`smbd` / `smbd start [PORT]` 后台启动，`smbd stop` 停止，`smbd status` 查看活动端口、连接状态、累计连接数、请求数、读写次数与当前方言（十六进制）；已注册 `BUILTINS` 与帮助主题。
- **宿主机回归** `scripts/smb-srv-selftest.c/.sh`：内存 VFS 桩 + 回环 TCP 线束驱动真实 `net_smb.c`，覆盖：
  - 启动/停止/重启/默认端口、TCP 握手与连接计数；
  - `NEGOTIATE` 方言选择（含 SMB3-only 拒绝、2.0.2 回退）与超时/大小声明检查；
  - 匿名会话、NTLMSSP Type1/Type2/Type3、SPNEGO 包装 Type1/Type3、错误凭据与非法偏移拒绝；
  - `TREE_CONNECT`/`TREE_DISCONNECT`/`LOGOFF` 与鉴权前拦截；
  - 文件 OPEN/CREATE/OVERWRITE/CREATE 冲突/不存在/冒号路径/`..` 路径穿越；
  - `WRITE`/`READ`/`FLUSH`/`CLOSE`、偏移读取、EOF 与已关闭句柄错误、4KB 分块边界写入读取；
  - `QUERY_INFO` 5 类信息、缓冲区不足、非法类型与非法类；
  - `QUERY_DIRECTORY` 全量列举、100 字节小缓冲分页续读、`*.txt`/`*.TXT`/`*w.txt`/`hello*` 大小写不敏感 glob、5 种信息类、空目录/无匹配/已关闭句柄错误；
  - 空路径打开根目录、目录 READ/WRITE 拒绝、子目录内文件列举。
  共 **156 checks passed, 0 failed**；已登记 `scripts/ci_host.py`。

## 验证结果

- Windows MSYS2 `make all -j4`：exit=0；`drivers/net/net_smb.c` 编译无警告，产出 `out/NOVUS.EFI`（13,374,160 字节）；`strings out/NOVUS.EFI` 可见 `smbd` 命令及帮助文本。
- `python3 scripts/check_svc_abi.py`：17/17 PASS（含 `op_max == 87` 断言）。
- `python3 -m py_compile scripts/ci_host.py`：通过。
- `HOSTCC=gcc bash scripts/smb-srv-selftest.sh`：`smb-srv-selftest: 156 checks passed, 0 failed`。
- 本批无 UI 改动，未做 QEMU 截图；未在真实 QEMU 镜像中启动 `smbd` 并用 Windows/Samba 客户端端到端联调，也未进行真实文件共享性能与并发连接压测。

## 边界与后续

- 仅实现 SMB 2.0.2 / 2.1，不支持 SMB 3.0/3.0.2/3.1.1、协商上下文（negotiate contexts）、加密、签名（SecurityMode=0，不要求客户端签名）、命名管道、TLS/QUIC、多通道、持久句柄、机会锁（oplocks）、租约与 ChangeNotify。
- 会话认证目前为匿名或 NTLMSSP guest 接受，**不校验凭据、不做 NTLMv2 校验**；Windows 10/11 默认策略可能拒绝不安全 guest 登录，真实 Windows 互操作需要客户端组策略允许不安全的来宾登录，或服务端后续实现完整 NTLMv2 校验/本地账户认证。
- 单一 disk share 映射内核 VFS 根；`TREE_CONNECT` 接受任意非空共享路径，不区分共享名；仅支持单 TCP 连接、单线程轮询；无完整 TCP 重传/拥塞控制与 SMB 消息签名校验，适合局域网/本机共享与协议能力演示。
- `QUERY_DIRECTORY` 游标按句柄保存于内核，客户端断开重连后需重新打开目录；尚未实现 `SMB2_CANCEL`、`SET_INFO`、`IOCTL`、硬链接/命名流等命令。
- 仍需在真实 QEMU 镜像中启动 `smbd`，使用 Windows 资源管理器 / `smbclient` 进行端到端挂载、上传、下载与目录浏览验证，并评估大文件、多客户端与异常断连场景。

## 变更文件

- `drivers/net/net_smb.c`（新增）、`drivers/net/net.h`、`drivers/net/net.c`、`Makefile`
- `kernel/svc.h`、`kernel/svc.c`、`kernel/trap.c`、`scripts/check_svc_abi.py`
- `apps/src/sys.rs`、`apps/src/shell/applets.rs`、`apps/src/shell/cmds.rs`、`apps/src/shell/help.rs`
- `scripts/smb-srv-selftest.c`（新增）、`scripts/smb-srv-selftest.sh`（新增）、`scripts/ci_host.py`
- `docs/第698批-内置SMB2服务器支持SMB2.0.2与2.1文件共享.md`、`docs/系统能力完成度总表.md`、`ROADMAP.md`
