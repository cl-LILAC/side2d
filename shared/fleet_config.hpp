#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

struct FleetConfigEntry {
  std::string id;
  std::string label;
  std::string hostname;
  std::string expected_hostname;
  std::string ssh;
  std::string tailscale;
  std::string tailscale_host;
  std::string tailscale_ip;
  std::string color;
  std::vector<std::string> ssh_fallbacks;
  bool auto_connect{true};
  bool disabled{false};
  bool no_tailscale_fallback{false};
};

// Lightweight, zero-VM parser for ~/.config/side2/fleet.lua and hosts.lua
// table literals. Supports both `{ hosts = { ... } }` and plain lists
// `{ { id = ... }, ... }` with optional leading `return`.
std::vector<FleetConfigEntry> parse_fleet_config_entries(std::string_view src);

// Reads and parses a fleet/hosts config file (max 1 MiB). Returns empty on
// missing or unreadable files.
std::vector<FleetConfigEntry>
read_fleet_config_file(const std::filesystem::path &path);

} // namespace side2
