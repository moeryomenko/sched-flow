#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <new>
#include <vector>

// A bounded single-threaded raw system-allocation fixture. Each allocation is
// retained until the batch is full, touched, then freed by its allocating thread.
int main(int argc, char **argv) {
  if (argc != 4)
    return 2;

  const auto size = std::strtoull(argv[1], nullptr, 10);
  const auto batch = std::strtoull(argv[2], nullptr, 10);

  const auto rounds = std::strtoull(argv[3], nullptr, 10);
  if (size < 16 || size > 131072 || batch == 0 || batch > 4096 || rounds == 0 ||
      rounds > 10000 || size * batch > 67108864)
    return 2;

  std::vector<void *> blocks(batch);

  const auto start = std::chrono::steady_clock::now();

  for (std::size_t round = 0; round < rounds; ++round) {
    for (auto &block : blocks) {
      block = std::malloc(size);

      if (!block) {
        for (auto ptr : blocks)
          std::free(ptr);

        return 1;
      }

      *static_cast<volatile unsigned char *>(block) = 1;
    }
    for (auto &block : blocks) {
      std::free(block);

      block = nullptr;
    }
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  std::cout << "{\"operations\":" << batch * rounds
            << ",\"elapsed_ns\":" << elapsed << "}\n";
}
