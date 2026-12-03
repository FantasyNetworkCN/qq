# QQ 3.2.36-55123 wrapper.node — 文件上传逆向笔记

目标：`/opt/QQ/resources/app/wrapper.node`（153,411,400 B，ELF x86-64，stripped）。
目的：解释并修复本项目的群文件 `100362`、私聊文件 `200013`。

## 结论

服务端拒绝的不是参数、UA、版本或权限，而是**上传通道**。

- 申请上传 `OidbSvcTrpcTcp.0x6d6_0` 返回的是 **FTN 上传会话**：
  - `host = njc-upload.ftn.qq.com`（结果字段 5）
  - `port = 80`（字段 14）
  - `upload_key`（字段 9，101 B = 32 B + 32 B + 37 B ASCII fileId）
- 当前实现丢弃了该 host/port，改发到图片用的 `HttpConn.0x6ff_501` 通用节点，并按 `PicUp.DataUp` 组包。
- 通用节点能收字节，但不会把群文件条目置为“上传完成”；FTN 节点才认识这个会话。

## 原始响应证据

### 0x6d6_0 申请（群 1082045433，524288 B 测试文件）

```
envelope:
  1: 0x6d6
  2: 0
  3: 0
  4: body

body.1 (result):
  1: 0
  2: "ok"
  4: "153.3.47.19"
  5: "njc-upload.ftn.qq.com"
  6: 102            # bus_id
  7: "/<uuid>"
  8: 20 B sha1
  9: 101 B key
 10: 0              # exists
 12: "11.152.43.245"
 14: 80             # port
```

`upload_key` 尾部 37 B 就是 `fileId` 的 ASCII（含前导 `/`），前 64 B 是两组 32 B 二进制。

### DataUp 分片（base.field8 = 71，群文件业务猜测值）

请求：
```
head.1 base {1:1, 2:uin, 3:"PicUp.DataUp", 4:seq, 6:appId, 7:16, 8:71}
head.2 segment {2:total, 3:offset, 4:len, 6:ticket, 8:chunk_md5, 9:file_md5}
head.3 extend (空 / key / 多种 proto 组合均试过)
head.4 0
head.5 signature {1:8, 2:a2, 3:appId}
frame: 0x28 | u32 headLen | u32 bodyLen | head | chunk | 0x29
```

响应 head：
```
1: base 回显（8:71）
2: segment 回显
3: 100362
4: 0
5: 0/1
6: 25..52        # 随请求变化的子码
7: 空或 6 B
8: 服务器毫秒时间
9: 0
10: 0
body length: 0
```

结论：`100362` 是数据面返回码，发生在第一个分片，和文件大小、MD5/SHA1、extend 内容无关。

### 其他 base.field8 的对照

- `61/66/67/68/90/3/5/6/21/22/23/24/34/39/45/47/48/49/52/53`：分片返回 0，`upload ok`。
- 随后 `OidbSvcTrpcTcp.0x6d9_4` 固定返回：
  - `-1002 send feed not all success. failed_count=1`
  - 单项 `-1002 file not upload complete`
- `71/72/102/103`：第一个分片 `100362`。
- `69`：`100302`。

说明：这些命令能把数据传到某个通道，但群文件条目状态始终未完成。

## FTN 直连实验

```
POST http://njc-upload.ftn.qq.com:80/ftn_handler?bmd5=<file_md5>
Cookie: FTN5K=<upload_key hex>

HTTP/1.1 400 Bad Request
Server: Ftn-Up-Cos/1.0
Err-Msg: parse header fail
User-Returncode: -89023
```

已排除：
- 裸 body、`Content-Range`、`Range`、chunked、PUT/PATCH；
- `bmd5` 大小写、加 `uin`/`ftn5k`/`fname` 参数；
- key 用 hex/base64、`Cookie`/普通 header/query；
- `/ftn_handler/<fileId>?...`、`/ftn_handler/?...`；
- 4/8 字节 BE/LE 的 offset/size/total 头；
- 把完整 HTTP 请求塞进 body。
- `multipart/form-data`（file/data/upload 字段，以及 bmd5/FTN5K/uin + file 组合）。

全部返回同一 `-89023 parse header fail`，说明 `/ftn_handler` 的**请求体块头**格式未对上，服务端在解析块头阶段就拒绝了。

## wrapper.node 中的锚点

- `http://{}:{}/ftn_handler?bmd5=` @ 0x00b67dc2
- ` FTN5K={}` @ 0x00b67e30
- `SessionId[{}] UploadNextBlock uNewBlockSize:{} range:{} total size:{}`
- `SessionId[{}] OnDownloadComplete upload failed, request_result:{}, sUserReturnCode:{}`
- `../../common/litetransfer/src/transfer/FTNUploadTask.cpp`
- URL 组包函数：`0x89c26c0`（`[obj+0x109]` 选择 http/https；host/port 在 `obj+0x68/0xe8`）
- 日志包装：`0x89c4eb0`、`0x89c63e0`

BDH 侧（群文件也可能走的新路径）：
- `first slice return, next_slice_index={} slice_size={} resume_start_pos={}`
- `UpdateRequestBody init info, upload_id={}, slice_index={}`
- `prepare to upload file ... with_init_info={} slice_sha1={}`
- `cmd_id:{}, file size:{}, file_cumulate_sha1s size:{}, final cumulate_sha1s size:{} , bdh_ext_buf_with_sha1s_: {}`
- `bdh_cmd_id_ is unkonw!!! biz_type = {}, store_region = {}, is_original = {}`

## 下一步

1. 定位 `litetx` 的 `UploadNextBlock` 写请求头的代码（当前只找到日志与 URL 组包）。
2. 或抓一次官方客户端的小文件上传（`njc-upload.ftn.qq.com:80` 是明文 HTTP），直接得到块头字节。
3. 按 FTN 协议实现后，再验证 `0x6d9_4` 发布；私聊 `200013` 同源。

未验证的代码没有提交到 `main`。

# 追加：安全签名器（VM）逆向进展

目标函数链：
- 导出包装：`0x35916e0`（设置 machineId/uin/配置，调用 VM）
- VM 入口：`0x69225ac`（`dladdr` + 魔数状态机）
- 内部阶段：`0x690e739`、`0x690c820`、`0x68fda72`（字符串/摘要流水线）

可复现实验（分析工具，不在产品内）：
- 用 gdb 冻结 `time()` 和 `clock_gettime()` 后，同一输入的签名**完全确定**；
  同一进程连续两次签名一致。
- 未冻结时每次输出不同：随机性来自时间/时钟，不是 `/dev/urandom`（无 openat）。
- 签名 48 B，`token`/`extra` 为空。

结构：
- 固定时间、固定 payload、改变 machineId/uin/command/sequence：
  - 前 16 B 不变；
  - 后 32 B 改变。
- 改变 payload 内容或长度：48 B 全部改变。
- 结论：`sign = f16(payload) || f32(payload, machineId, uin, command, sequence, time)`。

已排除：
- 标准 MD5（0x89166a7 压缩函数在签名期间 0 次命中）；
- SHA-256（0x696421e 轮函数 0 次命中）；
- 模块内 AES（0x68d9de0 / 0x6f50431 0 次命中）；
- TEA（0x4f5b390 / 0x50e66ce / 0x65bc940 / 0x675e93c / 0x68a905d 0 次命中）。

签名期间 `time` 命中 15 次、`clock_gettime` 26 次。VM 使用自定义摘要/混合，
不是可直接替换的标准密码学调用。

下一步（端口化）：
1. 对 `0x690e739` 做输入/输出定位，确认它是否产生前 16 B；
2. 逐层把 VM 状态机翻译成 C++（状态常量 → switch），保留确定的时间输入；
3. 用冻结时钟的官方输出做黄金测试，逐字节对齐。

## 签名器分层（继续）

- `0x690e739(out, ctx, seq_string, payload_string)` 返回一个 **48 B 中间值**
  （libstdc++ std::string 布局：[ptr,len,cap]，len=0x30）。
- 该 48 B 中间值与最终 `sign` **不相同**，说明后面还有一层混合。
- 最终三个输出槽位在 VM 入口 `0x69225ac` 的 `rbp/0x100/0x200`，
  由 `0x690e739`、`0x690c820`、`0x68fda72` 分别填充后再经过尾部状态机转换。
- 已捕获样例（payload=32×0x00，seq="1"，machineId=32×'a'，uin=123456）：
  - `0x690e739` 输出：`0f1c05864a53903de727f7fac4fad7c3ff7f70088f422371b88daae8ebfdeb68798421721eba99a441f8c7cfe1eed4c0`
  - 同次最终 sign：`8828b1bb468e1c075d0c8a4bd3d8790f6fba54435ac7c5127dd2fbcb85e9cf06deabe2ab3cfd387e0eb7b7eece3256ee`

下一步：分别捕获 `0x690c820` / `0x68fda72` 的输出和最终槽位内容，建立
`(payload, seq, machineId, uin, time) -> sign` 的逐层黄金测试，再开始 C++ port。

## 关键突破：0x690e739 就是最终签名

用 gdb 在 `0x69225ac` 中三个阶段调用后分别取输出，确认：

- `0x690e739(out, ctx, seq, payload)` 返回的 48 B **与最终 sign 完全一致**（同一 payload/seq/config 下逐字节相同）。
- `0x690c820`、`0x68fda72` 只填充辅助槽，不改变最终 48 B。
- 因此只需要移植/复用 `0x690e739` 这一个函数树。

已可独立调用（分析用，不进入产品）：

```cpp
// 加载 wrapper.node，dlinfo 取 base
init(base+0x691d00b, log, get, set);
const char* cfg[] = {"", "linux", "", "123456", "machineId..."};
configure(base+0x691d691, cfg);

unsigned char ctx[160] = {};
ctx[8] = 1;
std::string seq = "1";
std::string payload(32, '\0');
std::string out;
((void(*)(std::string*, void*, std::string*, std::string*))(base+0x690e739))(
    &out, ctx, &seq, &payload);
// out.size() == 48，内容即 sign
```

样例（payload=32×0x00, seq="1", uin=123456, machineId=32×'a'）：

```
150a9656348aa8d2231db65f4993e029d4e8589a526980944eed162a54d8799d33a6be0e3d37b68a6c3ad99e0203d28a
```

下一步选择：
1. 直接移植 `0x690e739` 的函数树（VM 状态机，工作量大）；
2. 用页面触碰测量 `0x690e739` 真正执行的代码/数据页，把这段实现以嵌入镜像方式编进程序（不含 .so 文件）。

## 官方文件上传抓包（strace，2026-12-03）

官方客户端文件上传**不走 /ftn_handler**，而是：

```
POST /cgi-bin/httpconn?htcmd=0x6FF0087&uin=...
DataUp frame: 0x28 | u32 headLen | u32 chunkLen | head | chunk | 0x29
```

head 关键字段（群文件，814 B 测试文件）：

```
base:
  1: 1
  2: uin
  3: "PicUp.DataUp"
  4: 1 (seq)
  5: 0
  6: appid
  7: 16
  8: 102          # 不是 71

segment:
  1: 0
  2: total size
  3: offset
  4: length
  6: 104 B HttpConn ticket
  8: chunk md5
  9: file md5
  10: 0
  13: 0
```

extend（370 B）：

```
1: 100
2: 1
100: {
  100: {100: uin, 200: groupUin, 400: groupUin}
  200: {
    100: size
    200: md5
    300: sha1
    400: md5
    500: 20 B 服务端/累计 sha1（官方样例与文件 sha1 不同）
    600: fileId
    700: 101 B uploadKey
    800: 5242880
    801: {1: sha1}
  }
  300: {100:3, 200:"100", 300:3, 400:"1.1.1", 600:4}
  400: {100: fileName}
  500: {200: {1: {1:1, 2:applyIp}, 3: applyPort}}
}
```

复现结果：

- 按该格式上传后 **100362 消失，分片返回 0（成功）**，response field9 等于文件大小。
- `OidbSvcTrpcTcp.0x6d9_4` 仍然返回 `-1002 file not upload complete`。
- 说明格式正确，剩余问题在“完成状态/feed 请求”这一层。

## 私聊文件上传抓包（2026-12-03）

私聊文件同样走 `POST /cgi-bin/httpconn?htcmd=0x6FF0087`，但 head 布局与群文件不同：

- `base.field3` 是 26 B 的自定义 blob：原始 `"PicUp.DataUp"` + `4:1,5:0,6:appid,7:16,8:95`
  （群文件是普通字符串 + `8:102`）
- `extend.100` 里文件项字段号是 **1640** 而不是 200：
  - `1640.100` = size
  - `1640.1640` = md5
  - `1640.300` = sha1
  - `1640.400` = md5
  - `1640.500` = 另一个 20 B hash
  - `1640.600` = c2c fileId（`md5_uuid` 形式）
  - `1640.700` = 523 B uploadKey
- `extend.100.500` = 多个 `1640:{1:{1:1,2:ip},2:port}` 地址（端口在字段 2，不是 3）
- 抓包文件恰好 32768 B，所以单分片无法确定上限；实现按 32 KiB 分片（更小的分片对所有大小都合法）

抓包样本：`/tmp/pm_frame.bin`（33934 B，head 1156 B，chunk 32768 B）。

## 私聊 DataUp 已实现（2026-12-03）

`prepareFileUpload` 私聊分支按抓包重写：

- extend.100.1640 文件项：`100` size、`1640` md5、`300` sha1、`400` md5、
  `500` 服务端 20 B 哈希（响应里找 20 B 值，找不到回退文件 sha1）、`600` fileId（`md5_uuid`）、
  `700` 原样回显申请响应 field 220（`{100:2,102:{...}}`）
- extend.100.300：`{100:3, 1640:"100", 300:3, 400:"1.1.1", 600:4}`
- extend.100.500：把 `fetchHighwayEndpoints` 的节点写成
  `1640:{1:{1:1,2:ip}, 2:port}`
- extend.1640 = 1

`uploadFileData` 私聊分支：

- `base.field3` 改为 `"PicUp.DataUp"` + `4:1,5:0,6:appId,7:16,8:95` 的 26 B 内联 blob
- `base.field8 = 95`，分片 32 KiB

待验证：需要真实发送一次私聊文件看服务端回执（`file-chunk-response` 的 field3，
200013 就是这个字段）。

## 从官方 strace 还原的真实私聊帧（2026-12-03）

`/tmp/off2.strace`（官方客户端 361 MB 写调用日志）里有完整 DataUp 帧：
`/tmp/official_pm_frame.bin`（33934 B，head 1156，chunk 32768）。之前那份
`pm_frame.bin` 是拼错的，字段号 1640、tag 长度、地址来源都不可信。

真实布局：

```
base:
  1: 1
  2: "uin"
  3: "PicUp.DataUp"        # 12 字节
  4: seq
  5: 0
  6: appId
  7: 16
  8: 95                    # 私聊；群文件是 102
extend:
  1: 100
  2: 1
  100: {
    100: {100: uin, 200: 0, 400: 0}
    200: {100: size, 200: md5, 300: sha1, 400: md5,
          500: 服务端 20 B（申请响应 220.102.2）, 600: fileId, 700: uploadKey}
    300: {100: 3, 200: "100", 300: 3, 400: "1.1.1", 600: 4}
    400: {100: fileName}
    500: {200: {1: {1: 1, 2: ip}, 2: port} × N}   # 节点取自申请响应 210
  }
  200: 1
```

节点字段 210：`{3: ipv4, 4: port, 5: 100/200}`（小端 u32 转点分十进制）。

离线复算：base 42 B、extend 862 B 与官方帧逐字节一致，`0xe37_800` 返回 0，
文件消息正常投递。

## 群文件仍卡在 file not upload complete

群文件分片回执 `code=0`、`field9=上传字节数`，但 `0x6d9_4` 报
`-1002 file not upload complete`。申请响应带 `field4`（如 59.83.207.229）、
`field5`（njc-upload.ftn.qq.com）、`field14`（80），分片必须先打到该节点，
打通用 HttpConn 节点会被收下但不计入文件条目。另外官方帧里
`extend.100.500` 的端口在字段 **2**，不是 3。

官方上传前还会在同一节点发一次 `0x6ff0082`（`PicUp.Echo`，60 B 帧：
base `{1:1,2:uin,3:"PicUp.Echo",4:0,5:0,6:0,8:91,10:0}`，segment
`{2:0,3:0,4:0,11:0}`），若分片仍不完成需要补这一步。

## 群文件“卡校验中”

`hashUploadFile` 的 `std::async` 完成后没有 `wakeWorker()`，消息循环睡在
eventfd 上，文件永远停在“校验中”。已改为任务结束（含异常）必唤醒。
