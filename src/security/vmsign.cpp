#include "vmsign.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <malloc.h>
#include <pthread.h>
static void *nullThread(void *) { return nullptr; }
static constexpr std::uint64_t kImageSpanForThreads = 0x92a0000;
static constexpr int kMaxImageBases = 8;
static unsigned char *g_imageBases[kMaxImageBases] = {};
static int g_imageBaseCount = 0;
static thread_local int g_imageDepth = 0;

static bool addressInImage(const void *address)
{
    if (!address) return false;
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    const int count = __atomic_load_n(&g_imageBaseCount, __ATOMIC_ACQUIRE);
    for (int i = 0; i < count; ++i) {
        const auto base = reinterpret_cast<std::uintptr_t>(g_imageBases[i]);
        if (value >= base && value < base + kImageSpanForThreads) return true;
    }
    return false;
}

// The image is not a real dlopen() module: its TLS block and GOT point into the
// host process, so any worker thread it starts runs with a broken runtime and
// dies inside the image (SIGSEGV/SIGILL). The signer is fully synchronous, so
// every thread started by image code is neutralised instead.
static bool imageOnStack()
{
    if (__atomic_load_n(&g_imageBaseCount, __ATOMIC_ACQUIRE) == 0) return false;
    void *frames[128];
    const int count = backtrace(frames, 128);
    for (int i = 0; i < count; ++i) {
        if (addressInImage(frames[i])) return true;
    }
    return false;
}

static void registerImageBase(unsigned char *base)
{
    const int slot = __atomic_load_n(&g_imageBaseCount, __ATOMIC_RELAXED);
    if (slot >= kMaxImageBases) return;
    g_imageBases[slot] = base;
    __atomic_store_n(&g_imageBaseCount, slot + 1, __ATOMIC_RELEASE);
}

extern "C" int pthread_create(pthread_t *t, const pthread_attr_t *a,
                              void *(*fn)(void *), void *x)
{
    using F = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    static F real = nullptr;
    if (!real) real = reinterpret_cast<F>(dlsym(RTLD_NEXT, "pthread_create"));
    if (!fn || g_imageDepth > 0 || imageOnStack()) fn = nullThread;
    return real(t, a, fn, x);
}

struct ImageCallGuard
{
    ImageCallGuard() { ++g_imageDepth; }
    ~ImageCallGuard() { --g_imageDepth; }
};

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
#include <cstdlib>
#include <memory>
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
std::string g_error;

// Every account identity needs a pristine copy of the image: the VM keeps a
// "already configured" state that cannot be re-pointed at another
// machineId/uin, and re-running configure() on a used image dereferences
// garbage. Images are never freed because their constructors registered exit
// handlers pointing into them.
struct Image
{
    unsigned char *base = nullptr;
    std::string machineId;
    std::uint64_t uin = 0;
};

std::vector<std::unique_ptr<Image>> g_images;
constexpr std::size_t kMaxIdentities = 6;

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
            else {
                if (!symbol && std::getenv("QQ_VMSIGN_DEBUG")) {
                    std::fprintf(stderr, "[vmsign] unresolved %s\n", r.name.c_str());
                }
                *slot = reinterpret_cast<std::uint64_t>(symbol) + r.add;
            }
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

unsigned char *mapImage()
{
    dl_iterate_phdr(findTlsModule, nullptr);
    const auto image = gunzip(kVmImageGz, kVmImageGzSize);
    const auto rel = gunzip(kVmRelocGz, kVmRelocGzSize);
    auto *base = static_cast<unsigned char *>(mmap(
        nullptr, kSpan, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (base == MAP_FAILED) throw std::runtime_error("signer mmap failed");
    std::uint32_t pageCount = 0;
    std::memcpy(&pageCount, image.data(), 4);
    std::size_t pos = 4;
    for (std::uint32_t i = 0; i < pageCount; ++i) {
        std::uint64_t off = 0;
        std::uint32_t length = 0;
        std::memcpy(&off, image.data() + pos, 8);
        std::memcpy(&length, image.data() + pos + 12, 4);
        pos += 16;
        std::memcpy(base + off, image.data() + pos, length);
        pos += length;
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
    registerImageBase(base);
    return base;
}

void startImage(unsigned char *base)
{
    ImageCallGuard guard;
    reinterpret_cast<void (*)(void)>(base + kInit)();
    auto *array = reinterpret_cast<std::uint64_t *>(base + kInitArray);
    for (std::uint64_t i = 0; i < kInitCount; ++i) {
        if (auto function = reinterpret_cast<void (*)(void)>(array[i])) function();
    }
    using Initialise = void (*)(decltype(&nativeLog), decltype(&nativeGet),
                                decltype(&nativeSet));
    reinterpret_cast<Initialise>(base + kInitEntry)(nativeLog, nativeGet, nativeSet);
}

std::unique_ptr<Image> createImage(const std::string &machineId, std::uint64_t uin)
{
    auto image = std::make_unique<Image>();
    image->machineId = machineId;
    image->uin = uin;
    image->base = mapImage();
    startImage(image->base);
    const std::string account = std::to_string(uin);
    const char *config[] = {"", "linux", "", account.c_str(), image->machineId.c_str()};
    ImageCallGuard guard;
    reinterpret_cast<void (*)(const char **)>(image->base + kConfigureEntry)(config);
    return image;
}

Image *imageFor(const std::string &machineId, std::uint64_t uin)
{
    for (auto &image : g_images) {
        if (image->machineId == machineId && image->uin == uin) return image.get();
    }
    if (g_images.size() >= kMaxIdentities) {
        throw std::runtime_error("signer identity limit reached");
    }
    g_images.push_back(createImage(machineId, uin));
    return g_images.back().get();
}

} // namespace

bool vmSignerAvailable()
{
    return kVmImageGzSize > 0 && kVmRelocGzSize > 0;
}

std::optional<VmSignature> vmSign(const std::string &machineId, std::uint64_t uin,
                                  const std::string &command, std::uint32_t sequence,
                                  const std::vector<std::uint8_t> &payload)
{
    try {
        if (machineId.empty() || command.empty() || payload.empty()) return std::nullopt;
        std::lock_guard<std::mutex> lock(g_mutex);
        // Temporary diagnostic: the debug log shows the last command that was
        // being signed if the signer ever stalls.
        if (std::getenv("QQ_PROTOCOL_DEBUG")) {
            std::fprintf(stderr, "[vmsign] enter cmd=%s uin=%llu seq=%u\n",
                         command.c_str(), static_cast<unsigned long long>(uin),
                         sequence);
            std::fflush(stderr);
        }
        Image *image = imageFor(machineId, uin);
        std::string seq = std::to_string(sequence);
        std::string body(reinterpret_cast<const char *>(payload.data()), payload.size());
        std::string out;
        unsigned char context[160] = {};
        context[8] = 1;
        {
            ImageCallGuard guard;
            reinterpret_cast<void (*)(std::string *, void *, std::string *, std::string *)>(
                image->base + kSignEntry)(&out, context, &seq, &body);
        }
        if (std::getenv("QQ_PROTOCOL_DEBUG")) {
            std::fprintf(stderr, "[vmsign] done cmd=%s len=%zu\n",
                         command.c_str(), out.size());
            std::fflush(stderr);
        }
        if (out.size() != 48) return std::nullopt;
        VmSignature signature;
        signature.sign.assign(out.begin(), out.end());
        return signature;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

} // namespace qq::security
