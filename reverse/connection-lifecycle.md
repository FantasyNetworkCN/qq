# 在线状态与掉线处理（2026-12-19）

验证范围：本地模拟 D2 帧与 X11 虚拟显示器，没有使用真实账号抓包。

- 公开实现 Lagrange.Core 的 `Internal/Services/System/KickService.cs` 使用 `trpc.qq_new_tech.status_svc.StatusService.KickNT`。在解密后的 SSO 命令分发前识别它，不依赖正文是否能解析。`StatSvc.ReqMSFOffline` 和 `MessageSvc.PushForceOffline` 是额外命令匹配，尚无本项目实网样本。强制下线不一定是异地登录。
- 参照同项目 `Internal/Services/System/SsoHeartBeatService.cs` 和 `Internal/Packets/System/NTSsoHeartBeat.cs`，PC 心跳为 `trpc.qq_new_tech.status_svc.StatusService.SsoHeartBeat`，请求字段 1 为 1，字段 2 为空消息，响应字段 3 是间隔。客户端将 10–300 解释为秒，其余按 60 秒调度；首次 30 秒。单位和服务端实际超时阈值待实网验证。
- 旧实现 `readExact` 遇到 EOF 后只返回 false，`isOpen()` 仍以 fd 非负判定，消息循环持续读取失败。现在读写失败或长度失步即关闭连接。普通 TCP 断开本身不是被顶号的证据。
- 回归入口：`tests/test_protocol.cpp` 的 `testConnectionLifecycle`，使用回环 TCP 和合成数据，不使用用户票据。
