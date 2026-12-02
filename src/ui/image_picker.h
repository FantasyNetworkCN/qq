#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace qq::ui {

struct PickedImage
{
    std::vector<std::uint8_t> bytes;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pictureFormat = 0;
};

struct PickedFile
{
    std::string path;
    std::string name;
    std::uint64_t size = 0;
    std::optional<PickedImage> image;
};

std::vector<PickedFile> chooseFiles();
std::optional<PickedFile> fileFromUri(const std::string &uri);
std::vector<PickedFile> clipboardFiles();
std::vector<PickedImage> chooseImageFiles();
std::optional<PickedImage> imageFromUri(const std::string &uri);
std::optional<PickedImage> clipboardImage();

} // namespace qq::ui
