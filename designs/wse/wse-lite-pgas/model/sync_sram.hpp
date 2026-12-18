#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>

namespace wse {
// Ideal multi-port backing store at the model boundary. Reads see committed
// data for the entire cycle, independent of the order in which ports arrive.
class SyncSram {
  std::map<uint32_t, uint32_t> words, writes;

  static void validate(uint32_t offset) {
    if (offset >= 512 * 1024 || offset % 4)
      throw std::runtime_error("invalid Sync SRAM offset");
  }

public:
  uint32_t read(uint32_t offset) const {
    validate(offset);
    auto it = words.find(offset);
    return it == words.end() ? 0 : it->second;
  }

  void write(uint32_t offset, uint32_t value) {
    validate(offset);
    if (!writes.emplace(offset, value).second)
      throw std::runtime_error("simultaneous writes to one Sync SRAM word");
  }

  void commit() {
    for (auto [address, value] : writes)
      words[address] = value;
    writes.clear();
  }
};
} // namespace wse
