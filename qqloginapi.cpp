#include "qqloginapi.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <json-c/json.h>
#include <unistd.h>

namespace {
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
    int events[2];
    if (::pipe2(events, O_CLOEXEC) != 0) {
        fail("无法创建进程内通信通道");
        return false;
    }
    eventReadFd_ = events[0];
    ::fcntl(eventReadFd_, F_SETFL, ::fcntl(eventReadFd_, F_GETFL, 0) | O_NONBLOCK);

    setState(State::Failed, "纯 C++ QQ 协议层尚未初始化");
    return false;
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
            } else if (kind == "accounts") {
                json_object *list = nullptr;
                if (json_object_object_get_ex(root, "list", &list) && list
                    && json_object_array_length(list) > 0) {
                    json_object *account = json_object_array_get_idx(list, 0);
                    json_object *nick = nullptr;
                    json_object *display = nullptr;
                    json_object_object_get_ex(account, "nickName", &nick);
                    json_object_object_get_ex(account, "displayAccount", &display);
                    std::string message = "发现已保存账号";
                    if (nick) {
                        message += ": ";
                        message += json_object_get_string(nick);
                    } else if (display) {
                        message += ": ";
                        message += json_object_get_string(display);
                    }
                    setState(State::Starting, message + "，正在恢复会话…");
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
