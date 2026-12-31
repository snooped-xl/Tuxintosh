// SPDX-License-Identifier: GPL-3.0-or-later
#include "../kernel/registry_search.h"

#include <cassert>
#include <string_view>

namespace {
struct Node {
  int parent, planes;
  std::vector<int> children;
  std::string_view name;
};
using Path = std::vector<int>;
}  // namespace

int main() {
  const std::vector<Node> nodes = {
      {-1, 3, {1,2,3}, "Root"}, {0, 1, {4}, "PCI"}, {0, 2, {5}, "device-tree"},
      {0, 1, {6}, "codec"}, {1, 1, {0,4}, "codec"}, {2, 2, {}, "board-id"},
      {3, 1, {-1,99,3}, "display"}};
  constexpr auto service = "IOService";
  constexpr auto tree = "IODeviceTree";
  using tuxintosh::registry::search;
  auto route = [&](int start, const char* plane, unsigned options, const char* key,
                   bool found, bool exclude = false) {
    Path visited;
    assert(search(nodes, start, 2, plane, options, [&](int i) {
      visited.push_back(i);
      return !(i == 4 && exclude) && nodes[i].name == key;
    }) == found);
    return visited;
  };
  assert(route(-1, service, 1, "Root", false).empty());
  assert(route(0, service, 1, "Root", true) == Path({0}));
  assert(route(0, service, 0, "codec", false) == Path({0}));
  assert(route(0, service, 1, "codec", true) == Path({0, 1, 4}));
  assert(route(0, service, 1, "codec", true, true) == Path({0, 1, 4, 3}));
  assert(route(0, service, 1, "board-id", false) == Path({0, 1, 4, 3, 6}));
  assert(route(4, service, 3, "Root", true) == Path({4, 1, 0}));
  assert(route(4, service, 2, "Root", false) == Path({4}));
  assert(route(5, tree, 3, "Root", false) == Path({5, 2}));
  assert(route(0, tree, 1, "board-id", true) == Path({0, 2, 5}));
  assert(route(0, "other", 1, "codec", false) == Path({0}));
  assert(route(6, service, 1, "Root", false) == Path({6, 3}));
}
