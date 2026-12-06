# 测试记录索引
> Status: Current
> Type: Navigation
> Last verified: 2026-12-06
> 上一层索引：[开发文档](../development/README_CN.md) · **English:** [Testing Evidence](README.md)

本目录收录验证记录、验收清单和带日期的测试调查说明。如何选择测试集合、运行命令与构建边界，请看[测试指南](../development/TESTING_CN.md)。

## 验收与验证记录

| 页面 | 范围 | 状态 / 语言 |
|---|---|---|
| [桌面 GUI 验证记录](DESKTOP_GUI.md) | 桌面前端/Rust 自动检查、隔离原生命令与仍待完成的 Windows 实机验收 | 活动记录 · 英文 |
| [DNS 与分流策略 Linux 实机验证](DNS_ROUTING_POLICY_LINUX_LIVE_CN.md) | Linux 实机 CLI、DNS 与分流策略验收检查（2026-10-07） | 部分验收 · 中文 |
| [多路径实现与生产验收](MULTIPATH_ACCEPTANCE_CN.md) | 实验性多路径估计器、池级收益、隔离网络矩阵与生产故障门禁清单 | 验收清单 · 中文 |

## 历史调查记录

- [spinlock_test 超时调查（2026-10-30）](SPINLOCK_TIMEOUT_CN.md) — 2026-10-30 的历史调查记录，说明 `spinlock_test` 在高竞争下的超时原因与并发数调整。
