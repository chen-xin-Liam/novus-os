# 第 699 批：自研 SSH-2 服务端传输与标准 OpenSSH 互通

日期：2027-01-01
分支：`feat/ssh`（基于上游 `main` `82ce935ab2709c5e97bdc1ccd1e72f6ff93ea43a`）

## 目标

用户要求 Novus-OS 内置自研 SSH，能够支持标准 OpenSSH 客户端连接使用。本轮先落地可被内核链接、且已用真实 OpenSSH 客户端做端到端验证的 SSH-2 服务端传输引擎，并如实记录尚未接入系统网络守护进程的边界。

## 实现

### 1. 自研 SSH-2 服务端协议引擎

新增 `security/ssh/ssh_server.h`、`security/ssh/ssh_server.c`（freestanding C，无 libc/堆/全局状态）：

- 版本交换：`SSH-2.0-NovusSSH_0.1` / `SSH-2.0-...`，按 RFC 4253 解析客户端标识并保存用于交换哈希。
- 二进制数据包协议：4 字节长度、1 字节填充长度、负载、随机填充；明文阶段按 8 字节块对齐，加密阶段按 AES 16 字节块对齐。
- 密钥交换：`curve25519-sha256`（同时提供 `curve25519-sha256@libssh.org` 别名），复用内核现有 `security/tls/x25519.c`；生成服务端临时密钥、计算共享秘密并按 RFC 4253 编码为 mpint，计算交换哈希 `H`，首轮 KEX 后以 `H` 作为 `session_id`。
- 主机密钥：`ssh-ed25519`，复用 Rust `novuslib-rs` 的 Ed25519 实现；签名覆盖交换哈希 `H`。
- 加密与完整性：`aes128-ctr`（复用 `security/tls/aes.c` 的前向 AES 块，RFC 4344 大端计数器模式）+ `hmac-sha2-256`（密钥派生 A~F 按 RFC 4253 §7.2，使用 `K || H || letter || session_id`）。数据包序列号从首包起持续递增、密钥切换时**不重置**（这是与 OpenSSH 互通时实测定位并修复的关键点）。
- 用户认证：`publickey`（`ssh-ed25519` 查询 `PK_OK` + 对 `string(session_id) || USERAUTH_REQUEST` 验签，使用 Rust FFI 的 Ed25519 verify）和 `password`（固定长度比较，空密码串禁用）；用户名可配置为空（接受任意用户名）或精确匹配。
- 连接协议：`session` 通道打开/确认；`pty-req`、`env`、`window-change` 成功应答；`exec` 执行回调并回传 stdout、`exit-status`、`EOF`、`CLOSE`；`shell` 支持行缓冲交互、pty 回显、退格、Ctrl-C、Ctrl-D、`exit`/`logout`。
- 缓冲与状态全部内嵌在 `ssh_server_t` 中，通过 `ssh_server_feed` 喂入裸 TCP 字节、`ssh_server_drain` 取走待发送字节；不依赖具体网络驱动，便于内核/宿主测试共用。

### 2. Rust Ed25519 签名 FFI

- `lib/novuslib-rs/src/ffi_crypto.rs` 新增 `novus_rs_ed25519_public_key` 与 `novus_rs_ed25519_sign`，复用已有 `crypto::ed25519` 实现。
- `lib/novuslib_rs.h` 同步声明，供内核 C 代码调用。

### 3. 内核构建接入

- `Makefile` 的 `SRC` 增加 `security/ssh/ssh_server.c`，`INC` 增加 `-Isecurity/ssh`。
- 内核链接时已编译出 `build/security_ssh_ssh_server.o` 并链接进 `out/NOVUS.EFI`；引擎不引入内核外部依赖。

### 4. 宿主 OpenSSH 端到端测试

新增 `scripts/ssh-selftest.c` 与 `scripts/ssh-selftest.sh`：

- `ssh-selftest.c` 是宿主测试夹具（不是系统自带守护进程）：在 `127.0.0.1` 监听随机端口，加载 OpenSSH `.pub` 中的客户端 Ed25519 公钥，使用内置命令回调（`echo`/`uname`/`whoami`/`id`/`pwd`/`help`）驱动同一个 `ssh_server.c`。
- `ssh-selftest.sh` 用系统真实 OpenSSH 客户端连接并断言：
  - `ssh ... "echo novus-ssh-ok"` 退出码 0，stdout 精确为 `novus-ssh-ok`；
  - `printf 'uname\necho shell-ok\nexit\n' | ssh -T ...` 交互 shell 返回 `Novus OS 1.0 x86_64` 与 `shell-ok`，退出码 0。

## 验证

- `bash scripts/ssh-selftest.sh`（MSYS2 + 系统 `OpenSSH_for_Windows_9.5p2`）：
  - `PASS exec: novus-ssh-ok`
  - `PASS shell: novus> Novus OS 1.0 x86_64 novus> shell-ok novus>`
  - `SSH selftest: all checks passed`
- 宿主 Rust 密码学库重建：`CARGO_TARGET_DIR=build/rust-host cargo build --release --target x86_64-pc-windows-gnu` 成功。
- `make all -j4`（MSYS2/MinGW）：`build=0`，`build/security_ssh_ssh_server.o` 编译并链接进 `out/NOVUS.EFI`。
- 互通过程中实际定位并修复的三处协议问题：KEXINIT 缓冲由 1024 扩到 4096（OpenSSH 9.5 算法列表超长）；数据包序列号跨 NEWKEYS 不重置；`publickey` 方法名字符串长度 9（不是 8）。

## 边界（如实说明）

1. **尚无可被外部 OpenSSH 直接连入的 OS 内 sshd 端口**：当前内核网络栈只提供单连接客户端模式的 TCP 接口（`net_tcp_open` 等，供 HTTP/HTTPS/HTTP3 客户端使用），没有用户态 socket/listen/accept 系统调用，也没有内核 TCP 监听模式；因此本轮把 SSH-2 服务端**协议引擎**编入内核并用宿主夹具验证，但尚未接入“监听 22 端口 + 调用 nsh 执行命令”的守护进程。标准 OpenSSH 互通证据来自同一个 `ssh_server.c` 引擎的宿主端到端测试，不是 QEMU 内 `ssh 127.0.0.1`。
2. 认证方式：`publickey` 已用 OpenSSH 实测；`password` 已实现但本轮未用 OpenSSH 交互终端单独实测。
3. 协议范围：仅实现 `aes128-ctr` + `hmac-sha2-256` + `curve25519-sha256` + `ssh-ed25519`；未实现 `chacha20-poly1305@openssh.com`、ETM MAC、`scp`/`sftp`、端口转发、agent 转发、多通道复用、会话重协商（rekey）与压缩。
4. 引擎同时只维护一个连接、一个 session 通道；命令输出上限 `SSH_MAX_OUT_CHUNK=3000` 字节（宿主回调再截断），输入行 `SSH_MAX_CMD=512` 字节。
5. 本轮无 UI 改动，未做 QEMU 截图；宿主测试依赖 Windows 本机 OpenSSH 与预先构建的 host Rust 静态库。

## 复现命令

```bash
# 宿主 Rust 库（Windows GNU 目标）
(cd lib/novuslib-rs && CARGO_TARGET_DIR=$PWD/../../build/rust-host \
  cargo build --release --target x86_64-pc-windows-gnu)

# SSH 端到端互通测试
bash scripts/ssh-selftest.sh

# 内核全量构建
make all -j4
```
