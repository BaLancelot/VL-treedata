#include "cli/parser.h"
#include "db/key_value_store.h"
#include <iomanip>
#include <iostream>
#include <unistd.h>

namespace {
void Help() {
  std::cout << "insert KEY \"VALUE\"\nget KEY\nupdate KEY \"VALUE\"\ndelete KEY\n"
               "scan LOWER UPPER LIMIT  (upper exclusive, limit <= 10000)\n"
               "checkpoint\nhelp\nquit\n";
}
}

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--help") {
    std::cout << "Usage: vl_tree create|open DATABASE\n";
    Help();
    return 0;
  }
  if (argc != 3 || (std::string(argv[1]) != "create" && std::string(argv[1]) != "open")) {
    std::cerr << "Usage: vl_tree create|open DATABASE\n";
    return 1;
  }
  try {
    KeyValueStore store(argv[2], std::string(argv[1]) == "create" ? Database::Mode::Create : Database::Mode::Open);
    const bool interactive = isatty(STDIN_FILENO);
    bool had_error = false;
    std::string line;
    while (true) {
      if (interactive) std::cout << "vl> " << std::flush;
      if (!std::getline(std::cin, line)) break;
      try {
        auto command = CLI::Parse(line);
        using CLI::Operation;
        if (command.operation == Operation::Quit) break;
        switch (command.operation) {
          case Operation::Insert:
            std::cout << (store.Insert(command.key, command.value) ? "OK" : "EXISTS") << '\n'; break;
          case Operation::Get: {
            auto value = store.Get(command.key);
            if (value) std::cout << std::quoted(*value) << '\n';
            else std::cout << "NOT FOUND\n";
            break;
          }
          case Operation::Update:
            std::cout << (store.Update(command.key, command.value) ? "OK" : "NOT FOUND") << '\n'; break;
          case Operation::Delete:
            std::cout << (store.Delete(command.key) ? "OK" : "NOT FOUND") << '\n'; break;
          case Operation::Scan: {
            auto entries = store.Scan(command.key, command.upper, static_cast<size_t>(command.limit));
            for (const auto& entry : entries) std::cout << entry.first << ' ' << std::quoted(entry.second) << '\n';
            std::cout << entries.size() << " row(s)\n";
            break;
          }
          case Operation::Checkpoint: store.Checkpoint(); std::cout << "OK\n"; break;
          case Operation::Help: Help(); break;
          default: break;
        }
      } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        had_error = true;
        store.GetStats(); // A terminal storage failure stops the session.
      }
    }
    if (std::cin.bad()) throw std::runtime_error("Failed to read commands");
    store.Close();
    return had_error ? 1 : 0;
  } catch (const std::exception& error) {
    std::cerr << "Error: " << error.what() << '\n';
    return 1;
  }
}
