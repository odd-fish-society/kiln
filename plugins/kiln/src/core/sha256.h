#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "core/result.h"

namespace fs = std::filesystem;

namespace kiln {

// SHA-256 (FIPS 180-4), lowercase hex. Kiln hashes with BLAKE3; this exists
// for pins other tools publish, such as a release archive's checksum.
std::string sha256_hex(std::string_view data);
Result<std::string> sha256_file_hex(const fs::path& p);

} // namespace kiln
