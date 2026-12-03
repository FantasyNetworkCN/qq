# 跨平台化（Windows / macOS / Linux）工作量评估

日期：2026-12-03　基准：当前 `main`（单进程、无子进程、内置 VM 签名）

## 结论先行

- 三平台全量（Linux deb + Windows 安装包 + macOS pkg），按“每平台重新逆向官方签名”：
  **约 78–119 人日，中位 ~95 人日**（单人约 4.5 个月）。
- 先 Linux + Windows、macOS 后置：**约 60–75 人日**。
- 若把签名改成一次性原生算法移植（不再逐平台嵌镜像）：额外 **+25–40 人日**，且风险显著上升。
- **签名是唯一硬阻塞**：Windows/macOS 没有可用签名就无法登录，其他工作都可以并行。

## 现状审计

| 模块 | 行数 | 可移植性 |
|---|---|---|
| `src/protocol/*`（登录/消息/文件/头像） | ~7.9k | 高：纯 socket + OpenSSL + 自研 TEA/ECDH，仅少量 POSIX |
| `src/login/qqloginapi.cpp` | 1.8k | 中：eventfd、`/proc`、文件路径 |
| `src/security/*`（VM 签名） | 0.3k + ~3.5 MB 镜像 | **低**：Linux x86-64 ELF 镜像 + `mmap`/`dlsym`/TLS 补丁 |
| `src/main.cpp`（X11 自绘 UI） | 6.6k | **低**：273 处 X11 调用、92 处 Pango/Xft |
| `src/ui/x11composer.cpp` | 0.8k | 低：Pango/Xft 文本排版 |
| `src/ui/image_picker.cpp` | 0.5k | 低：X11 + xdg-desktop-portal(DBus) |
| `src/ui/video_player.cpp` | 0.2k | 中：libmpv + X11 `wid` |
| `src/ui/desktop_notify.cpp` | 0.1k | 低：DBus Notifications |
| `src/ui/voice_audio.cpp` | 0.4k | 中：libmpv/ffmpeg 解码 |
| 其余（gif/图片/下载/编码） | ~1.4k | 高 |

外部依赖：OpenSSL、zlib、libpng、JPEG、ICU、Pango/Xft、DBus、json-c、libmpv、FFmpeg、libqrencode、giflib、X11。
其中 Pango/Xft、DBus、X11 只在 Linux 存在，Windows/macOS 需要替换。

## 工作分解（人日）

### A. 核心与构建解耦（6–8）
- A1 拆出 `libqqcore`：protocol / login / security / 文件与图片管线，UI 只依赖接口（2）
- A2 平台抽象层：路径、线程、通知、文件对话框、剪贴板、播放器宿主窗口、单实例（1.5）
- A3 CMake Presets + 依赖管理：Windows 用 vcpkg、macOS 用 Homebrew、Linux 用 pkg-config（3）
- A4 清理 Linux 专有调用（eventfd、`/proc`、DBus、X11）到后端实现（1.5）

### B. 签名（阻塞项，20–35）
- B1 Windows x64 逆向：定位导出、VM 入口、配置/签名函数、页面集合、重定位（6–9）
- B2 Windows loader：PE 段映射、重定位、TLS、构造函数、线程抑制、黄金向量（4–6）
- B3 macOS arm64 逆向：dylib 定位、VM 入口、签名函数（8–12）
- B4 macOS loader：Mach-O 段、arm64 重定位、TLS、W^X/JIT entitlement、线程（6–8）
- B5 备选：原生移植签名算法（+25–40，风险高，不建议作为首版路径）

### C. UI 跨平台（22–32，按 Qt6 估算）
- C1 选型落地：Qt6 Widgets + 自绘消息视图（3）
- C2 主窗口、会话列表、置顶/未读/免打扰排序（4）
- C3 消息流：气泡、富文本、表情、图片/GIF/视频/文件卡片、引用、@、撤回、系统消息（8–10）
- C4 输入框：富文本、IME、@补全、粘贴图片、拖放、多选发送（4–5）
- C5 图片查看器（缩放/拖动/多图）、视频内嵌播放（3–4）
- C6 MD3 主题、DPI、字体、圆角头像、滚动性能（3）
- C7 平台交互：剪贴板、拖放、快捷键、托盘、单实例（2）

> 备选：保留现有自绘渲染，抽出跨平台 canvas（Skia/Cairo）+ Win32/Cocoa 后端。
> 估算 26–36 人日，视觉一致性更好，但 IME/DPI/无障碍要自己填坑。

### D. 平台能力（8–12）
- D1 Windows Toast 通知 + 点击跳转（2）
- D2 macOS UNUserNotification + 权限申请（2）
- D3 原生文件选择/保存对话框（1）
- D4 libmpv 嵌入：Windows `wid`（2）、macOS NSView（2）
- D5 音频/语音跨平台验证（mpv/ffmpeg，SILK 路径）（2）
- D6 存储路径与 100 MiB 配额：`%APPDATA%` / `~/Library/Application Support` / XDG（1）

### E. 打包与 CI（12–17）
- E1 Linux deb：CPack/DPkg、依赖声明、.desktop、图标（2）
- E2 Linux AppImage（可选）（1–2）
- E3 Windows MSI/NSIS：VC 运行库、依赖 DLL、图标、代码签名（3–4）
- E4 macOS pkg：universal2、Hardened Runtime、entitlements、公证 + staple（4–6）
- E5 GitHub Actions 三平台矩阵、缓存、产物归档（3–4）
- E6 版本号与更新检查（可选）（2）

### F. 回归与稳定（10–15）
- F1 登录（扫码/手机号）、会话同步、收发、历史（4）
- F2 图片/GIF/视频/语音/文件/聊天记录（4）
- F3 通知、托盘、IME、DPI、多显示器（3）
- F4 崩溃、内存、首启与冷启动（3）

## 合计

| 范围 | 人日 |
|---|---|
| Linux deb + Windows + macOS（逐平台签名） | 78–119（中位 ~95） |
| Linux deb + Windows（macOS 后置） | 60–75 |
| 追加：签名原生移植（替代 B） | +25–40，风险高 |

## 交付物

- Linux：`.deb`（amd64，后续 arm64），可选 AppImage
- Windows：`.msi`（或 NSIS `.exe`）+ 便携 zip，x64
- macOS：`.pkg`（arm64，可选 universal2），Hardened Runtime + 公证
- CI：三平台自动构建、版本注入、产物上传

## 主要风险

1. **签名**：Windows/macOS 官方包的结构、VM 版本、TLS/线程模型都可能与 Linux 不同；
   逆向失败则登录不可用。必须先拿到官方安装包做验证。
2. **macOS 公证**：需要 Apple Developer Program 账号与证书，流程不可绕。
3. **UI 重写**：现有 6.6k 行是 X11 自绘，行为细节（选择、滚动、IME、拖放）容易回退。
4. **依赖体积**：FFmpeg + libmpv + ICU 会让安装包达到 100–200 MB 量级。
5. **单进程约束**：macOS 视频/通知必须 in-process；不能用 helper 进程规避。

## 建议路径

1. 先做 A（解耦 + 构建），不依赖任何选型，1 周内可开工。
2. 并行启动 B1/B2（Windows 签名），这是唯一阻塞项，越早验证越好。
3. C 阶段用 Qt6 在 Linux 上先落地新版 UI，再平移到 Win/macOS。
4. D/E 按平台补齐，最后 F 全量回归。
5. macOS 放到 Windows 之后，避免公证流程拖慢主线。

## 已确认决策（2026-12-03）

- 签名：沿用 Linux 现有内嵌镜像方案，不逐平台重新逆向
- Windows：`exe`（NSIS 安装器），x64
- macOS：`pkg`，不做代码签名/公证
- UI：参考上级 `NekoMusic` 的结构（Qt6 Widgets + CMake Presets + 三平台构建脚本 + packaging/），
  保持现有 UI 外观与交互不变

### 该决策带来的硬约束

内嵌镜像是 **Linux x86-64 机器码**，依赖 SysV ABI 与 glibc/libstdc++ 符号，
不能直接在 Windows/macOS 上执行。要做到“不重新逆向”，只有一条路：**兼容层**。

- Windows x64：进程同为 x86-64，用 `__attribute__((sysv_abi))` 包一层符号 shim
  （MinGW 支持），补 TLS/`dladdr`/线程；894 个外部符号里签名路径实际用到的子集需要逐个补
- macOS：只能用 **x86_64**（Intel 或 Rosetta），arm64 无法执行这份镜像；
  还要补 libstdc++ ABI（`std::string` 布局等）的 shim
- 两端都需要真机或 CI 才能验证，Linux 上只能交叉编译

因此签名段的工作量从“重新逆向”变成“兼容层”，风险相当：

| 方案 | 人日 | 说明 |
|---|---|---|
| Windows 兼容层 | 10–18 | sysv_abi shim + TLS + 逐符号补齐 + 回归 |
| macOS x86_64 兼容层 | 10–18 | 再加 libstdc++ ABI 兼容 |
| 原生算法移植（可选） | 25–40 | 一次到位、支持 arm64，但需完整翻译 VM 签名树 |

若必须支持 Apple Silicon 原生（arm64），当前镜像方案走不通，只能选原生移植。

### 修订后的合计

| 范围 | 人日 |
|---|---|
| Linux deb + Windows exe + macOS x86_64 pkg（兼容层） | 76–115，中位 ~95 |
| 追加：macOS arm64（原生算法移植） | +25–40 |

## 范围变更：只做 Linux + Windows（2026-12-03）

macOS 取消，不再评估 pkg/公证。目标改为：

- Linux：`deb`
- Windows x64：NSIS `exe`
- UI：Qt6，参考 NekoMusic 的构建与打包结构，外观交互保持现状
- 签名：沿用 Linux 内嵌镜像，不重新逆向；Windows 走 SysV ABI + 符号 shim

### 已落地（本仓库）

- `qq-qt`：Qt6 登录壳，`-DQQ_BUILD_QT=ON` 构建，已在 Linux 实机跑通（二维码窗口）
- `qq_core`：protocol / login / security 抽成静态库，Qt 与 X11 两套 UI 共用
- CMake 拆分：`QQ_BUILD_X11` / `QQ_BUILD_QT` 互斥可选；关掉 X11 后不再依赖 X11/Pango/DBus/mpv
- Windows 脚手架：`cmake/toolchains/mingw-w64.cmake`、`CMakePresets.json`（windows-mingw-release）、
  `packaging/windows/qq.nsi`、`build_windows.sh`（PE 依赖递归补齐 + makensis）

### 剩余工作（Windows 专项）

1. Windows 依赖链：vcpkg（x64-mingw-static）装 OpenSSL/zlib/libpng/libjpeg-turbo/ICU/json-c/FFmpeg/libqrencode，
   Qt6 MinGW 套件（aqtinstall），先让 `qq-qt.exe` 交叉编译通过
2. Qt UI 全量：会话列表、消息流、输入框/IME、图片/GIF/视频/文件、通知、托盘、拖放
3. 签名兼容层：`__attribute__((sysv_abi))` 包 894 个外部符号里签名路径用到的子集，
   补 TLS/`dladdr`/线程，黄金向量回归
4. Windows 平台能力：Toast 通知、原生文件对话框、libmpv `wid` 内嵌、剪贴板/拖放
5. 安装器与 CI：PE 依赖补齐、NSIS、GitHub Actions windows runner 构建与冒烟测试

修订工作量（Linux + Windows，不含 macOS）：**约 60–80 人日**。

## 需要确认的决策

1. UI 技术栈：Qt6（推荐）/ 保留自绘 + 跨平台 canvas / 其他
2. 签名路线：逐平台逆向官方（需要 Windows、macOS 官方安装包）/ 原生算法移植
3. macOS：仅 arm64 还是 universal2；是否已有 Apple 开发者账号
4. Windows：MSI 还是 NSIS/便携版；是否需要代码签名证书
5. 功能对等：Win/macOS 是否必须首版就支持视频、语音、文件传输全量
