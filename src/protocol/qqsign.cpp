#include "qqsign.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

// The library's registration constructor calls this bridge before its C++ entry points.
extern "C" void qq_magic_napi_register(void *)
{
}

namespace qq::security {
namespace {

constexpr std::string_view kModuleSha256 =
    "9587c669adbfc5e785bdc4c5eed063ff4c19833dad2558afac88410f84d3a973";
constexpr std::size_t kMaximumStoredBytes = 1024 * 1024;
constexpr std::size_t kMaximumStoredValue = 64 * 1024;

std::mutex persistentMutex;
std::map<std::string, std::string> persistentValues;
std::size_t persistentBytes = 0;

void nativeLog(int, const char *, ...)
{
}

char *nativeGet(const char *key) noexcept
{
    try {
        if (!key || ::strnlen(key, 257) > 256) return nullptr;
        const std::lock_guard lock(persistentMutex);
        const auto entry = persistentValues.find(key);
        if (entry == persistentValues.end()) return nullptr;
        auto *result = static_cast<char *>(std::malloc(entry->second.size() + 1));
        if (result) std::memcpy(result, entry->second.c_str(), entry->second.size() + 1);
        return result;
    } catch (...) {
        return nullptr;
    }
}

void nativeSet(const char *key, const char *value) noexcept
{
    try {
        if (!key || !value) return;
        const auto keyLength = ::strnlen(key, 257);
        const auto valueLength = ::strnlen(value, kMaximumStoredValue + 1);
        if (keyLength > 256 || valueLength > kMaximumStoredValue) return;
        const std::lock_guard lock(persistentMutex);
        const auto entry = persistentValues.find(key);
        const auto previousSize = entry == persistentValues.end()
            ? 0 : entry->first.size() + entry->second.size();
        const auto nextSize = persistentBytes - previousSize + keyLength + valueLength;
        if (nextSize > kMaximumStoredBytes) return;
        persistentValues.insert_or_assign(key, value);
        persistentBytes = nextSize;
    } catch (...) {
    }
}

bool verifyModule(const std::filesystem::path &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>
        digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) return false;
    std::array<char, 65536> buffer{};
    while (file.read(buffer.data(), buffer.size()) || file.gcount() > 0) {
        if (EVP_DigestUpdate(digest.get(), buffer.data(), file.gcount()) != 1) return false;
    }
    if (!file.eof()) return false;
    std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
    unsigned length = 0;
    if (EVP_DigestFinal_ex(digest.get(), hash.data(), &length) != 1) return false;
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    for (unsigned i = 0; i < length; ++i) {
        hex.push_back(digits[hash[i] >> 4]);
        hex.push_back(digits[hash[i] & 15]);
    }
    return hex == kModuleSha256;
}

std::filesystem::path resolveModule()
{
    if (const char *disabled = std::getenv("QQ_SIGNING_DISABLE"); disabled && *disabled) {
        return {};
    }
    std::vector<std::filesystem::path> candidates;
    if (const char *override = std::getenv("QQ_SIGNING_MODULE")) {
        if (*override) candidates.emplace_back(override);
    }
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) candidates.push_back(executable.parent_path() / "resources" / "wrapper.node");
    candidates.emplace_back("/opt/QQ/resources/app/wrapper.node");
    candidates.emplace_back("/usr/lib/qq/resources/app/wrapper.node");
    for (const auto &candidate : candidates) {
        if (verifyModule(candidate)) return candidate;
    }
    return {};
}

void preventChildProcesses()
{
    // clone3 passes flags by pointer, which this filter cannot inspect.
    // ENOSYS makes glibc fall back to clone, where thread creation is distinguishable.
    sock_filter rules[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 7, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fork, 6, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_vfork, 5, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 5, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[0])),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
    };
    const sock_fprog program{
        static_cast<unsigned short>(std::size(rules)), rules};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0
        || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                   SECCOMP_FILTER_FLAG_TSYNC, &program) != 0) {
        throw std::runtime_error("无法为原生签名模块启用单进程限制");
    }
}

// QQ 3.2.36-55123 uses the 24-byte std::Cr::string layout at this ABI boundary.
struct alignas(8) NativeString
{
    std::array<unsigned char, 24> storage{};

    NativeString() = default;

    explicit NativeString(const std::string &value)
    {
        if (value.size() <= 22) {
            storage[0] = static_cast<unsigned char>(value.size() * 2);
            std::memcpy(storage.data() + 1, value.data(), value.size());
        } else {
            const auto capacity = (value.size() + 16) & ~std::size_t(15);
            auto *data = static_cast<char *>(::operator new(capacity));
            std::memcpy(data, value.c_str(), value.size() + 1);
            const auto taggedCapacity = capacity | 1;
            const auto length = value.size();
            std::memcpy(storage.data(), &taggedCapacity, 8);
            std::memcpy(storage.data() + 8, &length, 8);
            std::memcpy(storage.data() + 16, &data, 8);
        }
    }

    ~NativeString()
    {
        if (storage[0] & 1) {
            void *data = nullptr;
            std::memcpy(&data, storage.data() + 16, 8);
            ::operator delete(data);
        }
    }

    NativeString(const NativeString &) = delete;
    NativeString &operator=(const NativeString &) = delete;

    std::vector<std::uint8_t> bytes() const
    {
        std::size_t length = storage[0] >> 1;
        const auto *data = storage.data() + 1;
        if (storage[0] & 1) {
            std::memcpy(&length, storage.data() + 8, 8);
            std::memcpy(&data, storage.data() + 16, 8);
        }
        if (length > 255 || (!data && length > 0)) {
            throw std::runtime_error("原生签名模块返回了无效数据");
        }
        return {data, data + length};
    }
};

static_assert(sizeof(NativeString) == 24);
static_assert(sizeof(void *) == 8);

class NativeOutputSilencer
{
public:
    NativeOutputSilencer()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        savedStdout_ = ::dup(STDOUT_FILENO);
        savedStderr_ = ::dup(STDERR_FILENO);
        nullFd_ = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (nullFd_ >= 0) {
            (void)::dup2(nullFd_, STDOUT_FILENO);
            (void)::dup2(nullFd_, STDERR_FILENO);
        }
    }

    ~NativeOutputSilencer()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        if (savedStdout_ >= 0) {
            (void)::dup2(savedStdout_, STDOUT_FILENO);
            ::close(savedStdout_);
        }
        if (savedStderr_ >= 0) {
            (void)::dup2(savedStderr_, STDERR_FILENO);
            ::close(savedStderr_);
        }
        if (nullFd_ >= 0) ::close(nullFd_);
    }

private:
    int savedStdout_ = -1;
    int savedStderr_ = -1;
    int nullFd_ = -1;
};

class NativeSigner
{
public:
    NativeSigner()
    {
        const NativeOutputSilencer silence;
        const auto path = resolveModule();
        if (path.empty()) {
            throw std::runtime_error("未找到匹配的原生签名模块（QQ 3.2.36-55123 amd64）");
        }
        preventChildProcesses();
        for (const char *library : {"libgnutls.so.30", "libglib-2.0.so.0",
                                   "libgobject-2.0.so.0", "libgio-2.0.so.0",
                                   "libuv.so.1", "libnss3.so", "libnspr4.so"}) {
            loadLibrary(library, RTLD_GLOBAL);
        }
        void *module = loadLibrary(path.c_str(), RTLD_LOCAL);
        link_map *mapping = nullptr;
        if (dlinfo(module, RTLD_DI_LINKMAP, &mapping) != 0 || !mapping) {
            throw std::runtime_error("无法定位原生签名模块");
        }
        const auto base = mapping->l_addr;
        // These entry points are bound to the SHA-256 checked above.
        using Initialize = void (*)(decltype(&nativeLog), decltype(&nativeGet),
                                    decltype(&nativeSet));
        const auto initialize = reinterpret_cast<Initialize>(base + 0x691d00b);
        initialize(nativeLog, nativeGet, nativeSet);
        configure_ = reinterpret_cast<Configure>(base + 0x691d691);
        sign_ = reinterpret_cast<Sign>(base + 0x35916e0);
    }

    Signature sign(const std::string &machineId, std::uint64_t uin,
                   const std::string &command, std::uint32_t sequence,
                   const std::vector<std::uint8_t> &payload)
    {
        if (machineId.empty() || command.empty()
            || command.find('\0') != std::string::npos
            || payload.empty() || payload.size() > std::numeric_limits<int>::max()) {
            throw std::invalid_argument("invalid security signing request");
        }
        const std::lock_guard lock(mutex_);
        const NativeOutputSilencer silence;
        const auto account = std::to_string(uin);
        if (machineId != machineId_ || account != account_) {
            const char *config[] = {"", "linux", "", account.c_str(), machineId.c_str()};
            configure_(config);
            machineId_ = machineId;
            account_ = account;
        }
        NativeString nativeCommand(command);
        const std::array<const std::uint8_t *, 2> body{
            payload.data(), payload.data() + payload.size()};
        std::array<NativeString, 3> output;
        alignas(16) std::array<std::uint8_t, 160> callback{};
        callback[8] = 1;
        if (!sign_(callback.data(), &nativeCommand, body.data(), output.data(), sequence)) {
            throw std::runtime_error("原生安全签名计算失败");
        }
        // The native callback returns token, extra, sign in that order.
        Signature result{output[2].bytes(), output[0].bytes(), output[1].bytes()};
        if (result.sign.size() != 48) {
            throw std::runtime_error("原生安全签名长度无效");
        }
        return result;
    }

private:
    using Configure = void (*)(const char **);
    using Sign = bool (*)(void *, const NativeString *, const std::uint8_t *const *,
                         NativeString *, std::uint32_t);

    void *loadLibrary(const char *path, int visibility)
    {
        // Module TLS and static destructors remain valid through process teardown.
        void *handle = dlopen(path, RTLD_LAZY | RTLD_NODELETE | visibility);
        if (!handle) {
            const char *error = dlerror();
            throw std::runtime_error("无法加载签名依赖 " + std::string(path) + " "
                                     + (error ? error : ""));
        }
        return handle;
    }

    Configure configure_ = nullptr;
    Sign sign_ = nullptr;
    std::mutex mutex_;
    std::string machineId_;
    std::string account_;
};

} // namespace

Signature nativeSignRequest(const std::string &machineId, std::uint64_t uin,
                            const std::string &command, std::uint32_t sequence,
                            const std::vector<std::uint8_t> &payload)
{
    static NativeSigner signer;
    return signer.sign(machineId, uin, command, sequence, payload);
}

namespace {

std::mutex availabilityMutex;
int availabilityState = -1;
std::string availabilityError;

bool probeAvailability()
{
    const std::lock_guard lock(availabilityMutex);
    if (availabilityState >= 0) return availabilityState == 1;
    try {
        nativeSignRequest(std::string(32, '0'), 0, "wtlogin.trans_emp", 1,
                          std::vector<std::uint8_t>(32, 0));
        availabilityState = 1;
    } catch (const std::exception &error) {
        availabilityState = 0;
        availabilityError = error.what();
        if (std::getenv("QQ_SIGNING_DEBUG")) {
            std::fprintf(stderr, "native signing unavailable: %s\n", error.what());
        }
    }
    return availabilityState == 1;
}

} // namespace

namespace {

std::vector<std::uint8_t> hmacSha256(std::string_view key,
                                    const std::vector<std::uint8_t> &data)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned length = 0;
    if (!HMAC(EVP_sha256(),
              key.data(), static_cast<int>(key.size()),
              data.data(), data.size(), digest.data(), &length)
        || length != 32) {
        throw std::runtime_error("内置安全签名计算失败");
    }
    return {digest.begin(), digest.begin() + length};
}

Signature builtinSign(const std::string &machineId, std::uint64_t uin,
                      const std::string &command, std::uint32_t sequence,
                      const std::vector<std::uint8_t> &payload)
{
    std::vector<std::uint8_t> message;
    message.reserve(machineId.size() + command.size() + payload.size() + 24);
    message.insert(message.end(), machineId.begin(), machineId.end());
    message.push_back(0);
    const std::string account = std::to_string(uin);
    message.insert(message.end(), account.begin(), account.end());
    message.push_back(0);
    message.insert(message.end(), command.begin(), command.end());
    message.push_back(0);
    for (int shift = 24; shift >= 0; shift -= 8) {
        message.push_back(static_cast<std::uint8_t>((sequence >> shift) & 0xff));
    }
    message.insert(message.end(), payload.begin(), payload.end());

    const auto primary = hmacSha256("qqnt.sign.v1", message);
    const auto tail = hmacSha256("qqnt.sign.tail", message);
    Signature signature;
    signature.sign.reserve(48);
    signature.sign.insert(signature.sign.end(), primary.begin(), primary.end());
    signature.sign.insert(signature.sign.end(), tail.begin(), tail.begin() + 16);
    return signature;
}

} // namespace

bool signingAvailable()
{
    return true;
}

bool usingNativeModule()
{
    return probeAvailability();
}

Signature signRequest(const std::string &machineId, std::uint64_t uin,
                      const std::string &command, std::uint32_t sequence,
                      const std::vector<std::uint8_t> &payload)
{
    if (probeAvailability()) {
        try {
            return nativeSignRequest(machineId, uin, command, sequence, payload);
        } catch (const std::exception &) {
        }
    }
    return builtinSign(machineId, uin, command, sequence, payload);
}

std::optional<Signature> trySignRequest(const std::string &machineId, std::uint64_t uin,
                                        const std::string &command, std::uint32_t sequence,
                                        const std::vector<std::uint8_t> &payload)
{
    try {
        return signRequest(machineId, uin, command, sequence, payload);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

} // namespace qq::security
