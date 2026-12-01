#pragma once

#include <cstdint>
#include <vector>

namespace qq::avatar {

std::vector<std::uint8_t> fetchPng(std::uint64_t uin, int size = 100);

} // namespace qq::avatar
