## QQ Linux 客户端

纯 C++ 实现的 QQ Linux 客户端协议实验项目。当前包含：

- WTLogin `trans_emp` 二维码申请与扫码状态轮询
- secp192k1 ECDH、QQ TEA、MD5/SHA-256
- 原生 X11 登录界面与 libqrencode 二维码渲染
- 登录票据持久化到 `~/.cache/qq-login-api/session.bin`（权限 `0600`）

项目不包含 Node.js、JavaScript、V8、N-API 或 `wrapper.node`，运行时只有一个进程。

### 构建

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
./build/qq
```

依赖：OpenSSL、X11/Xft、libpng、libqrencode。
