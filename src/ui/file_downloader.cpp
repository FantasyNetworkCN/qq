#include "file_downloader.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string_view>

namespace qq::ui {
namespace {
constexpr std::size_t kReadBufferSize = 64 * 1024;
constexpr std::size_t kMaximumHeaderSize = 128 * 1024;

struct Endpoint
{
    std::string host;
    std::string port = "443";
    std::string path = "/";
};

struct TlsSocket
{
    int fd = -1;
    SSL_CTX *context = nullptr;
    SSL *ssl = nullptr;

    ~TlsSocket()
    {
        if (ssl) {
            SSL_set_quiet_shutdown(ssl, 1);
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        if (fd >= 0) ::close(fd);
        if (context) SSL_CTX_free(context);
    }
};

SSL_CTX *tlsContext()
{
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    if (!context) return nullptr;
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_default_verify_paths(context);
    SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_mode(context, SSL_MODE_AUTO_RETRY);
    return context;
}

std::string lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return value;
}

std::string trim(std::string value)
{
    while (!value.empty()
           && (value.front() == ' ' || value.front() == '\t'
               || value.front() == '\r' || value.front() == '\n')) {
        value.erase(value.begin());
    }
    while (!value.empty()
           && (value.back() == ' ' || value.back() == '\t'
               || value.back() == '\r' || value.back() == '\n')) {
        value.pop_back();
    }
    return value;
}

std::optional<std::uint64_t> parseUnsigned(std::string value, int base)
{
    value = trim(std::move(value));
    if (value.empty()) return std::nullopt;
    std::uint64_t result = 0;
    for (const unsigned char character : value) {
        unsigned digit = 0;
        if (character >= '0' && character <= '9') {
            digit = character - '0';
        } else if (base == 16 && character >= 'a' && character <= 'f') {
            digit = character - 'a' + 10;
        } else if (base == 16 && character >= 'A' && character <= 'F') {
            digit = character - 'A' + 10;
        } else {
            return std::nullopt;
        }
        if (result > (std::numeric_limits<std::uint64_t>::max() - digit)
                         / static_cast<unsigned>(base)) {
            return std::nullopt;
        }
        result = result * static_cast<unsigned>(base) + digit;
    }
    return result;
}

std::string takeInternalCookie(std::string &url)
{
    constexpr std::string_view marker = "#qqcookie=";
    const std::size_t position = url.find(marker);
    if (position == std::string::npos) return {};
    std::string encoded = url.substr(position + marker.size());
    url.resize(position);
    if (encoded.size() % 2 != 0) return {};
    std::string cookie;
    cookie.reserve(encoded.size() / 2);
    const auto digit = [](char character) -> int {
        if (character >= '0' && character <= '9') return character - '0';
        if (character >= 'a' && character <= 'f') return character - 'a' + 10;
        if (character >= 'A' && character <= 'F') return character - 'A' + 10;
        return -1;
    };
    for (std::size_t offset = 0; offset < encoded.size(); offset += 2) {
        const int high = digit(encoded[offset]);
        const int low = digit(encoded[offset + 1]);
        if (high < 0 || low < 0) return {};
        cookie.push_back(static_cast<char>((high << 4) | low));
    }
    return cookie;
}

std::optional<Endpoint> parseEndpoint(std::string url)
{
    if (url.rfind("http://", 0) == 0) url = "https://" + url.substr(7);
    if (url.rfind("https://", 0) != 0) return std::nullopt;
    url.erase(0, 8);
    const std::size_t slash = url.find('/');
    std::string authority =
        slash == std::string::npos ? url : url.substr(0, slash);
    Endpoint endpoint;
    endpoint.path =
        slash == std::string::npos ? "/" : url.substr(slash);
    const std::size_t fragment = endpoint.path.find('#');
    if (fragment != std::string::npos) endpoint.path.resize(fragment);
    if (authority.empty() || authority.find_first_of("\r\n") != std::string::npos
        || endpoint.path.find_first_of("\r\n") != std::string::npos) return std::nullopt;
    if (authority.front() == '[') {
        const std::size_t bracket = authority.find(']');
        if (bracket == std::string::npos) return std::nullopt;
        endpoint.host = authority.substr(1, bracket - 1);
        if (bracket + 1 < authority.size() && authority[bracket + 1] == ':') {
            endpoint.port = authority.substr(bracket + 2);
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string::npos
            && authority.find(':') == colon) {
            endpoint.host = authority.substr(0, colon);
            endpoint.port = authority.substr(colon + 1);
        } else {
            endpoint.host = authority;
        }
    }
    return endpoint.host.empty()
        ? std::nullopt : std::optional<Endpoint>(std::move(endpoint));
}

int connectTcp(const std::string &host, const std::string &port)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo *addresses = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &addresses) != 0) {
        return -1;
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)>
        guard(addresses, ::freeaddrinfo);
    for (addrinfo *address = addresses; address; address = address->ai_next) {
        const int fd = ::socket(
            address->ai_family,
            address->ai_socktype | SOCK_CLOEXEC,
            address->ai_protocol);
        if (fd < 0) continue;
        const int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int result = ::connect(fd, address->ai_addr, address->ai_addrlen);
        if (result < 0 && errno == EINPROGRESS) {
            pollfd descriptor{fd, POLLOUT, 0};
            result = ::poll(&descriptor, 1, 12000);
            if (result > 0) {
                int socketError = 0;
                socklen_t length = sizeof(socketError);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                 &socketError, &length) != 0
                    || socketError != 0) {
                    result = -1;
                }
            } else {
                result = -1;
            }
        }
        if (result >= 0) {
            ::fcntl(fd, F_SETFL, flags);
            timeval timeout{30, 0};
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                         &timeout, sizeof(timeout));
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
                         &timeout, sizeof(timeout));
            return fd;
        }
        ::close(fd);
    }
    return -1;
}

bool connectTls(TlsSocket &socket, const Endpoint &endpoint)
{
    if (socket.fd < 0) return false;
    socket.context = tlsContext();
    if (!socket.context) return false;
    socket.ssl = SSL_new(socket.context);
    if (!socket.ssl) return false;
    SSL_set_tlsext_host_name(socket.ssl, endpoint.host.c_str());
    SSL_set1_host(socket.ssl, endpoint.host.c_str());
    SSL_set_fd(socket.ssl, socket.fd);
    return SSL_connect(socket.ssl) == 1;
}

bool writeAll(SSL *ssl, std::string_view data)
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const int count = SSL_write(
            ssl, data.data() + offset,
            static_cast<int>(std::min<std::size_t>(
                data.size() - offset, 0x7fffffff)));
        if (count <= 0) {
            const int error = SSL_get_error(ssl, count);
            if (error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

int readTls(SSL *ssl, char *buffer, std::size_t size)
{
    for (;;) {
        const int count = SSL_read(ssl, buffer, static_cast<int>(size));
        if (count > 0) return count;
        const int error = SSL_get_error(ssl, count);
        if (error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
        return count == 0 ? 0 : -1;
    }
}

std::string headerValue(const std::string &headers, std::string_view name)
{
    std::size_t offset = 0;
    std::string key(name);
    key.push_back(':');
    while (offset < headers.size()) {
        const std::size_t end = headers.find('\n', offset);
        std::string line = headers.substr(
            offset, end == std::string::npos ? std::string::npos : end - offset);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto lowered = lowercase(line);
        if (lowered.rfind(key, 0) == 0) return trim(line.substr(key.size()));
        if (end == std::string::npos) break;
        offset = end + 1;
    }
    return {};
}

int responseStatus(const std::string &headers)
{
    const std::size_t space = headers.find(' ');
    if (space == std::string::npos) return 0;
    return std::atoi(headers.c_str() + space + 1);
}

std::string resolveRedirect(const std::string &current,
                            const std::string &location)
{
    if (location.rfind("http://", 0) == 0
        || location.rfind("https://", 0) == 0) {
        return location;
    }
    const auto endpoint = parseEndpoint(current);
    if (!endpoint) return {};
    if (location.rfind("//", 0) == 0) return "https:" + location;
    if (location.starts_with('/')) {
        return "https://" + endpoint->host + location;
    }
    const std::size_t slash = endpoint->path.rfind('/');
    const std::string base = slash == std::string::npos
        ? "/" : endpoint->path.substr(0, slash + 1);
    return "https://" + endpoint->host + base + location;
}

bool writeFile(int fd, const char *data, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t count = ::write(fd, data + offset, size - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

std::string expandHome(std::string path)
{
    const char *home = std::getenv("HOME");
    const std::string homeValue = home ? home : "/tmp";
    const auto replace = [&](std::string_view token) {
        std::size_t position = 0;
        while ((position = path.find(token, position)) != std::string::npos) {
            path.replace(position, token.size(), homeValue);
            position += homeValue.size();
        }
    };
    replace("${HOME}");
    replace("$HOME");
    return path;
}
} // namespace

FileDownloader::FileDownloader() = default;

FileDownloader::~FileDownloader()
{
    shutdown();
    if (eventFd_ >= 0) ::close(eventFd_);
}

bool FileDownloader::start()
{
    if (eventFd_ >= 0) return true;
    eventFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (eventFd_ < 0) return false;
    for (auto &worker : workers_) {
        worker = std::thread(&FileDownloader::run, this);
    }
    return true;
}

bool FileDownloader::request(std::uint64_t id, std::string url,
                             std::string fileName, std::uint64_t sizeHint)
{
    if (id == 0 || url.empty() || eventFd_ < 0) return false;
    {
        const std::lock_guard lock(mutex_);
        if (stopping_) return false;
        const auto existing = entries_.find(id);
        if (existing != entries_.end()) {
            const auto &old = existing->second;
            std::error_code ec;
            if (old.state != State::Failed && old.state != State::Cancelled
                && !(old.state == State::Completed && !std::filesystem::exists(old.path, ec) && !ec))
                return false;
        }
        entries_[id] = Entry{};
        entries_[id].total = sizeHint;
        requests_.push_back(
            {id, std::move(url), std::move(fileName), sizeHint});
    }
    changed_.notify_one();
    notify();
    return true;
}

bool FileDownloader::cancel(std::uint64_t id)
{
    const std::lock_guard lock(mutex_);
    const auto found = entries_.find(id);
    if (found == entries_.end()) return false;
    auto &entry = found->second;
    if (entry.state == State::Queued) {
        std::erase_if(requests_, [id](const Request &req) { return req.id == id; });
        entry.state = State::Cancelled;
    } else if (entry.state == State::Downloading) {
        entry.state = State::Cancelling;
        if (entry.socket >= 0) ::shutdown(entry.socket, SHUT_RDWR);
    } else return false;
    notify();
    return true;
}

std::optional<FileDownloader::Snapshot>
FileDownloader::snapshot(std::uint64_t id) const
{
    const std::lock_guard lock(mutex_);
    const auto found = entries_.find(id);
    if (found == entries_.end()) return std::nullopt;
    const auto &entry = found->second;
    Snapshot result;
    result.state = entry.state;
    result.bytes = entry.bytes;
    result.total = entry.total;
    result.path = entry.path;
    result.error = entry.error;
    if (entry.state == State::Downloading) {
        const double seconds = std::max(
            0.001, std::chrono::duration<double>(
                       Clock::now() - entry.started).count());
        result.bytesPerSecond =
            static_cast<double>(entry.bytes) / seconds;
    }
    return result;
}

void FileDownloader::readEvents()
{
    if (eventFd_ < 0) return;
    eventfd_t value{};
    while (::eventfd_read(eventFd_, &value) < 0 && errno == EINTR) {}
}

void FileDownloader::shutdown()
{
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        for (auto &[id, entry] : entries_) {
            if (entry.state == State::Queued) entry.state = State::Cancelled;
            if (entry.state == State::Downloading) entry.state = State::Cancelling;
            if (entry.socket >= 0) ::shutdown(entry.socket, SHUT_RDWR);
        }
        requests_.clear();
    }
    changed_.notify_all();
    for (auto &worker : workers_) {
        if (worker.joinable()) worker.join();
    }
}

void FileDownloader::notify()
{
    if (eventFd_ < 0) return;
    while (::eventfd_write(eventFd_, 1) < 0 && errno == EINTR) {}
}

std::filesystem::path FileDownloader::downloadDirectory()
{
    if (const char *explicitPath = std::getenv("XDG_DOWNLOAD_DIR");
        explicitPath && *explicitPath) {
        return std::filesystem::path(expandHome(explicitPath)) / "QQ";
    }
    const char *configHome = std::getenv("XDG_CONFIG_HOME");
    const char *home = std::getenv("HOME");
    const std::filesystem::path homePath = home ? home : "/tmp";
    const std::filesystem::path configPath = configHome && *configHome
        ? std::filesystem::path(configHome) : homePath / ".config";
    std::ifstream config(configPath / "user-dirs.dirs");
    std::string line;
    while (std::getline(config, line)) {
        constexpr std::string_view key = "XDG_DOWNLOAD_DIR=";
        if (!line.starts_with(key)) continue;
        std::string value = line.substr(key.size());
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        value = expandHome(value);
        if (!value.empty() && value.front() == '/') {
            return std::filesystem::path(value) / "QQ";
        }
    }
    const std::filesystem::path translated = homePath / "下载";
    if (std::filesystem::exists(translated)) return translated / "QQ";
    return homePath / "Downloads" / "QQ";
}

std::string FileDownloader::sanitizeFileName(const std::string &fileName)
{
    std::string result;
    result.reserve(std::min<std::size_t>(fileName.size(), 180));
    for (const unsigned char character : fileName) {
        if (character < 0x20 || character == 0x7f || character == '/'
            || character == '\\') {
            result.push_back('_');
        } else {
            result.push_back(static_cast<char>(character));
        }
        if (result.size() >= 180) break;
    }
    if (result.size() < fileName.size()) {
        while (!result.empty() && (static_cast<unsigned char>(fileName[result.size()]) & 0xc0) == 0x80)
            result.pop_back();
    }
    while (!result.empty() && result.back() == ' ') result.pop_back();
    if (result.empty() || result == "." || result == "..") {
        return "QQ文件";
    }
    return result;
}

bool FileDownloader::download(
    const Request &request, int output, std::uint64_t &downloaded,
    std::uint64_t &total, std::string &error)
{
    std::string url = request.url;
    std::string cookie = takeInternalCookie(url);
    if (cookie.find_first_of("\r\n") != std::string::npos) {
        error = "下载凭据无效";
        return false;
    }
    for (int redirect = 0; redirect <= 5; ++redirect) {
        const auto endpoint = parseEndpoint(url);
        if (!endpoint) {
            error = "下载地址格式无效";
            return false;
        }
        TlsSocket socket;
        // Register the descriptor only while this socket owns it. Unregister before close.
        struct Registration {
            FileDownloader &owner;
            std::uint64_t id;
            ~Registration() {
                const std::lock_guard lock(owner.mutex_);
                owner.entries_.at(id).socket = -1;
            }
        } registration{*this, request.id};
        {
            const std::lock_guard lock(mutex_);
            if (entries_.at(request.id).state == State::Cancelling) return false;
        }
        socket.fd = connectTcp(endpoint->host, endpoint->port);
        {
            const std::lock_guard lock(mutex_);
            auto &entry = entries_.at(request.id);
            if (entry.state == State::Cancelling) return false;
            entry.socket = socket.fd;
        }
        if (!connectTls(socket, *endpoint)) {
            error = "无法连接下载服务器";
            return false;
        }
        const std::string cookieHeader = cookie.empty()
            ? std::string{} : "Cookie: " + cookie + "\r\n";
        const std::string headersRequest =
            "GET " + endpoint->path + " HTTP/1.1\r\n"
            "Host: " + endpoint->host + "\r\n"
            "User-Agent: QQ/3.2.36 (Linux; amd64)\r\n"
            "Accept: */*\r\n"
            "Accept-Encoding: identity\r\n"
            + cookieHeader +
            "Referer: https://im.qq.com/\r\n"
            "Connection: close\r\n\r\n";
        if (!writeAll(socket.ssl, headersRequest)) {
            error = "无法发送下载请求";
            return false;
        }

        std::string headers;
        std::string body;
        std::array<char, kReadBufferSize> buffer{};
        std::size_t headerEnd = std::string::npos;
        while (headerEnd == std::string::npos) {
            const int count = readTls(socket.ssl, buffer.data(), buffer.size());
            if (count <= 0) {
                error = headers.empty() ? "下载服务器没有响应"
                                        : "下载响应头不完整";
                return false;
            }
            headers.append(buffer.data(), static_cast<std::size_t>(count));
            headerEnd = headers.find("\r\n\r\n");
            if (headers.size() > kMaximumHeaderSize
                && headerEnd == std::string::npos) {
                error = "下载响应头过大";
                return false;
            }
        }
        body = headers.substr(headerEnd + 4);
        headers.resize(headerEnd);
        const int status = responseStatus(headers);
        if (status >= 300 && status < 400) {
            const std::string location = headerValue(headers, "location");
            if (location.empty()) {
                error = "下载重定向缺少地址";
                return false;
            }
            url = resolveRedirect(url, location);
            const auto next = parseEndpoint(url);
            if (!next || next->host != endpoint->host || next->port != endpoint->port)
                cookie.clear();
            if (url.empty()) {
                error = "下载重定向地址无效";
                return false;
            }
            continue;
        }
        if (status != 200) {
            error = "下载服务器返回 HTTP " + std::to_string(status);
            return false;
        }

        const auto lengthHeader = headerValue(headers, "content-length");
        const auto length = parseUnsigned(lengthHeader, 10);
        if (!lengthHeader.empty() && !length) {
            error = "下载文件长度无效";
            return false;
        }
        const std::uint64_t contentLength = length.value_or(0);
        total = contentLength ? contentLength : request.sizeHint;
        const bool chunked =
            lowercase(headerValue(headers, "transfer-encoding"))
                .find("chunked") != std::string::npos;
        auto progress = [&](std::size_t count) {
            downloaded += count;
            const auto now = Clock::now();
            const std::lock_guard lock(mutex_);
            auto found = entries_.find(request.id);
            if (found == entries_.end()) return;
            found->second.bytes = downloaded;
            found->second.total = total;
            if (now - found->second.lastNotify
                >= std::chrono::milliseconds(100)) {
                found->second.lastNotify = now;
                notify();
            }
        };
        if (!chunked) {
            if (!body.empty()) {
                if (!writeFile(output, body.data(), body.size())) {
                    error = "无法写入下载文件";
                    return false;
                }
                progress(body.size());
            }
            while (!length || downloaded < contentLength) {
                const int count = readTls(socket.ssl, buffer.data(), buffer.size());
                if (count < 0) {
                    error = "下载过程中连接中断";
                    return false;
                }
                if (count == 0) break;
                if (!writeFile(output, buffer.data(), count)) {
                    error = "无法写入下载文件";
                    return false;
                }
                progress(static_cast<std::size_t>(count));
            }
            if (length && downloaded != contentLength) {
                error = "下载文件大小不匹配";
                return false;
            }
            return true;
        }

        std::string pending = std::move(body);
        std::uint64_t chunkRemaining = 0;
        bool readingData = false;
        bool complete = false;
        for (;;) {
            if (!readingData) {
                const std::size_t end = pending.find("\r\n");
                if (end == std::string::npos) {
                    if (pending.size() > kMaximumHeaderSize) {
                        error = "分块响应头过大";
                        return false;
                    }
                    const int count =
                        readTls(socket.ssl, buffer.data(), buffer.size());
                    if (count <= 0) {
                        error = "分块下载数据不完整";
                        return false;
                    }
                    pending.append(buffer.data(), count);
                    continue;
                }
                const std::string sizeText = pending.substr(0, end);
                const auto chunkSize = parseUnsigned(sizeText, 16);
                if (!chunkSize) {
                    error = "分块下载长度无效";
                    return false;
                }
                chunkRemaining = *chunkSize;
                pending.erase(0, end + 2);
                if (chunkRemaining == 0) {
                    complete = true;
                    break;
                }
                readingData = true;
            }
            if (!pending.empty()) {
                const std::size_t count = static_cast<std::size_t>(
                    std::min<std::uint64_t>(chunkRemaining, pending.size()));
                if (!writeFile(output, pending.data(), count)) {
                    error = "无法写入下载文件";
                    return false;
                }
                progress(count);
                pending.erase(0, count);
                chunkRemaining -= count;
                if (chunkRemaining == 0) {
                    if (pending.size() < 2) {
                        const int received =
                            readTls(socket.ssl, buffer.data(), buffer.size());
                        if (received <= 0) {
                            error = "分块下载缺少结束符";
                            return false;
                        }
                        pending.append(buffer.data(), received);
                    }
                    if (pending.size() < 2
                        || pending[0] != '\r' || pending[1] != '\n') {
                        error = "分块下载格式错误";
                        return false;
                    }
                    pending.erase(0, 2);
                    readingData = false;
                }
                continue;
            }
            const int count = readTls(socket.ssl, buffer.data(), buffer.size());
            if (count <= 0) {
                error = "分块下载数据不完整";
                return false;
            }
            pending.append(buffer.data(), count);
        }
        if (!complete) return false;
        return true;
    }
    error = "下载重定向次数过多";
    return false;
}

void FileDownloader::run()
{
    // OpenSSL may attempt a final write after a cancellation interrupts its socket.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] {
                return stopping_ || !requests_.empty();
            });
            if (stopping_) return;
            request = std::move(requests_.front());
            requests_.pop_front();
            auto found = entries_.find(request.id);
            if (found == entries_.end()) continue;
            found->second.state = State::Downloading;
            found->second.started = Clock::now();
            found->second.lastNotify = Clock::now();
        }
        notify();

        std::error_code directoryError;
        const auto directory = downloadDirectory();
        std::filesystem::create_directories(directory, directoryError);
        std::string fileName = sanitizeFileName(request.fileName);
        std::filesystem::path destination = directory / fileName;
        std::string partial = (directory / ".qq-part-XXXXXX").string();
        const int output = directoryError ? -1 : ::mkostemp(partial.data(), O_CLOEXEC);
        std::uint64_t downloaded = 0;
        std::uint64_t total = request.sizeHint;
        std::string error;
        bool success = false;
        if (output < 0) {
            error = directoryError ? "无法创建下载目录" : "无法创建下载文件";
        } else {
            try {
                success = download(request, output, downloaded, total, error);
            } catch (const std::exception &exception) {
                error = std::string("下载失败：") + exception.what();
            }
            if (::close(output) != 0 && success) {
                success = false;
                error = "下载文件关闭失败";
            }
            if (success && total && downloaded != total) {
                success = false;
                error = "下载文件大小不匹配";
            }
        }
        {
            const std::lock_guard lock(mutex_);
            auto &entry = entries_.at(request.id);
            const bool cancelled = entry.state == State::Cancelling;
            if (success && !cancelled) {
                // Publish atomically, without a check-then-rename race across processes.
                const auto stem = destination.stem().string();
                const auto extension = destination.extension().string();
                success = false;
                for (int n = 0; n < 10000; ++n) {
                    if (n) destination = directory / (stem + " (" + std::to_string(n) + ")" + extension);
                    if (::renameat2(AT_FDCWD, partial.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE) == 0) {
                        success = true;
                        entry.path = destination.string();
                        break;
                    }
                    if (errno != EEXIST) break;
                }
                if (!success) error = "无法保存下载文件";
            }
            if (output >= 0 && (!success || cancelled)) ::unlink(partial.c_str());
            entry.bytes = downloaded;
            entry.total = total;
            entry.error = cancelled ? "" : error;
            entry.state = cancelled ? State::Cancelled : success ? State::Completed : State::Failed;
        }
        notify();
    }
}

} // namespace qq::ui
