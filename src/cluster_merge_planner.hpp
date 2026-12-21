#pragma once

// WS4: pure-logic planner for the "merge small geometries, then cluster" policy.
//
// Given one GeometryMeta per unique geometry (after FVM-style content dedup), the
// planner decides whether a geometry should
//   - get its own cluster DAG (ClusterDag),
//   - stay on the instanced MDI path (InstanceOnly),
//   - be statically merged with other small geometries of the same
//     (tileID, materialSetHash, alphaMode, twoSided) bucket and then clustered
//     (MergeThenCluster),
//   - or be skipped entirely (Skip, with a human readable reason).
//
// See docs/phase1_parallel_plan_zh.md (WS4) and
// docs/fvm_hybrid_clusters_progressive_plan_zh.md section 3 for the rationale.
//
// Standard library only: no Vulkan, no GLM, no nvpro_core dependencies.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace fvm {

// Metadata for one unique geometry after FVM-style dedup (instances share geometryID).
struct GeometryMeta {
  uint32_t geometryID = 0;
  uint64_t triangleCount = 0;
  uint64_t vertexCount = 0;
  uint32_t instanceCount = 0;
  uint64_t materialSetHash = 0;
  uint32_t tileID = 0;          // physical cell / spatial tile used for static merging
  uint8_t  alphaMode = 0;       // 0 opaque, 1 alpha-mask, 2 alpha-blend
  bool     twoSided = false;
  bool     isStatic = true;
  bool     hasSkinOrMorph = false;
  bool     hasUnsupportedAttributes = false; // e.g. vertex color / second UV beyond sample support
};

struct MergePlannerConfig {
  uint32_t clusterSize = 128;            // triangles per cluster
  uint32_t minClusterTriangles = 1024;   // geometry below this is too small to build its own DAG
  uint32_t mergeMinTriangles = 1024;     // merged group must reach this to be worth a DAG
  uint32_t mergeMaxTriangles = 8192;     // hard cap per merged geometry
  uint32_t maxClustersPerGroup = 32;     // informational: max clusters per group (32 * clusterSize)
};

enum class GeometryPath : uint8_t {
  ClusterDag = 0,       // build/reuse a cluster DAG for this geometry as-is
  InstanceOnly = 1,     // keep instanced MDI path, do not cluster
  MergeThenCluster = 2, // statically merge into a tile+material group, then build one DAG
  Skip = 3,             // unsupported content (transparent/dynamic/skinned/...)
};

struct MergeGroup {
  uint32_t tileID = 0;
  uint64_t materialSetHash = 0;
  uint8_t  alphaMode = 0;
  bool     twoSided = false;
  std::vector<uint32_t> geometryIDs; // sorted ascending
  uint64_t triangleCount = 0;
  uint64_t vertexCount = 0;
  uint32_t clusterCountEstimate = 0; // ceil(triangleCount / clusterSize)
};

struct MergePlan {
  std::vector<GeometryPath> paths;     // same order/size as input metas
  std::vector<std::string>  skipReasons; // same size as input; empty unless path == Skip
  std::vector<MergeGroup>   groups;    // deterministic order
  uint64_t totalInputTriangles = 0;
  uint64_t totalClusterDagTriangles = 0;
  uint64_t totalMergedTriangles = 0;
  uint64_t totalInstanceOnlyTriangles = 0;
};

// Deterministic: same input -> identical plan (groups sorted by key, geometryIDs sorted).
//
// Per-geometry classification, in order (first match wins):
//   instanceCount == 0            -> Skip "no instances"
//   hasSkinOrMorph                -> Skip "dynamic/skinned geometry"
//   !isStatic                     -> Skip "non-static geometry"
//   hasUnsupportedAttributes      -> Skip "unsupported vertex attributes"
//   alphaMode == 2                -> Skip "alpha-blend transparency unsupported"
//   alphaMode > 2                 -> Skip "unknown alpha mode"
//   triangleCount == 0            -> Skip "empty geometry"
//   triangleCount >= minClusterTriangles -> ClusterDag
//   otherwise                     -> small merge candidate
//
// Merge policy for small candidates:
//   - bucket by (tileID, materialSetHash, alphaMode, twoSided);
//   - within a bucket visit geometryIDs in ascending order and greedily fill packs
//     without exceeding mergeMaxTriangles;
//   - a pack with triangleCount >= mergeMinTriangles becomes a MergeGroup and all its
//     members take the MergeThenCluster path; packs below the threshold are dissolved
//     and their members fall back to InstanceOnly.
// The greedy fill is intentionally simple and does not rebalance packs to cross the
// threshold (e.g. it never moves a geometry to a later pack so that an earlier pack
// reaches mergeMinTriangles): ascending-ID filling keeps the plan deterministic and
// easy to reproduce, at the cost of possibly leaving a few small packs unmerged.
// A single geometry larger than mergeMaxTriangles (only possible when
// mergeMaxTriangles < minClusterTriangles) is never packed and stays InstanceOnly.
//
// Config is normalized before use: clusterSize >= 1, mergeMinTriangles >= clusterSize,
// mergeMaxTriangles >= mergeMinTriangles. minClusterTriangles is used as-is
// (0 means "every non-empty geometry gets its own DAG").
MergePlan buildMergePlan(std::span<const GeometryMeta> metas, const MergePlannerConfig& config = {});

// Covers empty input, large/shared geometries, merging above threshold, dissolving
// below threshold, all Skip reasons, the mergeMaxTriangles cap, group ordering,
// config clamping, determinism and totals consistency.
bool runMergePlannerSelfTest(std::string* error = nullptr);

} // namespace fvm
