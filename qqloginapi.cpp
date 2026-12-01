#include "qqloginapi.h"

#include <node.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <thread>
#include <unistd.h>

extern "C" void qq_magic_napi_register(napi_module *module)
{
    napi_module_register(module);
}

extern "C" int node_environment_stopping_shim(void *isolate)
    __asm__("_ZN4node21IsEnvironmentStoppingEPN2v87IsolateE");

extern "C" int node_environment_stopping_shim(void *isolate)
{
    (void)isolate;
    return 0;
}

namespace {
constexpr auto kBootstrap = R"JS(
const fs=require("fs"),readline=require("readline"),os=require("os"),crypto=require("crypto"),path=require("path");
const outFd=+process.env.QQ_LOGIN_EVENT_FD,inFd=+process.env.QQ_LOGIN_COMMAND_FD;
const emit=(type,p={})=>{
 const raw=JSON.stringify({type,...p})+"\n";
 fs.writeSync(outFd,raw);
 try{fs.appendFileSync("native-events.jsonl",type==="logged_in"?"{\"type\":\"logged_in\",\"redacted\":true}\n":raw)}catch{}
};
const encodeArgs=a=>a.map(v=>{try{return typeof v==="string"?v:JSON.stringify(v,(k,x)=>typeof x==="bigint"?x.toString():Buffer.isBuffer(x)?{buffer:x.length}:x)}catch{return String(v)}});
let s;
try{
 const wrapperPath=process.env.QQ_WRAPPER_NODE;
 let pkg={};try{pkg=JSON.parse(fs.readFileSync(path.join(path.dirname(wrapperPath),"package.json"),"utf8"))}catch{}
 const clientVer=pkg.version||"3.2.35-54395",appVersion=clientVer.split("-")[0],buildVer=String(pkg.buildVersion||clientVer.split("-")[1]||"54395");
 const appId=String(pkg.appid?.linux||pkg.appid?.win32||"537391511");
 const qua=`V1_LNX_NQ_${appVersion}_${buildVer}_GW_B`;
 const w=require(wrapperPath);
 try{
  const engine=w.NodeIQQNTWrapperEngine.get();
  const root=process.cwd();
  engine.initWithDeskTopConfig({
   platform_type:7,app_type:8,app_version:appVersion,os_version:os.release(),
   global_path_config:{desktopGlobalPath:root,mobileGlobalDBPath:root+"/nt_data",mobileGlobalDataPath:root+"/nt_data",mobileGlobalTempPath:root+"/tmp",base_path_prefix:root},
   thumb_config:{maxSide:960,minSide:128,longLimit:960,density:1},
   use_xlog:false,qua,enableEnvConfig:false
  },(...a)=>emit("engine_init",{args:encodeArgs(a)}));emit("engine_ready");
 }catch(e){emit("engine_failed",{message:String(e.message||e)})}
 s=w.NodeIKernelLoginService.get();
 let machineSource="";
 try{machineSource=fs.readFileSync("/etc/machine-id","utf8").trim()}catch{}
 const machineId=crypto.createHash("sha256").update(machineSource||os.hostname()).digest("hex");
 s.initConfig({machineId,platVer:"linux",commonPath:process.cwd(),clientVer,hostName:os.hostname(),appid:appId,externalVersion:appVersion});
 s.addKernelLoginListener({
  onQRCodeGetPicture:i=>{const u=i?.pngBase64QrcodeData||"",m="base64,";const p=u.indexOf(m);emit("qr",{url:i?.qrcodeUrl||"",png:p>=0?u.slice(p+m.length):u});try{s.startPolling()}catch{}},
  onQRCodeLoginPollingStarted:()=>{},
  onQRCodeSessionUserScaned:()=>emit("scanned"),
  onUserLoggedIn:(...a)=>emit("logged_in",{data:JSON.stringify(a,(k,v)=>typeof v==="bigint"?v.toString():Buffer.isBuffer(v)?{buffer:v.length}:v)}),
  onQRCodeSessionFailed:(...a)=>emit("qr_failed",{args:encodeArgs(a)}),onQRCodeSessionQuickLoginFailed:(...a)=>emit("quick_login_failed",{args:encodeArgs(a)}),
  onLoginFailed:(...a)=>emit("login_failed",{args:encodeArgs(a)}),onPasswordLoginFailed:(...a)=>emit("login_failed",{args:encodeArgs(a)}),
  onChange:()=>{},onDelete:()=>{},onLoginDisConnected:()=>{},onLoginConnecting:()=>{},
  onLoginState:(...a)=>emit("login_state",{args:encodeArgs(a)}),onUnusualDeviceVerifyState:(...a)=>emit("unusual_state",{args:encodeArgs(a)}),onUnusualDeviceVerifyResult:(...a)=>emit("unusual_result",{args:encodeArgs(a)}),
  onQQLoginNumLimited:(...a)=>emit("login_limited",{args:encodeArgs(a)}),onLogoutSucceed:()=>{},onLogoutFailed:()=>{}
 });emit("ready");
 try{s.connect()}catch{}
 s.getQRCodePicture();
}catch(e){emit("fatal",{message:String(e.message||e)})}
const input=readline.createInterface({input:fs.createReadStream(null,{fd:inFd}),crlfDelay:Infinity});
input.on("line",line=>{try{const c=JSON.parse(line);if(c.type==="get_qr"){s.abortPolling();const ok=!!s.getQRCodePicture();emit("qr_requested",{ok})}else if(c.type==="cancel"){s.abortPolling();emit("cancelled")}}catch(e){emit("fatal",{message:String(e.message||e)})}});
input.on("line",line=>{if(line.includes('"shutdown"')){try{s.abortPolling()}catch{};try{s.destroy()}catch{};process.exit(0)}});
input.on("close",()=>{try{s.abortPolling()}catch{};try{s.destroy()}catch{}});
)JS";

void writeAll(int fd, const std::string &text)
{
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t count = ::write(fd, text.data() + offset, text.size() - offset);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        offset += static_cast<std::size_t>(count);
    }
}

std::vector<std::uint8_t> decodeBase64(const std::string &input)
{
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int table[256];
    std::fill(std::begin(table), std::end(table), -1);
    for (int i = 0; i < 64; ++i) {
        table[static_cast<unsigned char>(alphabet[i])] = i;
    }

    std::vector<std::uint8_t> result;
    result.reserve(input.size() * 3 / 4);
    int value = 0;
    int bits = -8;
    for (const unsigned char character : input) {
        if (character == '=') {
            break;
        }
        if (table[character] < 0) {
            continue;
        }
        value = (value << 6) | table[character];
        bits += 6;
        if (bits >= 0) {
            result.push_back(static_cast<std::uint8_t>((value >> bits) & 0xff));
            bits -= 8;
        }
    }
    return result;
}
} // namespace

QqLoginApi::QqLoginApi() = default;

QqLoginApi::~QqLoginApi()
{
    if (commandWriteFd_ >= 0) {
        ::close(commandWriteFd_);
    }
}

bool QqLoginApi::start()
{
    std::vector<std::string> candidates;
    if (const char *configured = std::getenv("QQ_WRAPPER_NODE")) {
        candidates.emplace_back(configured);
    }
    candidates.emplace_back("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node");
    candidates.emplace_back("/opt/QQ/resources/app/wrapper.node");

    std::string wrapper;
    for (const std::string &candidate : candidates) {
        if (::access(candidate.c_str(), R_OK) == 0) {
            wrapper = candidate;
            break;
        }
    }
    if (wrapper.empty()) {
        fail("未找到 QQ 客户端 wrapper.node");
        return false;
    }

    int commands[2];
    int events[2];
    if (::pipe2(commands, O_CLOEXEC) != 0 || ::pipe2(events, O_CLOEXEC) != 0) {
        fail("无法创建进程内通信通道");
        return false;
    }
    commandWriteFd_ = commands[1];
    eventReadFd_ = events[0];
    ::fcntl(eventReadFd_, F_SETFL, ::fcntl(eventReadFd_, F_GETFL, 0) | O_NONBLOCK);

    ::dlopen("libgnutls.so.30", RTLD_NOW | RTLD_GLOBAL);
    ::setenv("QQ_WRAPPER_NODE", wrapper.c_str(), 1);
    ::setenv("QQ_LOGIN_COMMAND_FD", std::to_string(commands[0]).c_str(), 1);
    ::setenv("QQ_LOGIN_EVENT_FD", std::to_string(events[1]).c_str(), 1);

    setState(State::Starting, "正在启动 QQ 客户端登录服务…");
    return true;
}

int QqLoginApi::runNodeMain()
{
    std::string code(kBootstrap);
    std::string name("qq");
    std::string eval("-e");
    char *argv[] = {name.data(), eval.data(), code.data()};
    return node::Start(3, argv);
}

void QqLoginApi::refresh()
{
    if (!ready_) {
        qrPending_ = true;
        return;
    }
    cancelled_ = false;
    send(R"({"type":"get_qr"})");
}

void QqLoginApi::cancel()
{
    cancelled_ = true;
    send(R"({"type":"cancel"})");
    setState(State::Cancelled, "已取消登录");
}

void QqLoginApi::shutdown()
{
    send(R"({"type":"shutdown"})");
}

int QqLoginApi::eventFd() const
{
    return eventReadFd_;
}

void QqLoginApi::readEvents()
{
    char buffer[8192];
    for (;;) {
        const ssize_t count = ::read(eventReadFd_, buffer, sizeof(buffer));
        if (count > 0) {
            inputBuffer_.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    std::size_t newline;
    while ((newline = inputBuffer_.find('\n')) != std::string::npos) {
        const std::string line = inputBuffer_.substr(0, newline);
        inputBuffer_.erase(0, newline + 1);
        if (line.empty() || line.front() != '{') {
            continue;
        }

        json_object *root = json_tokener_parse(line.c_str());
        if (!root) {
            continue;
        }
        json_object *type = nullptr;
        if (json_object_object_get_ex(root, "type", &type) && type) {
            const std::string kind(json_object_get_string(type));
            auto errorDetail = [&](const char *fallback) {
                json_object *args = nullptr;
                if (json_object_object_get_ex(root, "args", &args) && args) {
                    return std::string(json_object_to_json_string_ext(
                        args, JSON_C_TO_STRING_PLAIN));
                }
                json_object *message = nullptr;
                if (json_object_object_get_ex(root, "message", &message) && message) {
                    return std::string(json_object_get_string(message));
                }
                return std::string(fallback);
            };
            if (kind == "ready") {
                ready_ = true;
                setState(State::Starting, "QQ 客户端登录服务已连接");
                if (qrPending_) {
                    refresh();
                }
            } else if (kind == "qr") {
                json_object *png = nullptr;
                json_object *url = nullptr;
                json_object_object_get_ex(root, "png", &png);
                json_object_object_get_ex(root, "url", &url);
                if (png) {
                    auto bytes = decodeBase64(json_object_get_string(png));
                    if (bytes.size() > 8 && bytes[0] == 0x89 && bytes[1] == 'P') {
                        setState(State::WaitingForScan, "请使用手机 QQ 扫描客户端二维码");
                        if (onQrCode) {
                            onQrCode(std::move(bytes),
                                     url ? json_object_get_string(url) : "");
                        }
                    }
                }
            } else if (kind == "scanned") {
                setState(State::WaitingForConfirm, "已扫描，请在手机上确认登录");
            } else if (kind == "logged_in") {
                json_object *data = nullptr;
                json_object_object_get_ex(root, "data", &data);
                setState(State::Succeeded, "QQ 客户端登录成功");
                if (onLogin) {
                    onLogin(data ? json_object_get_string(data) : "{}");
                }
            } else if (kind == "cancelled") {
                setState(State::Cancelled, "已取消登录");
            } else if (kind == "login_state" || kind == "unusual_state"
                       || kind == "unusual_result") {
                setState(state_, kind + ": " + errorDetail(""));
            } else if (kind == "login_limited") {
                fail("登录请求受限: " + errorDetail(""));
            } else if (kind == "fatal" || kind == "login_failed"
                       || kind == "quick_login_failed") {
                fail(errorDetail("QQ 客户端登录失败"));
            } else if (kind == "qr_failed" && !cancelled_) {
                fail("二维码登录失败: " + errorDetail("会话已结束"));
            }
        }
        json_object_put(root);
    }
}

void QqLoginApi::send(const std::string &json)
{
    if (commandWriteFd_ >= 0) {
        writeAll(commandWriteFd_, json + "\n");
    }
}

void QqLoginApi::setState(State state, const std::string &message)
{
    state_ = state;
    if (onState) {
        onState(state, message);
    }
}

void QqLoginApi::fail(const std::string &message)
{
    setState(State::Failed, message);
}
