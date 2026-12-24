#pragma once

// The KPAK3 pack (docs/kpak-format.md): every asset cut into 256 KB blocks,
// each its own zstd frame, so a reader decodes only the blocks it needs and
// finds a damaged one by zstd's checksum.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace kiln::rules::kpak {

namespace fs = std::filesystem;

constexpr uint32_t kBlockSize = 256 * 1024;
// One level for every pack: higher levels gain 7-13 % here at 4-60 times
// the time (measured on a 1.2 GB pack, kpak-format.md).
constexpr int kLevel = 3;
constexpr size_t kHeaderSize = 80;
constexpr size_t kEntrySize = 80;

struct Input {
    std::array<uint8_t, 16> id{}; // High then Low, each little-endian
    uint32_t type = 0;
    std::array<uint8_t, 32> content{}; // the file's BLAKE3
    fs::path file;
    std::string name; // for errors
    uint64_t size = 0;
};

struct Placed {
    uint64_t offset = 0; // the stored span in the pack
    uint64_t stored = 0;
    bool reused = false;
};

struct Written {
    std::vector<Placed> placed; // one per input, in input order
    std::array<uint8_t, 32> build_hash{};
    uint64_t blocks = 0;
    uint64_t compressed = 0; // blocks compressed in this run
};

// Writes `inputs` (sorted by id, unique) to `out`. An input whose content,
// size, block size and level match an asset of `previous` (the pack this
// one replaces; may not exist) keeps that asset's stored blocks.
bool write(const fs::path& out, const std::vector<Input>& inputs, const fs::path& previous,
           Written& written, std::string& error);

// A pack's tables, read back (the tests; the engine has its own reader).
struct Entry {
    std::array<uint8_t, 16> id{};
    std::array<uint8_t, 32> content{};
    uint64_t raw = 0, offset = 0, stored = 0;
    uint32_t type = 0, first_block = 0;
};
struct Table {
    uint32_t block_size = 0, level = 0;
    std::array<uint8_t, 32> build_hash{};
    std::vector<Entry> entries;
    std::vector<uint32_t> blocks; // stored sizes
};
bool read_table(const fs::path& pack, Table& table, std::string& error);
// An asset's bytes, every block checked by zstd's checksum.
bool read_asset(const fs::path& pack, const Table& table, size_t entry, std::vector<uint8_t>& bytes,
                std::string& error);

} // namespace kiln::rules::kpak
