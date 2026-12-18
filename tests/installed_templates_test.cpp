// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/installed_templates.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string_view>

using namespace mc::world;

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--missing") {
    const auto* dir = std::getenv("PLUSMC_MINECRAFT_DIR");
    if (!dir || installed_templates_available() ||
        !installed_piece(kWgPieceTemplates[0]).blocks.empty() ||
        !installed_fossil(kWgFossilTemplates[0]).empty() || std::filesystem::exists(dir))
      return 1;
    return 0;
  }
  if (!installed_templates_available())
    return 77;
  size_t blocks = 0, connectors = 0, fossils = 0;
  for (const auto& t : kWgPieceTemplates) {
    const auto& piece = installed_piece(t);
    if (piece.blocks.size() != t.block_count || piece.palettes.size() != t.palette_count ||
        piece.connectors.size() != t.jigsaw_count || &piece != &installed_piece(t)) {
      std::fprintf(stderr, "Layout mismatch for %s\n", t.name);
      return 1;
    }
    blocks += piece.blocks.size();
    connectors += piece.connectors.size();
  }
  for (const auto& t : kWgFossilTemplates) {
    const auto& fossil = installed_fossil(t);
    if (fossil.size() != t.block_count)
      return 1;
    fossils += fossil.size();
  }
  std::printf("%zu structures (%zu blocks, %zu connectors), %zu fossils (%zu blocks)\n",
              std::size(kWgPieceTemplates), blocks, connectors, std::size(kWgFossilTemplates),
              fossils);
  return 0;
}
