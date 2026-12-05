#pragma once

#include <cstdint>
#include <string>

namespace dps
{
// 0 means the weapon was not known when the row was recorded.
std::wstring historyWeaponPair(std::uint8_t first, std::uint8_t second);
std::string historyWeaponPairUtf8(std::uint8_t first, std::uint8_t second);
}
