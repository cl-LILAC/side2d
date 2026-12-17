#pragma once
#include "shared/protocol.hpp"
#include <cstdint>
#include <optional>
#include <vector>

namespace side2 {

// Canonically flattens any legacy binary split-tree SplitNode array into an
// ordered flat list of leaf shell/pane entries (is_split=false, first=0,
// second=0, ratio_milli=500), preserving all leaf metadata (kind, session_id,
// buffer_id, pane_name, keep) and remapping active_leaf to its new flat index.
// Returns true if nodes or active_leaf were modified.
inline bool flatten_split_nodes(std::vector<SplitNode> &nodes,
                                uint32_t &active_leaf) {
  if (nodes.empty()) {
    bool changed = active_leaf != 0;
    active_leaf = 0;
    return changed;
  }

  bool already_canonical = active_leaf < nodes.size();
  if (already_canonical) {
    for (const auto &n : nodes) {
      if (n.is_split || n.vertical || n.ratio_milli != 500 || n.first != 0 ||
          n.second != 0) {
        already_canonical = false;
        break;
      }
    }
  }
  if (already_canonical)
    return false;

  std::vector<SplitNode> flat;
  flat.reserve(nodes.size());
  std::vector<bool> visited(nodes.size(), false);
  std::optional<uint32_t> new_active;

  auto emit_leaf = [&](uint32_t old_idx) {
    SplitNode leaf = nodes[old_idx];
    leaf.is_split = false;
    leaf.vertical = false;
    leaf.ratio_milli = 500;
    leaf.first = 0;
    leaf.second = 0;
    uint32_t new_idx = uint32_t(flat.size());
    if (old_idx == active_leaf && !new_active)
      new_active = new_idx;
    flat.push_back(std::move(leaf));
  };

  auto dfs = [&](auto &self, uint32_t idx, int depth) -> void {
    if (idx >= nodes.size() || visited[idx] || depth > 64)
      return;
    visited[idx] = true;
    if (nodes[idx].is_split) {
      self(self, nodes[idx].first, depth + 1);
      self(self, nodes[idx].second, depth + 1);
    } else {
      emit_leaf(idx);
    }
  };

  if (nodes[0].is_split)
    dfs(dfs, 0, 0);

  for (uint32_t i = 0; i < nodes.size(); ++i) {
    if (!visited[i] && !nodes[i].is_split) {
      visited[i] = true;
      emit_leaf(i);
    }
  }

  nodes = std::move(flat);
  if (nodes.empty()) {
    active_leaf = 0;
  } else {
    active_leaf = new_active ? *new_active : 0;
    if (active_leaf >= nodes.size())
      active_leaf = uint32_t(nodes.size() - 1);
  }
  return true;
}

inline bool flatten_tab_nodes(TabState &tab) {
  return flatten_split_nodes(tab.nodes, tab.active_leaf);
}

inline bool flatten_workspace_tabs(WorkspaceState &ws) {
  bool changed = false;
  for (auto &tab : ws.tabs)
    changed |= flatten_tab_nodes(tab);
  return changed;
}

} // namespace side2
