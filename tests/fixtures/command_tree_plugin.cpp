// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace {
const pmc_host_api* api;
void command(void*, pmc_command* cmd) {
  std::string result = "tree:";
  for (int i = 0; i < cmd->argc; ++i) {
    if (i)
      result += '|';
    result += cmd->argv[i];
  }
  api->reply(api->host, cmd->reply, result.c_str());
}
int suggestions(void*, const pmc_command_suggestion_request* request,
                pmc_command_suggestion_list* result) {
  if (std::strcmp(request->partial, "dyn") != 0)
    return PMC_COMMAND_SUGGESTIONS_FALLBACK;
  std::string value = "dyn_value";
  if (request->completed_count == 2 &&
      std::strcmp(request->completed_arguments[0], "nested") == 0 &&
      std::strcmp(request->completed_arguments[1], "hello world") == 0)
    value = "dyn_quoted";
  std::memcpy(result->values, value.c_str(), value.size() + 1);
  result->count = 1;
  return PMC_COMMAND_SUGGESTIONS_HANDLED;
}
pmc_command_node node(uint32_t parent, uint32_t type, const char* name, bool executable) {
  return {sizeof(pmc_command_node),
          parent,
          type,
          name,
          executable ? static_cast<uint32_t>(PMC_COMMAND_EXECUTABLE) : 0u,
          0,
          0,
          0,
          0};
}
int on_load(const pmc_host_api* host, void**) {
  api = host;
  if (host->struct_size < offsetof(pmc_host_api, command_tree) + sizeof(host->command_tree))
    return 1;
  std::vector<pmc_command_node> nodes;
  const uint32_t types[] = {PMC_COMMAND_BOOL,   PMC_COMMAND_INT32,  PMC_COMMAND_INT64,
                            PMC_COMMAND_FLOAT,  PMC_COMMAND_DOUBLE, PMC_COMMAND_WORD,
                            PMC_COMMAND_QUOTED, PMC_COMMAND_GREEDY};
  const char* names[] = {"bool", "int", "long", "float", "double", "word", "quote", "greedy"};
  for (unsigned i = 0; i < 8; ++i) {
    nodes.push_back(node(UINT32_MAX, PMC_COMMAND_LITERAL, names[i], false));
    nodes.push_back(node(nodes.size() - 1, types[i], "value", true));
    if (types[i] == PMC_COMMAND_INT32) {
      nodes.back().flags |= PMC_COMMAND_HAS_MIN | PMC_COMMAND_HAS_MAX;
      nodes.back().min_integer = -2;
      nodes.back().max_integer = 5;
    }
    if (types[i] == PMC_COMMAND_FLOAT || types[i] == PMC_COMMAND_DOUBLE) {
      nodes.back().flags |= PMC_COMMAND_HAS_MIN | PMC_COMMAND_HAS_MAX;
      nodes.back().min_decimal = -1.5;
      nodes.back().max_decimal = 2.5;
    }
  }
  nodes.push_back(node(UINT32_MAX, PMC_COMMAND_LITERAL, "nested", true));
  nodes.push_back(node(nodes.size() - 1, PMC_COMMAND_QUOTED, "message", false));
  nodes.push_back(node(nodes.size() - 1, PMC_COMMAND_BOOL, "enabled", true));
  nodes.push_back(node(UINT32_MAX, PMC_COMMAND_LITERAL, "reserved", false));
  nodes.push_back(node(UINT32_MAX, PMC_COMMAND_WORD, "fallback", true));
  const char* aliases[] = {"nt"};
  pmc_command_tree tree{
      sizeof(tree), "ntree", aliases, 1, nodes.data(), static_cast<uint32_t>(nodes.size()), 0, 0,
      nullptr,      command, nullptr};
  auto bad = tree;
  bad.flags = 8;
  if (host->command_tree(host->host, &bad) != -1)
    return 2;
  const auto saved = nodes[0];
  nodes[0].parent = 0;
  if (host->command_tree(host->host, &tree) != -1)
    return 3;
  nodes[0] = saved;
  nodes[1].flags |= PMC_COMMAND_HAS_MIN;
  if (host->command_tree(host->host, &tree) != -1)
    return 4;
  nodes[1].flags &= ~PMC_COMMAND_HAS_MIN;
  const auto bound = nodes[3].max_integer;
  nodes[3].max_integer = -3;
  if (host->command_tree(host->host, &tree) != -1)
    return 5;
  nodes[3].max_integer = bound;
  bad = tree;
  bad.struct_size = offsetof(pmc_command_tree, plugin_data);
  if (host->command_tree(host->host, &bad) != -1)
    return 6;
  bad = tree;
  bad.node_count = 257;
  if (host->command_tree(host->host, &bad) != -1)
    return 13;
  bad = tree;
  const char* duplicate_alias[] = {"NTREE"};
  bad.aliases = duplicate_alias;
  if (host->command_tree(host->host, &bad) != -1)
    return 14;
  const auto leaf = nodes[1];
  nodes[1].type = 999;
  if (host->command_tree(host->host, &tree) != -1)
    return 15;
  nodes[1] = leaf;
  const auto last = nodes.back();
  nodes.back().parent = 15; // The greedy value cannot have children.
  if (host->command_tree(host->host, &tree) != -1)
    return 16;
  nodes.back() = last;
  nodes[2].name = "bool";
  if (host->command_tree(host->host, &tree) != -1)
    return 17;
  nodes[2].name = "int";
  // Two typed siblings can accept the same spelling but lead to different
  // executable descendants. Reject them before any root becomes visible.
  const pmc_command_node ambiguous_nodes[] = {node(UINT32_MAX, PMC_COMMAND_WORD, "word", false),
                                              node(0, PMC_COMMAND_LITERAL, "tail", true),
                                              node(UINT32_MAX, PMC_COMMAND_QUOTED, "quoted", true)};
  bad = tree;
  bad.name = "ambiguous";
  bad.alias_count = 0;
  bad.nodes = ambiguous_nodes;
  bad.node_count = 3;
  if (host->command_tree(host->host, &bad) != -1)
    return 18;
  // The same restriction applies below a literal, and also to scalar
  // parsers whose accepted ranges overlap.
  const pmc_command_node nested_ambiguous_nodes[] = {
      node(UINT32_MAX, PMC_COMMAND_LITERAL, "value", false),
      node(0, PMC_COMMAND_INT32, "integer", true), node(0, PMC_COMMAND_DOUBLE, "decimal", true)};
  bad.nodes = nested_ambiguous_nodes;
  if (host->command_tree(host->host, &bad) != -1)
    return 19;
  struct FutureNode {
    pmc_command_node current;
    uint64_t future[2];
  };
  std::vector<FutureNode> future_nodes;
  for (auto current : nodes) {
    current.struct_size = sizeof(FutureNode);
    future_nodes.push_back({current, {0xabcdef, 0x123456}});
  }
  tree.nodes = reinterpret_cast<const pmc_command_node*>(future_nodes.data());
  if (host->command_tree(host->host, &tree) != 0)
    return 7;
  if (host->command_suggestions(host->host, "ntree", suggestions, nullptr))
    return 12;
  if (host->command_tree(host->host, &tree) != -1)
    return 8;
  if (host->permission_register(host->host, "tree.secret", PMC_PERMISSION_DEFAULT_DENY))
    return 9;
  tree.name = "ntsecret";
  tree.alias_count = 0;
  tree.permission = "tree.secret";
  if (host->command_tree(host->host, &tree))
    return 10;
  tree.name = "ntop";
  tree.permission = nullptr;
  tree.op_level = 3;
  if (host->command_tree(host->host, &tree))
    return 11;
  tree.name = "ntroot";
  tree.op_level = 0;
  tree.flags = PMC_COMMAND_EXECUTABLE;
  tree.nodes = nullptr;
  tree.node_count = 0;
  if (host->command_tree(host->host, &tree))
    return 20;
  return 0;
}
const pmc_plugin descriptor{sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            "command-tree",
                            "1",
                            "tests",
                            "formal native command tree",
                            on_load,
                            nullptr,
                            nullptr,
                            nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &descriptor;
}
