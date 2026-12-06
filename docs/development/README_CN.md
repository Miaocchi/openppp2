# 开发文档
> Status: Active
> Type: Index
> Last verified: 2026-12-06
>
> **用途：**在本仓库中开始可由源码追溯的原生开发。
> **适用对象：**贡献者和维护者。
> **上一层索引：**[文档](../README_CN.md) · **English：**[Development](README.md)

## 从这里开始

| 任务 | 页面 |
|---|---|
| 从入口点跟踪到运行时 | [源码阅读指南](SOURCE_READING_GUIDE_CN.md) |
| 运行合适的测试集合 | [测试](TESTING_CN.md) |
| 构建或评估可选协程后端 | [corocc 构建指南](COROCC_BACKEND_CN.md) · [验证记录](COROCC_VALIDATION_CN.md) |
| 审阅带日期的 Boost 审计 | [Boost 兼容性审计](BOOST_187_COMPATIBILITY.md) |
| 遵循仓库约定 | [代码风格](../governance/CODE_STYLE_CN.md) · [文档规范](../governance/DOCUMENTATION_STYLE_CN.md) |
| 构建、预览与发布双语文档站 | [文档站](DOCS_SITE_CN.md) |
| 浏览测试与验收报告 | [测试报告](../testing/README_CN.md) · [Desktop GUI 验收](../testing/DESKTOP_GUI.md) · [多路径验收](../testing/MULTIPATH_ACCEPTANCE_CN.md) |
| 查看策略实机验收证据 | [Linux 实机报告](../testing/DNS_ROUTING_POLICY_LINUX_LIVE_CN.md) |
| 查看策略设计与阶段记录 | [设计文档索引](../design/README_CN.md) |

## 原生 `ppp` 构建边界

根 CMake 项目构建原生 `ppp` 可执行程序和 `openppp2_lib` 静态库，需要支持 C++17 的工具链。

Linux 和 macOS 上，根 CMake 期望 `THIRD_PARTY_LIBRARY_DIR` 包含本项目使用的 Boost、OpenSSL 和 jemalloc 目录布局。若检出目录中已准备名为 `third-party` 的依赖目录，基本原生构建形态如下：

```bash
cmake -S . -B build/native \
  -DCMAKE_BUILD_TYPE=Release \
  -DTHIRD_PARTY_LIBRARY_DIR=third-party
cmake --build build/native
```

根配置会把非 Windows 原生输出写到 `bin/ppp`。它不会自动下载或构建该第三方依赖树；需要本地复现时，请先对照 Linux/macOS CI workflow。

Windows 上，根 CMake 需要活动的 vcpkg triplet，并从中查找 Boost、OpenSSL 和 jemalloc。已提交的辅助脚本有可由源码确认的本地 x64 路径：

```bat
build_windows.bat Release x64
```

其解析器接受 `Debug` 或 `Release` 以及 `x86`、`x64`、`arm64` 或 `all` 目标参数（默认 `Release all`），并支持可选的 `xtcp` 参数。`x64` 默认启用 XTCP（需先准备 `third-party\xtcp`），而 `x86` 与 `arm64` 仅包含 native/lwIP。辅助脚本将输出写入 `bin\Debug` 或 `bin\Release`。

Android 和 iOS 有各自的 CMake 项目，输出的是库而不是根原生 `ppp` 可执行程序。应把它们视为平台专用界面，而非根 target 的另一种调用方式。

## 构建和测试入口

- [测试](TESTING_CN.md)区分独立 C++ 测试和根 `ENABLE_TESTS` 构建。
- `scripts/run-cpp-tests.sh` 配置并运行 `tests/cpp` 下的聚焦 C++ 测试。
- `scripts/run-cpp-coverage.sh` 与 `scripts/coverage.sh` 的覆盖率范围和前提不同。
- `scripts/run-lifecycle-sanitizers.sh` 运行独立生命周期 sanitizer targets。

## CI 事实

已提交的 workflows 覆盖原生 Linux、Windows 和 macOS 构建，以及独立的 Android 和平台界面。主单元测试 workflow（`.github/workflows/test.yml`）运行独立 C++ 检查、ThreadSanitizer、生命周期 sanitizer、P2P v2 隔离 ASan/UBSan、Guardian/Go 检查、Desktop Client 前端与 Rust 检查（`desktop-rust` 在 Ubuntu 与 Windows 上执行 `npm ci`、`npm test`、`npm run build` 和 `cargo test --locked`）、Flutter 测试和 iOS 逻辑测试。

## 当前文档与带日期材料

本索引中的 English/Chinese 页面是当前配对文档。[`BOOST_187_COMPATIBILITY.md`](BOOST_187_COMPATIBILITY.md)有意仅保留中文，并标记为需要重新验证的带日期源码审计；它不是稳定的支持矩阵。[`LOCAL_CHANGE_SCOPE_CN.md`](LOCAL_CHANGE_SCOPE_CN.md)是 2026-10-07 的历史 v2.1.7 准备记录，不代表当前工作区状态。
