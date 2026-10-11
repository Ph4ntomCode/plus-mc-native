// SPDX-License-Identifier: GPL-3.0-or-later
//
// The implementation behind `world/worldgen_biome.h`: `Climate.target`'s
// quantization and a port of the search vanilla does over the preset.
//
// The search is `Climate.RTree`, not a linear scan, because the preset has 7594
// parameter points and a chunk asks 1536 biome questions: a full scan would be
// ~45k interval distances *per cell*. The tree is built exactly as the game
// builds it — `CHILDREN_PER_NODE = 6`, the per-dimension center sorts, the
// `6^floor(log6(n - 0.01))` bucket size (written here as the integer "largest
// power of six below n", which is the same value without the libm rounding),
// the min-total-cost dimension pick — so its bounding boxes prune exactly the
// subtrees the game's do.
//
// One thing is deliberately not ported: `RTree.lastResult`, the thread-local
// warm-start candidate. It is an accelerator, and it can only change *which* of
// several equally distant parameter points wins; vanilla's own answer then
// depends on which chunks a worker thread filled before (it is genuinely
// history-dependent). Searching cold is deterministic and, wherever the worldgen
// test's dumps can see (biome_meta.tsv records zero disagreements of the game's
// own RTree against a linear scan over 3072 cells), agrees with the game.
#include "world/worldgen_biome.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "world/worldgen_biome_table.h"

namespace mc::world {

int64_t wg_quantize_climate_coord(float coord) {
  return static_cast<int64_t>(coord * 10000.0f);
}

WgClimateTarget wg_climate_target(float temperature, float humidity, float continentalness,
                                  float erosion, float depth, float weirdness) {
  return WgClimateTarget{
      wg_quantize_climate_coord(temperature),     wg_quantize_climate_coord(humidity),
      wg_quantize_climate_coord(continentalness), wg_quantize_climate_coord(erosion),
      wg_quantize_climate_coord(depth),           wg_quantize_climate_coord(weirdness)};
}

namespace {

constexpr size_t kParameterCount = sizeof(kWgBiomeParameters) / sizeof(kWgBiomeParameters[0]);

// `Climate.PARAMETER_COUNT`: the six coordinates plus the offset interval.
constexpr int kDimensions = 7;
// `Climate.RTree.CHILDREN_PER_NODE`.
constexpr int kChildrenPerNode = 6;

// `Climate.RTree.Node`: a leaf carries one parameter point; a subtree carries
// the bounding `parameterSpace` of its children. Children live in a side pool
// (contiguous per node) so the whole tree is one flat vector.
struct SearchNode {
  int64_t min[kDimensions];
  int64_t max[kDimensions];
  int32_t parameter = -1; // leaf: index into `kWgBiomeParameters`
  int32_t first_child = 0;
  int32_t child_count = 0;
};

// `Climate.Parameter.distance(long)`: zero inside the interval, else the gap.
int64_t parameter_distance(int64_t target, int64_t min, int64_t max) {
  const int64_t above = target - max;
  const int64_t below = min - target;
  return above > 0 ? above : std::max(below, int64_t{0});
}

// `Climate.Node.distance(long[])`: the squared distance to the box.
int64_t node_distance(const SearchNode& node, const int64_t target[kDimensions]) {
  int64_t distance = 0;
  for (int d = 0; d < kDimensions; ++d) {
    const int64_t delta = parameter_distance(target[d], node.min[d], node.max[d]);
    distance += delta * delta; // `Mth.square`
  }
  return distance;
}

// `Climate.RTree.cost(Parameter[])`: the box's total extent.
int64_t box_cost(const int64_t min[kDimensions], const int64_t max[kDimensions]) {
  int64_t cost = 0;
  for (int d = 0; d < kDimensions; ++d)
    cost += std::abs(max[d] - min[d]);
  return cost;
}

// A bucket of `bucketize`: its children and their bounding box, the two things
// Java's `SubTree` carries at that point of the build.
struct Box {
  std::vector<int32_t> children;
  int64_t min[kDimensions] = {};
  int64_t max[kDimensions] = {};
};

class BiomeIndex {
public:
  BiomeIndex() {
    nodes_.reserve(kParameterCount + kParameterCount / 2);
    child_pool_.reserve(kParameterCount + kParameterCount / 2);
    std::vector<int32_t> children;
    children.reserve(kParameterCount);
    for (size_t i = 0; i < kParameterCount; ++i)
      children.push_back(add_leaf(i));
    root_ = build(std::move(children));
  }

  // `Climate.RTree.search`, cold: no `lastResult` candidate (see the file
  // comment). The recursion mirrors `SubTree.search` including the detail that
  // a descendant leaf's distance is recomputed (not read from the child's box).
  size_t find_index(const WgClimateTarget& target) const {
    const int64_t target_array[kDimensions] = {target.temperature,
                                               target.humidity,
                                               target.continentalness,
                                               target.erosion,
                                               target.depth,
                                               target.weirdness,
                                               0 /* `ParameterPoint.parameterSpace`'s offset */};
    const int32_t leaf = search(root_, target_array, -1);
    return static_cast<size_t>(nodes_[static_cast<size_t>(leaf)].parameter);
  }

private:
  int32_t add_leaf(size_t parameter) {
    SearchNode node{};
    for (int d = 0; d < 6; ++d) {
      node.min[d] = kWgBiomeParameters[parameter].min[d];
      node.max[d] = kWgBiomeParameters[parameter].max[d];
    }
    node.min[6] = node.max[6] = kWgBiomeParameters[parameter].offset;
    node.parameter = static_cast<int32_t>(parameter);
    nodes_.push_back(node);
    return static_cast<int32_t>(nodes_.size() - 1);
  }

  // `Climate.RTree.buildParameterSpace`: the span of the children's boxes.
  void fill_bounds(Box* box) const {
    for (int d = 0; d < kDimensions; ++d) {
      box->min[d] = std::numeric_limits<int64_t>::max();
      box->max[d] = std::numeric_limits<int64_t>::min();
    }
    for (const int32_t child : box->children) {
      for (int d = 0; d < kDimensions; ++d) {
        box->min[d] = std::min(box->min[d], nodes_[static_cast<size_t>(child)].min[d]);
        box->max[d] = std::max(box->max[d], nodes_[static_cast<size_t>(child)].max[d]);
      }
    }
  }

  int32_t add_subtree(const std::vector<int32_t>& children) {
    SearchNode node{};
    Box bounds;
    bounds.children = children;
    fill_bounds(&bounds);
    for (int d = 0; d < kDimensions; ++d) {
      node.min[d] = bounds.min[d];
      node.max[d] = bounds.max[d];
    }
    node.first_child = static_cast<int32_t>(child_pool_.size());
    node.child_count = static_cast<int32_t>(children.size());
    child_pool_.insert(child_pool_.end(), children.begin(), children.end());
    nodes_.push_back(node);
    return static_cast<int32_t>(nodes_.size() - 1);
  }

  // `RTree.comparator`: the box center along one dimension, optionally absolute.
  int64_t center(int32_t node, int dimension, bool absolute) const {
    const SearchNode& n = nodes_[static_cast<size_t>(node)];
    const int64_t value = (n.min[dimension] + n.max[dimension]) / 2;
    return absolute ? std::abs(value) : value;
  }

  // `RTree.sort`: the starting dimension, then the rest cyclically. Java's
  // `List.sort` is stable, so equal keys keep their order; so does this.
  void sort_children(std::vector<int32_t>& children, int dimension, bool absolute) const {
    std::stable_sort(children.begin(), children.end(), [&](int32_t a, int32_t b) {
      for (int d = 0; d < kDimensions; ++d) {
        const int dim = (dimension + d) % kDimensions;
        const int64_t ka = center(a, dim, absolute);
        const int64_t kb = center(b, dim, absolute);
        if (ka != kb)
          return ka < kb;
      }
      return false;
    });
  }

  // `RTree.bucketize`: groups of the largest power of six below the count, with
  // a short last bucket. Java's expression is
  // `(int) Math.pow(6, Math.floor(Math.log(n - 0.01) / Math.log(6)))`; for an
  // integer `n` that is the largest power of six strictly below `n`, which this
  // integer walk states without depending on libm.
  std::vector<Box> bucketize(const std::vector<int32_t>& children) const {
    int expected = 1;
    while (expected * 6 < static_cast<int>(children.size()))
      expected *= 6;
    std::vector<Box> buckets;
    Box current;
    for (const int32_t child : children) {
      current.children.push_back(child);
      if (static_cast<int>(current.children.size()) < expected)
        continue;
      fill_bounds(&current);
      buckets.push_back(std::move(current));
      current = Box{};
    }
    if (!current.children.empty()) {
      fill_bounds(&current);
      buckets.push_back(std::move(current));
    }
    return buckets;
  }

  // `RTree.build`: the small case sorts by total center magnitude; the large
  // case picks the dimension whose bucketization is cheapest, sorts those
  // buckets by their own centers along it, and recurses per bucket.
  int32_t build(std::vector<int32_t> children) {
    if (children.size() == 1)
      return children[0];
    if (children.size() <= static_cast<size_t>(kChildrenPerNode)) {
      std::stable_sort(children.begin(), children.end(), [&](int32_t a, int32_t b) {
        return total_magnitude(a) < total_magnitude(b);
      });
      return add_subtree(children);
    }
    int64_t min_cost = std::numeric_limits<int64_t>::max();
    int min_dimension = -1;
    std::vector<Box> min_buckets;
    for (int d = 0; d < kDimensions; ++d) {
      sort_children(children, d, false);
      std::vector<Box> buckets = bucketize(children);
      int64_t total_cost = 0;
      for (const Box& bucket : buckets)
        total_cost += box_cost(bucket.min, bucket.max);
      if (min_cost <= total_cost)
        continue;
      min_cost = total_cost;
      min_dimension = d;
      min_buckets = std::move(buckets);
    }
    std::stable_sort(min_buckets.begin(), min_buckets.end(), [&](const Box& a, const Box& b) {
      for (int d = 0; d < kDimensions; ++d) {
        const int dim = (min_dimension + d) % kDimensions;
        const int64_t ka = box_center(a, dim, true);
        const int64_t kb = box_center(b, dim, true);
        if (ka != kb)
          return ka < kb;
      }
      return false;
    });
    std::vector<int32_t> built;
    built.reserve(min_buckets.size());
    for (Box& bucket : min_buckets)
      built.push_back(build(std::move(bucket.children)));
    return add_subtree(built);
  }

  int64_t total_magnitude(int32_t node) const {
    int64_t total = 0;
    for (int d = 0; d < kDimensions; ++d)
      total += std::abs(center(node, d, false));
    return total;
  }

  int64_t box_center(const Box& box, int dimension, bool absolute) const {
    const int64_t value = (box.min[dimension] + box.max[dimension]) / 2;
    return absolute ? std::abs(value) : value;
  }

  int32_t search(int32_t node_index, const int64_t target[kDimensions], int32_t candidate) const {
    const SearchNode& node = nodes_[static_cast<size_t>(node_index)];
    if (node.parameter >= 0)
      return node_index; // `Leaf.search` returns itself
    int64_t min_distance = candidate < 0
                               ? std::numeric_limits<int64_t>::max()
                               : node_distance(nodes_[static_cast<size_t>(candidate)], target);
    int32_t closest = candidate;
    for (int32_t i = 0; i < node.child_count; ++i) {
      const int32_t child =
          child_pool_[static_cast<size_t>(node.first_child) + static_cast<size_t>(i)];
      const int64_t child_distance = node_distance(nodes_[static_cast<size_t>(child)], target);
      if (min_distance <= child_distance)
        continue;
      const int32_t leaf = search(child, target, closest);
      const int64_t leaf_distance =
          child == leaf ? child_distance : node_distance(nodes_[static_cast<size_t>(leaf)], target);
      if (min_distance <= leaf_distance)
        continue;
      min_distance = leaf_distance;
      closest = leaf;
    }
    return closest;
  }

  std::vector<SearchNode> nodes_;
  std::vector<int32_t> child_pool_;
  int32_t root_ = 0;
};

} // namespace

size_t wg_select_biome_index(const WgClimateTarget& target) {
  // Built once, on first use; the search is const, so concurrent readers share
  // the tree.
  static const BiomeIndex index;
  return index.find_index(target);
}

const char* wg_select_biome(const WgClimateTarget& target) {
  return kWgBiomeParameters[wg_select_biome_index(target)].biome;
}

int64_t wg_biome_fitness(const WgClimateTarget& target, size_t parameter_index) {
  const WgBiomeParameter& parameter = kWgBiomeParameters[parameter_index];
  const int64_t values[6] = {target.temperature, target.humidity, target.continentalness,
                             target.erosion,     target.depth,    target.weirdness};
  int64_t fitness = 0;
  for (int d = 0; d < 6; ++d) {
    const int64_t delta = parameter_distance(values[d], parameter.min[d], parameter.max[d]);
    fitness += delta * delta; // `Mth.square`
  }
  return fitness + parameter.offset * parameter.offset;
}

} // namespace mc::world
