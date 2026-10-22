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
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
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

// --- the memo's own accounting (docs/PHASE5.md, the biome memo) --------------
//
// A memo's win *is* its hit rate, and a hit rate is the one thing an outside
// profiler cannot see: the search either runs or it does not, and a sample of a
// storm shows the searches that happened without saying how many were answered
// without one. So the memo counts itself, two relaxed increments on the hot
// path, and each thread registers the counters it owns — *weakly*, so a thread
// that has since exited cannot leave a dangling row behind for the report, and
// so the report can say how the entries are spread across the threads that are
// still doing the work.
// The counters are atomic because the report is read from the main thread while
// generation workers are still asking questions (shutdown prints it before the
// pool is joined). Relaxed is enough: they are independent counters, and the
// report is a snapshot whose exact boundary is not part of any contract — the
// alternative, a plain `uint64_t` written by one thread and read by another, is
// a data race on the one line this whole instrument exists to make trustworthy.
struct BiomeMemoStats {
  std::atomic<uint64_t> hits{0};    // answered from the memo
  std::atomic<uint64_t> misses{0};  // cold `Climate.RTree` searches
  std::atomic<uint64_t> refills{0}; // memo dropped because it was full (kMaxEntries)
  std::atomic<size_t> entries{0};   // targets it holds right now
};

std::mutex& biome_memo_registry_mutex() {
  static std::mutex mu;
  return mu;
}

std::vector<std::weak_ptr<BiomeMemoStats>>& biome_memo_registry() {
  static std::vector<std::weak_ptr<BiomeMemoStats>> rows;
  return rows;
}

// This thread's counters, made and registered on first use. The registry is
// pruned of expired rows here rather than only in the report: a long soak opens
// one row per connection thread, and a report nobody ever asks for must not be
// what keeps the list bounded.
BiomeMemoStats& biome_memo_stats() {
  static thread_local std::shared_ptr<BiomeMemoStats> mine = [] {
    auto stats = std::make_shared<BiomeMemoStats>();
    std::lock_guard<std::mutex> lock(biome_memo_registry_mutex());
    auto& rows = biome_memo_registry();
    if (rows.size() > 1024)
      rows.erase(std::remove_if(rows.begin(), rows.end(),
                                [](const std::weak_ptr<BiomeMemoStats>& row) {
                                  return row.expired();
                                }),
                 rows.end());
    rows.push_back(stats);
    return stats;
  }();
  return *mine;
}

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
  // The search is a pure function of the target and the (immutable) tree, so a
  // memo of its answer cannot change any result — it is the same "cold search"
  // the file comment pins as the deterministic one, just not recomputed. A
  // generated column asks 1,536 biome questions and neighbouring cells quantise
  // to the same 1e-4 target often enough that a per-thread memo is a large win
  // (`sample` put `search` at ~4x the noise sampler in a join storm). Bounded:
  // a thread that has asked more than `kMaxEntries` distinct targets drops the
  // memo rather than letting it grow with the world it generated.
  size_t find_index(const WgClimateTarget& target) const {
    // The A/B arm (`PLUSMC_BIOME_MEMO=off`), the same shape as the engine's
    // other measurement knobs: "before" on the same binary, not a rebuild that
    // differs in a dozen other files.
    static const bool kEnabled = [] {
      const char* text = std::getenv("PLUSMC_BIOME_MEMO");
      return text == nullptr || std::strcmp(text, "off") != 0;
    }();
    static thread_local std::unordered_map<WgClimateTarget, size_t, TargetHash, TargetEqual> memo;
    BiomeMemoStats& stats = biome_memo_stats();
    if (kEnabled) {
      const auto hit = memo.find(target);
      if (hit != memo.end()) {
        stats.hits.fetch_add(1, std::memory_order_relaxed);
        return hit->second;
      }
    }
    const int64_t target_array[kDimensions] = {target.temperature,
                                               target.humidity,
                                               target.continentalness,
                                               target.erosion,
                                               target.depth,
                                               target.weirdness,
                                               0 /* `ParameterPoint.parameterSpace`'s offset */};
    const int32_t leaf = search(root_, target_array, -1);
    const size_t index = static_cast<size_t>(nodes_[static_cast<size_t>(leaf)].parameter);
    stats.misses.fetch_add(1, std::memory_order_relaxed);
    if (kEnabled) {
      if (memo.size() >= kMaxEntries) {
        memo.clear();
        stats.refills.fetch_add(1, std::memory_order_relaxed);
      }
      memo.emplace(target, index);
      stats.entries.store(memo.size(), std::memory_order_relaxed);
    }
    return index;
  }

private:
  // The memo's key: the six quantized coordinates, hashed as authored.
  struct TargetHash {
    size_t operator()(const WgClimateTarget& t) const noexcept {
      uint64_t h = 1469598103934665603ULL;
      for (const int64_t value : {t.temperature, t.humidity, t.continentalness, t.erosion,
                                  t.depth, t.weirdness}) {
        h ^= static_cast<uint64_t>(value);
        h *= 1099511628211ULL;
      }
      return static_cast<size_t>(h);
    }
  };
  struct TargetEqual {
    bool operator()(const WgClimateTarget& a, const WgClimateTarget& b) const noexcept {
      return a.temperature == b.temperature && a.humidity == b.humidity &&
             a.continentalness == b.continentalness && a.erosion == b.erosion &&
             a.depth == b.depth && a.weirdness == b.weirdness;
    }
  };
  static constexpr size_t kMaxEntries = 16384;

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

std::string wg_biome_memo_report() {
  std::lock_guard<std::mutex> lock(biome_memo_registry_mutex());
  struct Row {
    uint64_t hits = 0;
    uint64_t misses = 0;
    size_t entries = 0;
  };
  std::vector<Row> per_thread;
  uint64_t hits = 0, misses = 0, refills = 0;
  size_t threads = 0, entries = 0, most = 0;
  auto& rows = biome_memo_registry();
  for (auto it = rows.begin(); it != rows.end();) {
    const std::shared_ptr<BiomeMemoStats> row = it->lock();
    if (!row) {
      it = rows.erase(it); // that thread has exited
      continue;
    }
    const uint64_t row_hits = row->hits.load(std::memory_order_relaxed);
    const uint64_t row_misses = row->misses.load(std::memory_order_relaxed);
    hits += row_hits;
    misses += row_misses;
    refills += row->refills.load(std::memory_order_relaxed);
    const size_t row_entries = row->entries.load(std::memory_order_relaxed);
    entries += row_entries;
    most = std::max(most, row_entries);
    per_thread.push_back(Row{row_hits, row_misses, row_entries});
    ++threads;
    ++it;
  }
  if (hits + misses == 0)
    return {}; // no biome question was asked in this process
  const double rate = 100.0 * static_cast<double>(hits) /
                      static_cast<double>(hits + misses);
  // The counters are per thread because the memos are: a pool worker's memo is
  // warm from the columns it built, a session thread's is cold from the one
  // column it happened to build inline. `most` alone hides that spread, so the
  // tail lists the largest memos with their own hit rate — that is the evidence
  // that a win is hits and not a cheaper cold search, and it stays bounded on a
  // 60-connection server (six rows and a count of the rest).
  constexpr std::size_t kListed = 6;
  std::sort(per_thread.begin(), per_thread.end(),
            [](const Row& a, const Row& b) { return a.entries > b.entries; });
  char tail[320];
  int used = 0;
  for (std::size_t i = 0; i < per_thread.size() && i < kListed; ++i) {
    const Row& row = per_thread[i];
    const uint64_t asked = row.hits + row.misses;
    const double row_rate = asked ? 100.0 * static_cast<double>(row.hits) /
                                        static_cast<double>(asked)
                                  : 0.0;
    used += std::snprintf(tail + used, sizeof(tail) - static_cast<std::size_t>(used),
                          "%s%zue@%.1f%%", i ? " " : "", row.entries, row_rate);
    if (used < 0 || static_cast<std::size_t>(used) >= sizeof(tail))
      break;
  }
  if (per_thread.size() > kListed && used > 0 &&
      static_cast<std::size_t>(used) < sizeof(tail))
    std::snprintf(tail + used, sizeof(tail) - static_cast<std::size_t>(used),
                  " +%zu more", per_thread.size() - kListed);
  char line[640];
  std::snprintf(line, sizeof(line),
                "biome memo: %llu hits, %llu misses (%.1f%% hit rate), %zu entr(ies) across "
                "%zu thread(s) (most %zu), %llu refill(s); threads %s",
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                rate, entries, threads, most, static_cast<unsigned long long>(refills),
                tail[0] ? tail : "none");
  return std::string(line);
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
