#include "parser.h"
#include <charconv>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace {
uint64_t Number(std::istream& input) {
  std::string token;
  input >> token;
  uint64_t value = 0;
  auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
  if (token.empty() || parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size())
    throw std::runtime_error("Expected unsigned 64-bit decimal integer");
  return value;
}
}

CLI::Command CLI::Parse(const std::string& line) {
  std::istringstream input(line);
  std::string name;
  Command result;
  if (!(input >> name)) return result;
  if (name == "insert") result.operation = Operation::Insert;
  else if (name == "get") result.operation = Operation::Get;
  else if (name == "update") result.operation = Operation::Update;
  else if (name == "delete") result.operation = Operation::Delete;
  else if (name == "scan") result.operation = Operation::Scan;
  else if (name == "checkpoint") result.operation = Operation::Checkpoint;
  else if (name == "help") result.operation = Operation::Help;
  else if (name == "quit") result.operation = Operation::Quit;
  else throw std::runtime_error("Unknown command: " + name);
  if (result.operation == Operation::Insert || result.operation == Operation::Get ||
      result.operation == Operation::Update || result.operation == Operation::Delete ||
      result.operation == Operation::Scan) result.key = Number(input);
  if (result.operation == Operation::Insert || result.operation == Operation::Update) {
    input >> std::ws;
    if (input.peek() != '"' || !(input >> std::quoted(result.value)))
      throw std::runtime_error("Expected a quoted string value");
  }
  if (result.operation == Operation::Scan) {
    result.upper = Number(input);
    result.limit = Number(input);
    if (result.limit > 10000) throw std::runtime_error("CLI scan limit must be 0..10000");
  }
  input >> std::ws;
  if (!input.eof()) throw std::runtime_error("Unexpected extra arguments");
  return result;
}
