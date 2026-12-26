#pragma once
#include <filesystem>
#include <optional>
#include <string_view>

namespace qilin::host::cache_file {
// Unique temporary, checked write/flush/sync/close, then atomic replacement.
bool write(const std::filesystem::path& path, std::string_view bytes);
// Replace a whole journal plus the new batch; caller serializes updates.
bool append(const std::filesystem::path& path, std::string_view bytes);
// As write, the bytes' length and a hash of them in front: a driver's pipeline cache, which a driver
// takes on trust but for its header, so that a damaged one could stop the game at every start.
// Nothing is written where the file holds just that already.
bool write_sealed(const std::filesystem::path& path, std::string_view bytes);
// What write_sealed was given, out of the whole file's bytes; those of a file without the seal (an
// earlier version's) as they are; none if they aren't what was written.
std::optional<std::string_view> unsealed(std::string_view file);
}
