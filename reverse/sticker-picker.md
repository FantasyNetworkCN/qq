# QQ 表情资源与消息（2026-12-19）

- 本机 Linux QQ 账号目录中，`nt_data/Emoji/personal_emoji/Ori` 保存个人表情原图。文件名扩展名不可靠，部分 `.jpg` 文件实际为 GIF，选择、缩略和发送均按内容识别。只读访问，不复制原图。
- `nt_data/Emoji/marketface/<数字包号>` 中可读取的 `_aio.png`、`_thu.png` 按相同文件名前缀去重；部分 `.jtmp` 具有 `name` 字段。仅将可读资源作为本机包显示，不能由此判断账号云端收藏状态。未读取聊天接收目录、未解析无扩展名的私有资源。
- 目录匹配只尝试当前账号 UID 的 MD5 候选名 `nt_qq_<hash>`，命名规则未在真实账号登录流程中验证。不匹配时由用户显式关联，不能将仅有一个目录视作自动授权。
- 系统表情标签使用 `default-emojis/default_config.json` 中 `normalPanelResult.SysEmojiGroupList[].SysEmojiList[]` 的 `emojiId/describe`。项目内静态 PNG 以 ID 命名。
- 文本消息按 UTF-8 字节偏移拆分。对照已有收包路径，普通表情使用富文本元素 2，扩展表情使用 53 / 服务 33。合成测试覆盖数据位置和无效偏移，实网接收端表现尚未验证。
