#include "gif_image.h"

#include <algorithm>
#include <cstring>
#include <limits>

// giflib is a small in-process decoding library. The project does not depend
// on its development headers, so keep the stable public ABI declarations here.
extern "C" {
using GifByteType = unsigned char;
using GifWord = int;

struct GifColorType
{
    GifByteType Red;
    GifByteType Green;
    GifByteType Blue;
};

struct ColorMapObject
{
    int ColorCount;
    int BitsPerPixel;
    bool SortFlag;
    GifColorType *Colors;
};

struct GifImageDesc
{
    GifWord Left;
    GifWord Top;
    GifWord Width;
    GifWord Height;
    bool Interlace;
    ColorMapObject *ColorMap;
};

struct ExtensionBlock
{
    int ByteCount;
    GifByteType *Bytes;
    int Function;
};

struct SavedImage
{
    GifImageDesc ImageDesc;
    GifByteType *RasterBits;
    int ExtensionBlockCount;
    ExtensionBlock *ExtensionBlocks;
};

struct GifFileType
{
    GifWord SWidth;
    GifWord SHeight;
    GifWord SColorResolution;
    GifWord SBackGroundColor;
    GifByteType AspectByte;
    ColorMapObject *SColorMap;
    int ImageCount;
    GifImageDesc Image;
    SavedImage *SavedImages;
    int ExtensionBlockCount;
    ExtensionBlock *ExtensionBlocks;
    int Error;
    void *UserData;
    void *Private;
};

struct GraphicsControlBlock
{
    int DisposalMode;
    bool UserInputFlag;
    int DelayTime;
    int TransparentColor;
};

using InputFunc = int (*)(GifFileType *, GifByteType *, int);

GifFileType *DGifOpen(void *userData, InputFunc readFunction, int *error);
int DGifSlurp(GifFileType *gifFile);
int DGifCloseFile(GifFileType *gifFile, int *error);
int DGifSavedExtensionToGCB(GifFileType *gifFile, int imageIndex,
                            GraphicsControlBlock *control);
}

namespace qq::ui {
namespace {
constexpr int kMaxDimension = 4096;
constexpr int kMaxFrames = 240;
constexpr std::size_t kMaxFrameBytes = 32 * 1024 * 1024;

struct MemoryReader
{
    const std::uint8_t *data = nullptr;
    std::size_t size = 0;
    std::size_t offset = 0;
};

int readMemory(GifFileType *file, GifByteType *destination, int count)
{
    auto *reader = static_cast<MemoryReader *>(file->UserData);
    if (!reader || count <= 0) return 0;
    const std::size_t available = reader->size - reader->offset;
    const std::size_t length =
        std::min<std::size_t>(available, static_cast<std::size_t>(count));
    if (length == 0) return 0;
    std::memcpy(destination, reader->data + reader->offset, length);
    reader->offset += length;
    return static_cast<int>(length);
}

std::vector<std::uint32_t> scaleFrame(
    const std::vector<std::uint32_t> &source, int sourceWidth,
    int sourceHeight, int width, int height)
{
    if (sourceWidth == width && sourceHeight == height) return source;
    std::vector<std::uint32_t> result(
        static_cast<std::size_t>(width) * height);
    for (int y = 0; y < height; ++y) {
        const int sourceY = y * sourceHeight / height;
        for (int x = 0; x < width; ++x) {
            const int sourceX = x * sourceWidth / width;
            result[static_cast<std::size_t>(y) * width + x] =
                source[static_cast<std::size_t>(sourceY) * sourceWidth + sourceX];
        }
    }
    return result;
}

void clearRect(std::vector<std::uint32_t> &canvas, int canvasWidth,
               int canvasHeight, const GifImageDesc &rect)
{
    const int left = std::clamp(rect.Left, 0, canvasWidth);
    const int top = std::clamp(rect.Top, 0, canvasHeight);
    const int right = std::clamp(rect.Left + rect.Width, 0, canvasWidth);
    const int bottom = std::clamp(rect.Top + rect.Height, 0, canvasHeight);
    for (int y = top; y < bottom; ++y) {
        std::fill(canvas.begin() + static_cast<std::size_t>(y) * canvasWidth + left,
                  canvas.begin() + static_cast<std::size_t>(y) * canvasWidth + right,
                  0U);
    }
}

bool signature(const std::vector<std::uint8_t> &bytes)
{
    return bytes.size() >= 6
        && ((std::memcmp(bytes.data(), "GIF87a", 6) == 0)
            || (std::memcmp(bytes.data(), "GIF89a", 6) == 0));
}
} // namespace

bool isGif(const std::vector<std::uint8_t> &bytes)
{
    return signature(bytes);
}

std::optional<GifImage> decodeGif(const std::vector<std::uint8_t> &bytes,
                                  int maximumWidth, int maximumHeight)
{
    if (!signature(bytes)) return std::nullopt;
    MemoryReader reader{bytes.data(), bytes.size(), 0};
    int error = 0;
    GifFileType *file = DGifOpen(&reader, readMemory, &error);
    if (!file) return std::nullopt;
    const auto close = [&] {
        int closeError = 0;
        DGifCloseFile(file, &closeError);
    };
    if (DGifSlurp(file) != 1 || file->ImageCount <= 0 || file->SWidth <= 0
        || file->SHeight <= 0 || file->SWidth > kMaxDimension
        || file->SHeight > kMaxDimension) {
        close();
        return std::nullopt;
    }

    const int sourceWidth = file->SWidth;
    const int sourceHeight = file->SHeight;
    const std::uint64_t sourcePixels =
        static_cast<std::uint64_t>(sourceWidth) * sourceHeight;
    if (sourcePixels == 0 || sourcePixels > 16ULL * 1024 * 1024) {
        close();
        return std::nullopt;
    }

    maximumWidth = maximumWidth > 0 ? maximumWidth : sourceWidth;
    maximumHeight = maximumHeight > 0 ? maximumHeight : sourceHeight;
    const double scale = std::min({
        1.0,
        static_cast<double>(maximumWidth) / sourceWidth,
        static_cast<double>(maximumHeight) / sourceHeight,
    });
    const int width = std::max(1, static_cast<int>(sourceWidth * scale));
    const int height = std::max(1, static_cast<int>(sourceHeight * scale));
    const std::size_t frameBytes =
        static_cast<std::size_t>(width) * height * sizeof(std::uint32_t);
    const int frameLimit = std::max(
        1, std::min(kMaxFrames, static_cast<int>(kMaxFrameBytes / frameBytes)));
    const int frameCount = std::min(file->ImageCount, frameLimit);

    GifImage result;
    result.width = width;
    result.height = height;
    result.frames.reserve(static_cast<std::size_t>(frameCount));
    std::vector<std::uint32_t> canvas(
        static_cast<std::size_t>(sourceWidth) * sourceHeight, 0U);
    std::vector<std::uint32_t> beforeFrame;
    GifWord previousTop = 0;
    GifWord previousLeft = 0;
    GifWord previousWidth = 0;
    GifWord previousHeight = 0;
    int previousDisposal = 0;

    for (int index = 0; index < frameCount; ++index) {
        if (index > 0) {
            if (previousDisposal == 2) {
                GifImageDesc previous{
                    previousLeft, previousTop, previousWidth, previousHeight,
                    false, nullptr};
                clearRect(canvas, sourceWidth, sourceHeight, previous);
            } else if (previousDisposal == 3 && !beforeFrame.empty()) {
                canvas = beforeFrame;
            }
        }
        beforeFrame = canvas;

        const SavedImage &saved = file->SavedImages[index];
        const GifImageDesc &description = saved.ImageDesc;
        const ColorMapObject *colors =
            description.ColorMap ? description.ColorMap : file->SColorMap;
        if (!colors || colors->ColorCount <= 0 || description.Width <= 0
            || description.Height <= 0 || !saved.RasterBits) {
            continue;
        }

        GraphicsControlBlock control{};
        const bool hasControl =
            DGifSavedExtensionToGCB(file, index, &control) == 1;
        const int transparent =
            hasControl ? control.TransparentColor : -1;
        int sourceRow = 0;
        const auto drawRow = [&](int targetY) {
            if (targetY < 0 || targetY >= sourceHeight) {
                ++sourceRow;
                return;
            }
            for (int x = 0; x < description.Width; ++x) {
                const int targetX = description.Left + x;
                if (targetX < 0 || targetX >= sourceWidth) continue;
                const std::uint8_t paletteIndex =
                    saved.RasterBits[static_cast<std::size_t>(sourceRow)
                                         * description.Width + x];
                if (paletteIndex == transparent
                    || paletteIndex >= colors->ColorCount) continue;
                const GifColorType color = colors->Colors[paletteIndex];
                canvas[static_cast<std::size_t>(targetY) * sourceWidth + targetX] =
                    (0xffU << 24) | (static_cast<std::uint32_t>(color.Red) << 16)
                    | (static_cast<std::uint32_t>(color.Green) << 8)
                    | color.Blue;
            }
            ++sourceRow;
        };

        if (description.Interlace) {
            constexpr int starts[] = {0, 4, 2, 1};
            constexpr int steps[] = {8, 8, 4, 2};
            for (int pass = 0; pass < 4; ++pass) {
                for (int y = starts[pass]; y < description.Height; y += steps[pass]) {
                    drawRow(description.Top + y);
                }
            }
        } else {
            for (int y = 0; y < description.Height; ++y) {
                drawRow(description.Top + y);
            }
        }

        GifFrame frame;
        frame.pixels = scaleFrame(canvas, sourceWidth, sourceHeight, width, height);
        frame.delayMs = hasControl && control.DelayTime > 0
            ? std::clamp(control.DelayTime * 10, 20, 2000)
            : 100;
        result.frames.push_back(std::move(frame));

        previousDisposal = hasControl ? control.DisposalMode : 0;
        previousLeft = description.Left;
        previousTop = description.Top;
        previousWidth = description.Width;
        previousHeight = description.Height;
    }
    close();
    if (result.frames.empty()) return std::nullopt;
    return result;
}

} // namespace qq::ui
