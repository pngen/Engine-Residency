#ifndef ENGINE_RESIDENCY_STATE_FILE_HPP
#define ENGINE_RESIDENCY_STATE_FILE_HPP

#include <string>

namespace engine_residency {
namespace detail {
// Writes the bytes durably beside the file and then puts them in its place: the
// file holds either what it held before or all of the new content.
bool replace_file(const std::string& path, const std::string& bytes);
}  // namespace detail
}  // namespace engine_residency

#endif  // ENGINE_RESIDENCY_STATE_FILE_HPP
