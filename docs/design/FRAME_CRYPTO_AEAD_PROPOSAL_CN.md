# 帧加密 AEAD 化提案（固定 Key/IV 与无 MAC 问题）
> Status: Proposal
> Type: Design
> Last verified: 2026-11-01

> **用途：**记录代码评审提出的"会话内所有帧共用同一 Key/IV、且无完整性校验"问题，比较修复方案并给出推荐。本文为提案，不代表已实现。

## 1. 问题与代码核实

已在当前代码中核实（仅阅读，未编译/运行）：

- `ppp/cryptography/EVP.cpp` `EVP::resetCipher`（约 L338-345）：注释明确 "Every packet restarts from the same key/IV"，每包只重置为固定 `_iv`（`EVP_CipherInit_ex(ctx, NULL, NULL, NULL, _iv, enc)`）。
- IV 派生（约 L447-466）：`EVP_BytesToKey(cipher, MD5, 无盐, password)` 同时产出 key/iv，随后 IV 又被 `MD5("Ppp@"+method+"."+key+"."+password)` 覆盖并经 `rc4_crypt` 混淆。全部由密码确定，与会话、包序号均无关。
- `ppp/transmissions/ITransmission.cpp`：约 L655 用 `EVP_protocol->Encrypt` 加密 2 字节长度头；约 L1107 `Transmission_Transport_Decrypt` 对 payload 做第二层 transport 解密。每帧各自从同一 key/IV 起算。
- 握手 `ivv`（约 L1732-1741、L1808-1817）：仅把 `"+"/"-" + ivv` 拼接到 `protocol_key`/`transport_key` 后重建 `Ciphertext`，作用是"每会话换 key"，并未提供每帧 nonce。
- 数据路径无 MAC/tag：`EVP.cpp` 仅见 AES-NI 路径的 `aes_gcm` 探测（约 L78-96），帧格式中没有认证标签。

结论：评审描述成立。会话内 key 固定、IV 固定、无认证。

## 2. 威胁影响

- 密钥流复用：CFB/CTR 类模式下，同一 key/IV 的各帧共享密钥流，`C1 xor C2 = P1 xor P2`。已知/可猜明文（IP/TCP 头、TLS 记录头、协议固定字段）可直接恢复其他帧内容，被动窃听即可利用。
- 无完整性：攻击者可对密文逐位翻转，对应明文位同样翻转（可篡改长度头、目的地址、载荷）；解密端无法发现。
- 无重放保护：旧帧可原样重放，亦无乱序/丢帧检测。
- 部分缓解：长度头加密 + 会话级 key 变化（`ivv`）限制了跨会话关联，但不影响会话内上述攻击。

## 3. 方案

### 方案 A：每帧计数器 nonce + AEAD（AES-256-GCM / ChaCha20-Poly1305）

- 每方向独立 64 位单调计数器，nonce = 4 字节方向/会话前缀 + 8 字节计数器（不在线上传输，两端同步递增；或显式携带以容忍乱序，如 UDP 通道）。
- key 由握手材料经 HKDF 派生（含 `ivv`、双方随机数），按方向分离 key；弃用 MD5/`EVP_BytesToKey` 作为数据面密钥来源。
- 每帧输出 `ciphertext || tag(16B)`；长度头纳入 AAD 或同样 AEAD 保护；tag 失败即丢弃并计数/断连。
- 计数器耗尽（2^32 帧级别保守阈值）前强制 rekey（沿用 `ivv` 机制重新握手）。
- 协议版本协商：握手中新增能力位/版本号，双方都支持才启用 AEAD；否则按配置决定回退或拒绝。
- 代价：每帧 +16B 开销；需调整帧长/MTU 计算与 `EVP.cpp` 的 `resetCipher` 快速路径（AEAD 需每帧设置 nonce，key schedule 仍可复用）；AES-NI 路径需扩展 GCM tag 处理。
- 优点：从根本上解决三类问题；与现有传输层改动集中。

### 方案 B：将已认证的 transport_auth / Noise PSK 通道设为默认

- 现有 `ppp/app/protocol/TransportAuthNegotiation.*`（method `noise-psk-v1`）与 `ppp/cryptography/noise/NoisePsk.*` 已提供认证握手和会话密钥。
- 做法：默认启用并要求协商成功，用其会话密钥驱动数据帧加密。
- 局限：若数据帧仍沿用固定 IV 的 CFB/CTR，则帧内问题未解决，仅得到握手认证与更好的会话密钥；要真正修复仍需 A 的帧格式。因此 B 是 A 的前置/配套，而非替代。

### 方案 C：过渡缓解

- 文档与默认配置：推荐/默认选用 AEAD 类方法（若已支持）；在日志与 TUI 中对"无认证方法"给出告警。
- 在 payload 内嵌入序号与 HMAC-SHA256 截断 tag（encrypt-then-MAC），不改密码套件，成本低于 A 但仍属自定义构造，需谨慎评审。
- 缩短会话 `ivv` 轮换周期、限制单会话流量，降低密钥流复用的可利用量。
- 在外层默认叠加 TLS/WebSocket-over-TLS 传输（若部署形态允许）。
- 这些措施只降低风险，不消除固定密钥流本身。

## 4. 兼容性与上线

- 线上格式变更，属于不兼容改动：必须带协议版本/能力位，默认按"双方协商"；老客户端连新服务端时由服务端配置 `allow_legacy` 决定放行或拒绝。
- 分三阶段：(1) 发布支持 AEAD 的版本，默认仍兼容旧格式并告警；(2) 默认优先 AEAD，旧格式需显式开启；(3) 移除旧格式。
- 防降级：协商结果应绑定进握手认证（transport_auth/Noise 的 transcript），避免中间人剥离能力位。
- 需同步更新 `docs/` 中的协议与安全文档（中英配对）、配置项说明；Android/iOS/桌面客户端需同版本发布。
- 性能：AEAD 在支持 AES-NI/ARMv8 CE 的平台上通常不劣于现 CFB；需复核 `datapath_perf` 基线（见 docs/perf 相关记录）。

## 5. 测试计划

- 单元（`scripts/run-cpp-tests.sh`）：AEAD 已知答案向量（NIST GCM / RFC 8439）；nonce 不重复；篡改任意字节/tag/长度头必须解密失败；重放与乱序被拒；计数器边界触发 rekey。
- 性质测试：同明文连续两帧密文不同；`C1 xor C2` 不再等于 `P1 xor P2`。
- 协商：新↔新、新↔旧（允许/拒绝两种配置）、降级攻击（剥离能力位）应失败。
- 故障注入：丢帧、截断、半包下连接行为（沿用 XTCP fault suite 思路）。
- 性能：与现基线对比吞吐/CPU/帧开销；TSan 跑并发路径。
- 网络 E2E 需显式授权后在实验机执行，不在本机运行。

## 6. 推荐

采用 **A 为主、B 为前置、C 作为过渡**：先把 transport_auth/Noise 握手派生的会话密钥接入（B），在此之上实现按方向 HKDF 派生 key + 计数器 nonce 的 AEAD 帧格式（A，首选 ChaCha20-Poly1305 兼顾无 AES-NI 设备，AES-256-GCM 用于有硬件加速的平台），以协议版本协商分阶段上线；A 落地前先做 C 中的告警与默认值调整。仅做 B 或 C 不足以消除密钥流复用与无完整性问题。
