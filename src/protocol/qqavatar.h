#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qq::avatar {

std::vector<std::uint8_t> fetchPng(std::uint64_t uin, int size = 100);
std::vector<std::uint8_t> fetchGroupPng(std::uint64_t groupUin,
                                        int size = 100);
std::vector<std::uint8_t> fetchMediaPng(const std::string &url, bool preview = false);
std::vector<std::uint8_t> fetchVideoThumbnailPng(const std::string &url);
std::vector<std::uint8_t> fetchMediaBytes(const std::string &url,
                                          std::size_t maxBytes);

} // namespace qq::avatar
