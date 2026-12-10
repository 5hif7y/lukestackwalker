#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lukesw {

std::string base64_encode(const uint8_t* data, size_t len);
bool base64_decode(std::string_view input, std::vector<uint8_t>& out);

} // namespace lukesw
