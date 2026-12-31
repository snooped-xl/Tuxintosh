// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace tuxintosh::registry {

// IORegistryEntrySearchCFProperty visits the entry first, then the first
// matching child subtree in registry order (or its parents) on one plane.
// Registry snapshots share nodes between planes. Keep the traversal local.
template<class Nodes, class Match>
bool search(const Nodes& nodes, int start, int dt_root, std::string_view plane,
            uint32_t options, Match match) {
  constexpr uint32_t recursive = 1, parents = 2;
  const auto valid = [&](int i) { return i >= 0 && static_cast<size_t>(i) < nodes.size(); };
  if (!valid(start)) return false;
  if (match(start)) return true;
  if (!(options & recursive)) return false;
  const int bit = plane == "IOService" ? 1 : plane == "IODeviceTree" ? 2 : 0;
  if (!bit) return false;

  std::vector<unsigned char> seen(nodes.size());
  seen[start] = 1;
  std::vector<int> work;
  auto push = [&](int i) {
    if (valid(i) && !seen[i] && (nodes[i].planes & bit)) work.push_back(i);
  };
  auto visit_next = [&](int i) {
    if (options & parents) {
      if (i != 0 && !(bit == 2 && i == dt_root)) push(nodes[i].parent);
    } else if (bit == 2 && i == 0 && dt_root > 0) {
      push(dt_root);
    } else {
      const auto& children = nodes[i].children;
      for (auto p = children.rbegin(); p != children.rend(); ++p) push(*p);
    }
  };
  visit_next(start);
  while (!work.empty()) {
    const int i = work.back();
    work.pop_back();
    if (seen[i]) continue;
    seen[i] = 1;
    if (match(i)) return true;
    visit_next(i);
  }
  return false;
}

}  // namespace tuxintosh::registry
