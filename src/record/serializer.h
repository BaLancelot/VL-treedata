#ifndef SERIALIZER_H_
#define SERIALIZER_H_

#include <cstddef>
#include <string>
#include <vector>

// Version byte, little-endian uint32 length, then exact string bytes.
// Empty strings and embedded NUL bytes are supported.
namespace Serializer {
constexpr size_t kMaxStringBytes = 4080;
std::vector<std::byte> Encode(const std::string& value);
std::string Decode(const std::vector<std::byte>& bytes);
}
#endif
