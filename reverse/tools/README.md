# 签名 VM 分析工具

只在分析时需要 `wrapper.node`，产品构建不依赖它。

```bash
DEB=/tmp/qq-3.2.36/opt/QQ/resources/app
g++ -std=c++20 -O1 -rdynamic -I src/protocol reverse/tools/reverse/tools/sign_call.cpp reverse/tools/native_loader.cpp -o sign_call -lssl -lcrypto -ldl
QQ_SIGNING_MODULE=$DEB/wrapper.node ./sign_call
```

- `native_loader.cpp`：旧版 dlopen 加载器 + `signRequest`，提供 `qqsign.h` 实现。
- `sign_probe.cpp`：可用环境变量 `SM/SU/SC/SQ/SN/SB` 改变 machineId/uin/command/seq/长度/字节。
- `sign_call.cpp`：直接调用 `0x690e739` 的最小 ABI 样例。
- `page_touch.cpp`：SIGSEGV 页面陷阱，统计一次签名的执行页。
- `extract_pages.cpp`：页面工作集 + 全 RW 页快照，输出 `/tmp/sec_blob.bin`、`/tmp/sec_pages.txt`。
- `freeze.gdb`：冻结 `time`/`clock_gettime`；`stages.gdb`：截获三个阶段输出。
- `md5_trace.gdb` / `sha_trace.gdb` / `tea_trace.gdb`：排除标准算法。

gdb 脚本依赖 ASLR 关闭后的固定基址 `0x7fffed14b000`。
