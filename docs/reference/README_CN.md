# 配置

OPENPPP2 使用 JSON 配置。第一次连接，从[快速开始](../getting-started/README_CN.md)跑通服务端和客户端。要调整已有配置，可按用途或 JSON 字段名查找对应专题。

<a id="配置字段索引"></a>

## 配置服务端与客户端

| JSON 字段 | 专题 | 可以查到什么 |
|---|---|---|
| `concurrent`、`cdn` | [文件格式与通用设置](CONFIGURATION_CN.md#3-顶层字段) | 工作线程数、服务端额外 TCP 监听端口 |
| `client`、`client.server`、`client.multipath` | [客户端](configuration/client_CN.md) | 服务器 URL、客户端身份、本地 HTTP/SOCKS5 监听、重连、端口映射、多入口多承载 |
| `server`、`server.multipath` | [服务端](configuration/server_CN.md) | 虚拟 IPv4/IPv6 地址分配、客户端互通、会话恢复、多路径会话上限、管理后端 |
| `tcp`、`udp`、`websocket`、`ip` | [连接与传输](configuration/transport_CN.md) | 监听地址与端口、TCP/UDP 超时、WS/WSS 路径和 TLS 证书 |
| `key`、`transport-auth` | [加密与认证](configuration/security_CN.md) | 两端必须一致的设置、加密密钥、可选的传输层连接认证 |

## 选择流量路径

| JSON 字段 | 专题 | 可以查到什么 |
|---|---|---|
| `p2p` | [P2P 对端直连](configuration/p2p_CN.md) | 虚拟子网内客户端直连、STUN 地址发现、心跳与中继回退 |
| `client.policy`、`client.routing`、`dns`、`routing`、`geo-rules` | [分流与 DNS](configuration/routing_CN.md) | 新版策略、旧版分流和 DNS 上游；新旧策略二选一 |

## 调优与诊断

| JSON 字段 | 专题 | 可以查到什么 |
|---|---|---|
| `mux` | [多路复用](configuration/mux_CN.md) | 调度、缓冲、重传和前向纠错 |
| `vmem`、`virr`、`vbgp`、`telemetry` | [缓冲区、规则更新与遥测](configuration/advanced_CN.md) | 文件缓冲池、规则更新、遥测 |

## 启动前查阅

- [配置加载与默认值](CONFIGURATION_CN.md#1-加载过程)：程序读取哪个文件、省略字段时怎么处理。
- [命令行参数](CLI_REFERENCE_CN.md)：启动方式、平台限制、哪些参数会覆盖 JSON。
- [错误码](ERROR_CODES_CN.md)：查启动或连接时报告的错误。

## 技术与协议参考

面向维护者与集成方的源码级参考文档（仅在仓库内索引，不进入在线手册导航）：

- [项目接口全景图](PROJECT_INTERFACE_MAP_CN.md)：全仓库可调用边界、稳定性标记与已知缺口清单。
- [UI Runtime 契约](UI_RUNTIME_CONTRACT_CN.md)：跨 TUI、桌面端、Android 和 iOS 共享的 Runtime Snapshot JSON v1 契约。
- [链路层协议](LINKLAYER_PROTOCOL_CN.md)：内部隧道链路层操作码与载荷布局。
- [包格式](PACKET_FORMATS_CN.md)：内部保护帧结构、掩码与加密布局。
- [传输握手与会话 ID](TRANSMISSION_PACK_SESSIONID_CN.md)：载体握手、会话 ID 与控制帧模型。
- [VMUX 验证与发布门槛](VMUX_VALIDATION_CN.md)：VMUX 运行时契约与发布验收证据边界。
- [诊断错误系统](DIAGNOSTICS_ERROR_SYSTEM_CN.md)：诊断错误码体系设计与语义。
- [错误处理 API](ERROR_HANDLING_API_CN.md)：内部 C++ 错误回调与 last-error 传播接口。

[English](README.md)
