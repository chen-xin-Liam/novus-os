## 变更摘要

<!-- 说明目标、范围与不改动的部分 -->

## 验证

- [ ] `make check`（含 repo-hygiene / include-graph / c-style）
- [ ] `PRECHECK_BASE=origin/main make precheck`（0 finding）
- [ ] `make -j4 all` / `make iso`
- [ ] 相关 `scripts/*-selftest.sh` 与 QEMU 冒烟（如涉及内核或驱动）
- [ ] 如涉及验收清单：逐项附证据编号，未取得证据的条目保持 `[ ]` 或 `[~]`

## 证据与风险

<!-- 日志路径、截图名、测试输出哈希；已知限制与真机验证情况 -->
