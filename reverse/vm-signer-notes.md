# QQ 3.2.36-55123 安全签名 VM 逆向

目标：`/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node`（153,411,400 B，BuildID
`202d5ab3366f98fa`，stripped ELF x86-64）。

结论先行：签名是一个 48 B 的自定义摘要，**不是** MD5/SHA/AES/TEA，随机性全部来自
`time`/`clock_gettime`/`gettimeofday`。冻结这三个时钟后输出完全确定，可做黄金测试。

## 调用链

- 导出包装：`0x35916e0`
  - 参数：`(callback160, NativeString* command, const uint8_t** body, NativeString* out3, uint32 seq)`
  - 初始化 `0x691d00b(log, get, set)`，配置 `0x691d691(config[5])`
- VM 入口：`0x69225ac`
  - `dladdr` + 魔数状态机（`0xb4919fe8 / 0xc7500cbd / 0xcd1136a8 ...`）
- **最终签名函数：`0x690e739`**
  - 参数：`(std::string* out, void* ctx160, std::string* seq, std::string* payload)`
  - `ctx[8] = 1`
  - 返回 48 B，与最终 `sign` 逐字节相同
  - `0x690c820` / `0x68fda72` 只填辅助槽

已确认 `0x690e739` 的输出就是最终 sign：同一输入的阶段输出与最终签名完全一致。

## 结构

固定时钟、固定 payload，改变 machineId / uin / command / sequence：

- 前 16 B 不变
- 后 32 B 变化

改变 payload 内容或长度：48 B 全部变化。

即 `sign = f16(payload) || f32(payload, machineId, uin, command, sequence, time)`。

## 已排除

签名期间断点 0 次命中：

- MD5 压缩 `0x89166a7`
- SHA-256 轮 `0x696421e`
- 模块内 AES `0x68d9de0` / `0x6f50431`
- TEA `0x4f5b390` / `0x50e66ce` / `0x65bc940` / `0x675e93c` / `0x68a905d`

不是 OpenSSL/libcrypto，也没有 `/dev/urandom`（无 openat）。

时钟命中：`time` 15 次、`clock_gettime` 26 次；另有 `gettimeofday`。

## 确定性黄金向量

条件：`time=1700000000`、`clock_gettime/gmtimeofday` 全冻结，machineId=`"a"*32`，
uin=123456，command=`wtlogin.trans_emp`，seq=1，payload=`N×0x00`。

```
N=1   a56443cc07795221d597d4118f68e256b0e3a7e9240681701424d64e6dba7fdc986842a8e960fb49b3f2a48bdddfcae5
N=2   59bb2e53190187d1c206e5593d37d9df0e45ad2aa8509e420a80aba9a6f1fec24e51da5649faa9536101c3f587f1aaf2
N=16  7d9898375608a46898beea59e9def6efbe0a94a7a140519c5e17e005cc47004f8795c9c27ccb1b97c227b1d175a3a98c
N=32  593a8eb581a85a9a04580e65b72b521e8e92798ac686794ee247240fba20c2838776d4ac8341c5f3305e7b57d4e72023
N=33  31e62d4e1a37e61c5dd9e6e2011e3ef57281232f4a188269b2a58db9254c71a281ef2ca7704794148206004e0fcb17c4
N=64  4bb4d122d6cc910f417cffbc12e5ffe27c8e512a793baa2e2c5481ec01d87857ce46feb753ce4e61b23463e3adc25cb1c
```

变体（N=32）：

```
seq=2           593a8eb581a85a9a04580e65b72b521e601669655c84b2edc517cb86b522845477728d8fc8ecf8506a237651d4f5fcd6
uin=654321      593a8eb581a85a9a04580e65b72b521e243df873555864ff2841c9df340742d84db31d98db720b9be25c1d0953250054
command=login   593a8eb581a85a9a04580e65b72b521ea94ade808d089e17620653f7d0dbd2554c05bea10c2aa846bbfdbb7adb33b310
payload[0]=1    66a7be13334dca79f06fa527423f48ea6538c84af8b3e6796e36c9b216ceb0262590d64f2cde2a6fa04f05cfe072c092
```

## 直接调用 ABI（分析用）

```cpp
init(base+0x691d00b, log, get, set);
const char* cfg[] = {"", "linux", "", "123456", "machineId..."};
configure(base+0x691d691, cfg);
unsigned char ctx[160] = {};
ctx[8] = 1;
std::string seq = "1", payload(32, '\0'), out;
((void(*)(std::string*, void*, std::string*, std::string*))(base+0x690e739))(
    &out, ctx, &seq, &payload);
// out.size() == 48
```

可用工具：`tools/sign_call.cpp`、`tools/sign_probe.cpp`。

## 执行工作集测量

用 SIGSEGV + `mprotect(PROT_NONE)` 页面陷阱测量 `configure` + 多次 `0x690e739` 的实际工作集：

- 模块总映射 37,457 页
- 实际触碰 **287 页，1,175,552 B**
- 原始 blob 1,180,148 B，gzip -9 后 **386,002 B**
- 其中可写映射只有 0x9240000 起的约 56 KB（其余为 RELRO 只读）

ELF 动态信息：

- LOAD: R / RX / RW / RW(bss)
- 重定位：`R_X86_64_RELATIVE` 352930、`R_X86_64_64` 6546、`JUMP_SLOT` 835、
  `GLOB_DAT` 75、`DTPMOD64` 3、`DTPOFF64` 2

## 嵌入执行方案（进行中）

1. 快照 post-`init` 的全部工作集页（RO + RW），不保存 `wrapper.node` 文件。
2. 运行时 `mmap` 保留原模块虚拟跨度，按原偏移复制页，应用重定位：
   - RELATIVE/64：`*(u64*)(base+off) += base` / 写入符号地址
   - GLOB_DAT/JUMP_SLOT：`dlsym` 后写 GOT
3. 页面按原权限 `mprotect`（RX/RW），调用 `configure` + `0x690e739`。
4. 黄金向量逐字节比对。

尚未完成：blob 生成器落盘、运行期 loader、TLS 两个符号处理。

## 嵌入执行原型（第一版）

已完成：

- 工作集 blob：289 页 / 1,183,744 B（gzip ≈ 386 KB）
- 重定位表：3,730 条（过滤到工作集页内），137,045 B
- 运行期 loader：mmap 保留原虚拟跨度、按偏移复制页、应用
  RELATIVE / R_X86_64_64 / GLOB_DAT / JUMP_SLOT / TLS、`mprotect` 还原权限
- 已能执行 `0x691d00b`（init），并在 `configure` 阶段推进到创建线程

当前阻塞点：

- 静态快照保存的是"已跑过构造函数"的数据，里面有大量**运行期计算的绝对指针**
  （std::string/容器堆指针、std::function 目标等），它们不在 RELA 表里，换进程后失效。
- 症状：`configure` 创建的线程入口变成 `base+0`。
- 结论：不能快照 post-constructor 数据，必须像 ELF loader 一样：
  1. 用**文件原始字节**（RW 段 + bss 0）作为初始镜像；
  2. 先应用重定位；
  3. 执行 `DT_INIT (0x8efa400)` 和 `DT_INIT_ARRAY (0x8efea50, 265 项)`；
  4. 再调用 `init` / `configure` / `0x690e739`。

下一步：懒分页分析器（SIGSEGV 时从原文件映射缺页并记录），跑完
构造函数 + init + configure + sign，得到最终页集合；产品 loader 只带这份页集合，
在运行期自己跑 INIT_ARRAY，不需要 wrapper 文件。

## 全内存 ELF 加载原型

已实现 `reverse/tools/memload_probe.cpp`：

- 从原始文件读取 4 个 PT_LOAD 段（R / RX / RELRO / RW+bss）
- 应用全部 360,391 条重定位（RELATIVE / R_X86_64_64 / GLOB_DAT / JUMP_SLOT / TLS）
- 按页对齐 mprotect（修正了 mprotect 未对齐导致的 EINVAL）
- 依次执行 `DT_INIT`、`DT_INIT_ARRAY`（265 项）、`init`、`configure`、`0x690e739`

进度：构造函数可以开始执行，但会在 NAPI 相关构造函数处调用
`napi_get_uv_event_loop` 等符号。dlopen 原始模块时这些构造函数未触发，
说明手工执行 INIT_ARRAY 与真实加载器的上下文仍有差异（NAPI host 标志）。

已补齐的分析用符号：`OPENSSL_memory_*`、`sdallocx/mallocx/nallocx`、`gcov`。

下一步选择：
1. 继续补 NAPI 桩，确认构造函数顺序/上下文差异；
2. 只执行安全相关构造函数子集（先定位签名初始化对应的 constructor）；
3. 放弃全模块加载，改为逐函数移植 `0x690e739` 树。

## 突破：内存 ELF loader 已能产出 48 B 签名

修正两处关键问题后，`memload_probe.cpp` 已完整跑通：

1. **RELATIVE 重定位 addend 解析**
   - readelf 的 RELATIVE 行没有 `+`，addend 是行尾十六进制数。
   - 之前误当 0，导致 INIT_ARRAY 第一项变成 `base+0`，构造函数直接跳 0。

2. **TLS 重定位**
   - `_ZSt11__once_call` / `_ZSt15__once_callable` 是 libstdc++ 的 TLS 符号。
   - DTPMOD 必须是 libstdc++ 的 `dlpi_tls_modid`。
   - DTPOFF 不能取 `dlsym - TP`，要用链接期偏移：
     `__once_call = 0x10`、`__once_callable = 0x18`。
   - 修好后 `std::call_once` 不再跳 0，构造函数和 configure 全部通过。

当前结果：

```
ctors done
init done
conf done
sign done
BLOB len=48 <48 bytes>
```

即：从原始文件字节加载、应用 360,391 条重定位、执行 265 个构造函数、
`init`、`configure`、`0x690e739`，全程不需要 dlopen，也不需要 loader 之外的官方代码。

验证说明：

- BLOB 与同进程 dlopen 原生模块的输出**前 16 B 相同，后 32 B 不同**。
- 冻结 time/gettimeofday/clock_gettime 后，同一进程内连续调用一致；
  跨进程仍会变，说明后 32 B 含随机化/进程相关输入（很可能是随机 nonce）。
- 因此不能靠逐字节比对验证；正确性应由服务端扫码/请求是否接受来判定。

下一步：测量“构造函数 + init + configure + sign”全生命周期的页面集合，
生成最终嵌入 blob + 重定位表，接入产品。

样例（固定时钟、同进程）：

```
BLOB a393f13a2ae03bd65d5787e58160d9e0938f40d5e86523f2cd9ba3d755be8ee45f440aa0711c594c1aff39b1e675189f
NATV a393f13a2ae03bd65d5787e58160d9e0e49778a5e4f05003f2ec027592363a1f94ea1a9d08f599c11a836f9036d3f444
```

## 嵌入集成（WIP）

- 生成 `src/security/vm_image.inc` / `vm_reloc.inc`（zlib 压缩，~1.9 MB + ~1.6 MB）
- `src/security/vmsign.cpp`：进程内加载、重定位、构造函数、init/configure/f739
- `qqsign.cpp` 优先使用 VM 签名，失败回退 HMAC
- 构建通过；`qq_image_upload_tests` 通过；`qq_protocol_tests` 在构造函数阶段 SIGSEGV

现象：嵌入页集合（2209 页）来自“全量文件镜像”录制，但实际运行时构造函数会执行
未录制的代码页（如 `0x8d23000`），说明录制路径与嵌入路径存在分支差异。

下一步：找出分支差异（符号解析/线程/自保护 mprotect），或把录制集扩大到稳定覆盖。

## 嵌入签名器已通过测试

根因：之前 SIGSEGV 发生在 `exit()` 的 `__run_exit_handlers`，即**静态析构函数**，
不是构造函数。录制时 trap 已撤掉，析构页未被记录。

修正录制：保留 trap，`atexit()` 注册最末执行的 dump（注册早于模块析构），
把析构路径也纳入页集。页集 2222 页，重定位 360,391 条。

结果：

- `qq_protocol_tests` 通过
- CTest 9/9 通过
- 运行时日志：`安全签名: 内置 VM 签名`
- 运行时 `resources/` 只有 `qq-faces/`，无 wrapper.node、无官方 .so

## 多身份（machineId + uin）与运行期崩溃

现象：`configure` 同一个镜像第二次（换 `machineId` 或 `uin`，例如恢复的会话
`uin=1178878128` 与登录页新设备 `uin=0`）后，VM 在 0x691fe90 附近的混淆状态机里
解引用野指针（`si_addr=0xcffa5032`），1~2 秒内 SIGSEGV。

定位过程：

- 单身份连续签名（同一 machineId/uin）稳定：`configure` 只执行一次，`0x690e739`
  多次调用都返回 48 B。
- 只要第二次 `configure` 带来不同 machineId/uin 就必崩；与线程抑制无关。
- 结论：镜像内部的"已配置"状态绑定在静态数据上，不能重新指向另一个账号。

处理：**每个 (machineId, uin) 使用一份全新的镜像实例**。

- `mapImage()`：gunzip 页集/重定位表 → mmap → 拷页 → 应用 360,391 条重定位
  → 按段 mprotect → 登记基址。
- `startImage()`：`DT_INIT`、265 个 `INIT_ARRAY`、`0x691d00b`。
- `createImage()`：加载后立刻用该身份的 config 调 `0x691d691`，之后只签不发配置。
- 镜像**不释放**：构造函数注册的 exit handler 指向镜像内地址，卸载会在退出时崩。
  身份数量上限 6，实际使用通常只有 2（恢复会话 + 登录页）。

## 后台线程抑制

镜像不是真正的 dlopen 模块：它的 TLS 指向宿主 libstdc++，自己 `std::thread`
启动的工作线程一跑就 SIGILL/SIGSEGV。签名全程同步，所以把镜像创建的线程全部
替换为空函数：

- `pthread_create` 包装里判断：调用栈任意帧落在任一镜像跨度内（`backtrace`，
  因为 `std::thread` 的调用者是 libstdc++，只看返回值地址会漏掉），或当前线程
  正处于镜像调用保护区内（`ImageCallGuard`）。
- 只拦截"镜像发起的"线程，宿主自己的 ImageLoader/网络线程不受影响。

验证：`aa`（同身份两次）、`ab`（两个身份交替）、`b`（仅新身份）三种序列均返回
48 B；GUI 进程持续运行 5 分钟以上，会话同步、头像下载正常。
