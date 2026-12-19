# 当前群全员禁言与成员数（2026-12-19）

- 原有 InfoSync 的 messageMask 位 4 是通知偏好，不能据此禁用输入框。
- 使用 `OidbSvcTrpcTcp.0x88d_0`（命令 0x88d，子命令 0）。请求体字段 2 中，字段 1 为目标群号，字段 2 中请求 1、6、45。响应 OIDB 字段 4 → 1 是分群结果，核对群号 1 和结果码 2，再读字段 3 中的群主 1、人数 6、全员禁言 45；46 是个人禁言，不作为全员开关。
- 群成员列表 0xfe7_3 的字段 107 沿用已有映射：普通成员 0，群主 1，管理员 2。群主或管理员可发言。
- 结构参考 LagrangeDev/Lagrange.Core 的 `Internal/Packets/Service/FetchGroupExtra.cs`、`Internal/Services/System/FetchGroupExtraService.cs` 及 Mrs4s/MiraiGo 的 `client/pb/oidb/oidb0x88d.proto`。未用真实账号抓包。当前按字段 45 非零为开启处理，需实网确认服务端标记及缺省值。
- 仅检查当前群，在切换群、重新连接和每 30 秒刷新。查询失败时保留已知状态，不把未知错误当作解除禁言。测试 `testGroupStatus` 使用合成响应，覆盖开关、权限、错误码和群号不匹配。

## 群主、管理员和专属头衔

- `OidbSvcTrpcTcp.0xfe7_3` 成员响应体中，1 为群号，2 为重复成员，15 为分页游标。成员 1.4 为账号；10 为昵称，11.2 为群名片，17 为专属头衔，107 为权限。名片优先于昵称。参考 Lagrange.Core `Internal/Packets/Service/FetchGroupMembers.cs`，使用合成回环响应验证，未实网抓包。
- 群资料给出群主账号时优先以此识别群主。头衔只是展示文字，不赋予管理权限。当前群分批刷新，成功取得全部页面后替换旧标识；失败保留旧数据，不跨群复用。
