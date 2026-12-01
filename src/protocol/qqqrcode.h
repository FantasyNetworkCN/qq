#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qq::qrcode {

std::vector<std::uint8_t> encodePng(const std::string &text, int scale = 6);

} // namespace qq::qrcode
