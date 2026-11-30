#ifndef PARSER_H_
#define PARSER_H_
#include <cstdint>
#include <string>

namespace CLI {
enum class Operation { Empty, Insert, Get, Update, Delete, Scan, Checkpoint, Help, Quit };
struct Command {
  Operation operation = Operation::Empty;
  uint64_t key = 0, upper = 0, limit = 0;
  std::string value;
};
Command Parse(const std::string& line);
}
#endif
