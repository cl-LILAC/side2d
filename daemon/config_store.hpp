#pragma once

#include "shared/protocol.hpp"
#include <string>
#include <string_view>

namespace side2 {

// SHA-256 hex digest for bounded in-memory bytes (zero crypto DSO dependency).
std::string sha256_hex(std::string_view bytes);

bool allowed_config_path(std::string_view path);
ConfigManifest read_config_manifest();
ConfigFileData read_config_file(const std::string &relpath);
bool write_config_file(const ConfigFilePut &m);

} // namespace side2
