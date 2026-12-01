#pragma once

#include <cstdint>
#include <vector>

namespace qq::avatar {

std::vector<std::uint8_t> fetchPng(std::uint64_t uin, int size = 100);
std::vector<std::uint8_t> fetchGroupPng(std::uint64_t groupUin,
                                        int size = 100);

} // namespace qq::avatar
