## QQ Linux 客户端

使用 C++ 实现界面、网络和登录协议的 QQ Linux 客户端实验项目。当前包含：

- WTLogin `trans_emp` 二维码申请与扫码状态轮询
- secp192k1 ECDH、QQ TEA、MD5/SHA-256
- 原生 X11 登录界面与 libqrencode 二维码渲染
- 登录成功后切换到 Telegram 风格主界面并展示账号、设备与会话状态
- 登录后执行在线注册，拉取真实好友会话并通过 QQ 官方头像 CDN 加载头像
- 在主进程内调用 QQ 3.2.36-55123 原生库计算每个请求的安全签名
- 登录票据持久化到 `~/.cache/qq-login-api/session.bin`（权限 `0600`）

应用运行时使用一个 C++ 进程。签名依赖通过 `dlopen` 加载，并随构建产物保存在
`qq-signing/`。该目录中的 `wrapper.node` 是 ELF 原生共享库，项目直接调用其 C++ 签名入口。
界面、报文构造、TCP 收发和登录状态机由项目自身实现。
加载签名库前启用 Linux seccomp，禁止创建子进程，允许进程内线程。

### 构建

```bash
python3 scripts/import_qq_signing.py /path/to/linuxqq_3.2.36-55123_amd64.deb
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
./build/qq
```

导入脚本通过 `dpkg-deb` 读取本地 QQ **3.2.36-55123 amd64** 安装包，不安装或启动官方客户端。
它校验并提取所需文件到 `vendor/qq-signing/`；二进制不纳入 Git。CLion 刷新 CMake 后会自动
使用该目录，无需配置 `QQ_SIGNING_APP_DIR`。如果已有匹配版本的解包目录，也可用
`-DQQ_SIGNING_APP_DIR=/path/to/QQ/resources/app` 显式指定。

不导入也能构建和运行离线协议测试，但无法扫码登录，CTest 不会注册原生签名测试。
构建时校验所有签名依赖的 SHA-256，运行时再校验原生模块本身。
分发或移动程序时，将 `qq-signing/`、`qq-faces/` 与可执行文件放在同一目录。
仓库的 `assets/qq-faces/` 收录 QQ 静态黄豆表情，构建时复制为 `qq-faces/`；运行时不需要安装官方 QQ 或联网加载这些图标。缺少对应图标的表情仍显示 `[表情]`。

构建依赖包括 OpenSSL、X11/Xft、Pango（`pangoxft`）、libpng、libqrencode 和 json-c。
签名运行时还使用 libgnutls、GLib/GObject/GIO、libuv、NSS 和 NSPR。
签名状态缓存在进程内，容量上限为 1MiB。`qq-signing/` 属于程序运行依赖。

### 消息输入框

- 点击定位光标，拖动选字，双击选词，三击选段落；`Shift` 加方向键或点击可扩展选区。
- `Ctrl+A / C / X / V` 全选、复制、剪切、粘贴；`Ctrl+Z` 撤销，`Ctrl+Shift+Z` 或 `Ctrl+Y` 重做。也可用右键菜单操作。
- `Ctrl+←/→` 按词移动，`Home/End` 跳到当前段落首尾，`Ctrl+Home/End` 跳到草稿首尾。
- `Enter` 发送，`Shift+Enter` 换行。长文本自动折行，可用滚轮查看；切换会话时保留当前运行期间的草稿。

### 历史消息

打开会话时先显示最近一页的文字与附件占位。向上滚动到接近顶部时会继续加载更早的群聊或私聊记录，并保持当前阅读位置；历史缓存仅在本次运行中保留。
头像和可见附件的缩略图在同一进程的独立后台线程按需加载，不阻塞 QQ 消息收发，也不会写入磁盘。可见群成员的头像优先加载，临时失败后会重试。
聊天里的普通图片加载时显示方形占位卡片，加载后显示缩略图。双击缩略图会在同一进程中打开独立的图片窗口，聊天窗口仍可操作。按 `Esc` 或点击关闭按钮即可关掉预览；图片缓存不写入磁盘。
如需排查慢在哪，使用 `QQ_HISTORY_DEBUG=1 ./build/qq` 启动；历史日志会分别显示请求排队、拉取和解析、向界面分发的毫秒数。

### 文件消息

图片和视频文件继续使用现有缩略图、GIF 与内嵌播放流程。其他文件显示为文件卡片，不会自动下载；卡片展示文件名和大小，点击后在进程内下载，并显示进度、速度与完成或失败状态。
默认保存到系统下载目录下的 `QQ` 文件夹，例如 `~/下载/QQ`。同名文件会自动添加序号，不覆盖已有文件。

### 转发聊天记录

聊天中的转发记录通过 `SsoRecvLongMsg` 在进程内按需拉取。点击 `[聊天记录]` 卡片会在同一进程中打开独立记录窗口，展示原发送者头像、时间和逐条消息；图片、视频和文件继续使用现有媒体与下载链路，支持滚轮浏览，按 `Esc` 或点击右上角关闭。
