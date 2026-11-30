#include "serializer.h"

#include <stdexcept>
#include <cstdint>

std::vector<std::byte> Serializer::Encode(const std::string& value) {
  if (value.size() > kMaxStringBytes) throw std::runtime_error("Value exceeds 4080 bytes");
  std::vector<std::byte> bytes(5 + value.size());
  bytes[0] = std::byte{1};
  for (size_t i = 0; i < 4; ++i)
    bytes[1 + i] = static_cast<std::byte>((value.size() >> (8 * i)) & 255);
  for (size_t i = 0; i < value.size(); ++i)
    bytes[5 + i] = static_cast<std::byte>(static_cast<unsigned char>(value[i]));
  return bytes;
}

std::string Serializer::Decode(const std::vector<std::byte>& bytes) {
  if (bytes.size() < 5 || bytes[0] != std::byte{1})
    throw std::runtime_error("Invalid string record version or header");
  uint32_t length = 0;
  for (size_t i = 0; i < 4; ++i)
    length |= std::to_integer<uint32_t>(bytes[1 + i]) << (8 * i);
  if (length > kMaxStringBytes || length != bytes.size() - 5)
    throw std::runtime_error("Invalid string record length");
  return std::string(reinterpret_cast<const char*>(bytes.data() + 5), length);
}
