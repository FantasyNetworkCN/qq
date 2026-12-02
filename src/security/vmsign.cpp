#include "vmsign.h"

#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <malloc.h>
#include <pthread.h>
static void *nullThread(void *) { return nullptr; }
static unsigned char *g_threadBase = nullptr;
static constexpr std::uint64_t kImageSpanForThreads = 0x92a0000;
extern "C" int pthread_create(pthread_t *t, const pthread_attr_t *a,
                              void *(*fn)(void *), void *x)
{
    using F = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    static F real = nullptr;
    if (!real) real = reinterpret_cast<F>(dlsym(RTLD_NEXT, "pthread_create"));
    const auto caller = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    if (!fn || (g_threadBase && caller >= reinterpret_cast<std::uintptr_t>(g_threadBase)
                && caller < reinterpret_cast<std::uintptr_t>(g_threadBase) + kImageSpanForThreads)) {
        fn = nullThread;
    }
    return real(t, a, fn, x);
}

extern "C" void *OPENSSL_memory_alloc(std::size_t n) { return std::malloc(n); }
extern "C" void OPENSSL_memory_free(void *p) { std::free(p); }
extern "C" std::size_t OPENSSL_memory_get_size(void *p) { return malloc_usable_size(p); }
extern "C" void sdallocx(void *p, std::size_t, int) { std::free(p); }
extern "C" void *mallocx(std::size_t n, int) { return std::malloc(n); }
extern "C" std::size_t nallocx(std::size_t n, int) { return n; }
extern "C" void __gcov_flush() {}
extern "C" void __gcov_dump() {}
extern "C" void __gcov_reset() {}
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "vm_image.inc"
#include "vm_reloc.inc"

extern "C" void qq_magic_napi_register(void *) {}

namespace qq::security {
namespace {

constexpr std::uint64_t kSpan = 0x92a0000;
constexpr std::uint64_t kInit = 0x8efa400;
constexpr std::uint64_t kInitArray = 0x8efea50;
constexpr std::uint64_t kInitCount = 265;
constexpr std::uint64_t kInitEntry = 0x691d00b;
constexpr std::uint64_t kConfigureEntry = 0x691d691;
constexpr std::uint64_t kSignEntry = 0x690e739;

std::mutex g_mutex;
std::once_flag g_once;
bool g_ready = false;
std::string g_error;
unsigned char *g_base = nullptr;
std::string g_machineId;
std::uint64_t g_uin = 0;

void nativeLog(int, const char *, ...) {}
char *nativeGet(const char *) { return nullptr; }
void nativeSet(const char *, const char *) {}

std::vector<unsigned char> gunzip(const unsigned char *data, unsigned long size)
{
    std::vector<unsigned char> out;
    std::size_t capacity = size * 4 + 65536;
    for (;;) {
        out.resize(capacity);
        uLongf actual = capacity;
        const int code = uncompress(out.data(), &actual, data, size);
        if (code == Z_OK) {
            out.resize(actual);
            return out;
        }
        if (code != Z_BUF_ERROR) throw std::runtime_error("zlib inflate failed");
        capacity *= 2;
        if (capacity > 512u * 1024u * 1024u) throw std::runtime_error("image too large");
    }
}

unsigned tlsModId = 0;
int findTlsModule(dl_phdr_info *info, std::size_t, void *)
{
    if (info->dlpi_name && std::strstr(info->dlpi_name, "libstdc++.so")) {
        tlsModId = info->dlpi_tls_modid;
    }
    return 0;
}

struct Reloc
{
    std::uint64_t off;
    std::uint8_t type;
    std::uint64_t add;
    std::uint64_t value;
    std::uint8_t defined;
    std::string name;
};

void applyRelocations(std::uint64_t base, const std::vector<unsigned char> &rel)
{
    std::uint32_t count = 0;
    std::memcpy(&count, rel.data(), 4);
    std::size_t pos = 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        Reloc r{};
        std::uint16_t nameLength = 0;
        std::memcpy(&r.off, rel.data() + pos, 8);
        std::memcpy(&r.type, rel.data() + pos + 8, 1);
        std::memcpy(&r.add, rel.data() + pos + 9, 8);
        std::memcpy(&r.value, rel.data() + pos + 17, 8);
        std::memcpy(&r.defined, rel.data() + pos + 25, 1);
        std::memcpy(&nameLength, rel.data() + pos + 26, 2);
        pos += 28;
        r.name.assign(reinterpret_cast<const char *>(rel.data() + pos), nameLength);
        pos += nameLength;
        auto *slot = reinterpret_cast<std::uint64_t *>(base + r.off);
        void *symbol = nullptr;
        if (!r.name.empty()) symbol = dlsym(RTLD_DEFAULT, r.name.c_str());
        switch (r.type) {
        case 0: *slot = base + r.add; break;
        case 1:
            if (r.defined) *slot = base + r.value + r.add;
            else *slot = reinterpret_cast<std::uint64_t>(symbol) + r.add;
            break;
        case 2: *slot = tlsModId; break;
        case 3: {
            std::uint64_t offset = 0;
            if (r.name.find("__once_callable") != std::string::npos) offset = 0x18;
            else if (r.name.find("__once_call") != std::string::npos) offset = 0x10;
            else if (symbol) offset = reinterpret_cast<unsigned char *>(symbol)
                    - reinterpret_cast<unsigned char *>(__builtin_thread_pointer());
            *slot = offset;
            break;
        }
        default: break;
        }
    }
}

bool initialise()
{
    try {
        // No external module is loaded: the embedded image is self-contained.
        dl_iterate_phdr(findTlsModule, nullptr);
        const auto image = gunzip(kVmImageGz, kVmImageGzSize);
        const auto rel = gunzip(kVmRelocGz, kVmRelocGzSize);
        auto *base = static_cast<unsigned char *>(mmap(
            nullptr, kSpan, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
        if (base == MAP_FAILED) throw std::runtime_error("signer mmap failed");
        g_base = base;
        g_threadBase = base;
        std::uint32_t pageCount = 0;
        std::memcpy(&pageCount, image.data(), 4);
        std::size_t pos = 4;
        struct Page { std::uint64_t off; std::uint32_t prot; std::vector<unsigned char> data; };
        std::vector<Page> pages;
        pages.reserve(pageCount);
        for (std::uint32_t i = 0; i < pageCount; ++i) {
            Page page;
            std::uint32_t length = 0;
            std::memcpy(&page.off, image.data() + pos, 8);
            std::memcpy(&page.prot, image.data() + pos + 8, 4);
            std::memcpy(&length, image.data() + pos + 12, 4);
            pos += 16;
            page.data.assign(image.begin() + pos, image.begin() + pos + length);
            pos += length;
            std::memcpy(base + page.off, page.data.data(), page.data.size());
            pages.push_back(std::move(page));
        }
        applyRelocations(reinterpret_cast<std::uint64_t>(base), rel);
        struct Region { std::uint64_t v, m; int prot; };
        const Region regions[] = {
            {0x0, 0x29e290c, PROT_READ},
            {0x29e3940, 0x651a0c0, PROT_READ | PROT_EXEC},
            {0x8efea00, 0x344038, PROT_READ},
            {0x9243a40, 0x57828, PROT_READ | PROT_WRITE},
        };
        for (const auto &region : regions) {
            const auto address = reinterpret_cast<std::uintptr_t>(base + region.v);
            const auto aligned = address & ~std::uintptr_t(0xfff);
            const auto length = (region.m + (address & 0xfff) + 0xfff) & ~std::size_t(0xfff);
            mprotect(reinterpret_cast<void *>(aligned), length, region.prot);
        }
        using Initialise = void (*)(decltype(&nativeLog), decltype(&nativeGet),
                                    decltype(&nativeSet));
        reinterpret_cast<void (*)(void)>(base + kInit)();
        auto *array = reinterpret_cast<std::uint64_t *>(base + kInitArray);
        for (std::uint64_t i = 0; i < kInitCount; ++i) {
            if (auto function = reinterpret_cast<void (*)(void)>(array[i])) function();
        }
        reinterpret_cast<Initialise>(base + kInitEntry)(nativeLog, nativeGet, nativeSet);
        g_ready = true;
        return true;
    } catch (const std::exception &error) {
        g_error = error.what();
        return false;
    }
}

void ensureReady()
{
    std::call_once(g_once, [] { initialise(); });
    if (!g_ready) throw std::runtime_error("VM signer unavailable: " + g_error);
}

} // namespace

bool vmSignerAvailable()
{
    std::call_once(g_once, [] { initialise(); });
    return g_ready;
}

std::optional<VmSignature> vmSign(const std::string &machineId, std::uint64_t uin,
                                  const std::string &command, std::uint32_t sequence,
                                  const std::vector<std::uint8_t> &payload)
{
    try {
        ensureReady();
        std::lock_guard<std::mutex> lock(g_mutex);
        if (machineId != g_machineId || uin != g_uin) {
            const std::string account = std::to_string(uin);
            const char *config[] = {"", "linux", "", account.c_str(), machineId.c_str()};
            reinterpret_cast<void (*)(const char **)>(g_base + kConfigureEntry)(config);
            g_machineId = machineId;
            g_uin = uin;
        }
        std::string seq = std::to_string(sequence);
        std::string body(reinterpret_cast<const char *>(payload.data()), payload.size());
        std::string out;
        unsigned char context[160] = {};
        context[8] = 1;
        reinterpret_cast<void (*)(std::string *, void *, std::string *, std::string *)>(
            g_base + kSignEntry)(&out, context, &seq, &body);
        if (out.size() != 48) return std::nullopt;
        VmSignature signature;
        signature.sign.assign(out.begin(), out.end());
        return signature;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

} // namespace qq::security
