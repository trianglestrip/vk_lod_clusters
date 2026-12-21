#include "cluster_merge_planner.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <tuple>
#include <utility>

namespace fvm
{
namespace
{

// (tileID, materialSetHash, alphaMode, twoSided)
using GroupKey = std::tuple<uint32_t, uint64_t, uint8_t, bool>;

struct NormalizedConfig
{
  uint32_t clusterSize         = 128;
  uint32_t minClusterTriangles = 1024;
  uint32_t mergeMinTriangles   = 1024;
  uint32_t mergeMaxTriangles   = 8192;
};

NormalizedConfig normalizeConfig(const MergePlannerConfig& config)
{
  NormalizedConfig result;
  result.clusterSize         = std::max<uint32_t>(config.clusterSize, 1u);
  result.minClusterTriangles = config.minClusterTriangles;
  result.mergeMinTriangles   = std::max(config.mergeMinTriangles, result.clusterSize);
  result.mergeMaxTriangles   = std::max(config.mergeMaxTriangles, result.mergeMinTriangles);
  return result;
}

uint32_t estimateClusterCount(uint64_t triangles, uint32_t clusterSize)
{
  // Division form avoids overflowing triangles + clusterSize - 1 for huge inputs.
  const uint64_t clusters = triangles / clusterSize + (triangles % clusterSize != 0 ? 1 : 0);
  return static_cast<uint32_t>(std::min<uint64_t>(clusters, 0xFFFFFFFFull));
}

uint32_t firstGeometryID(const MergeGroup& group)
{
  return group.geometryIDs.empty() ? 0u : group.geometryIDs.front();
}

bool mergeGroupLess(const MergeGroup& a, const MergeGroup& b)
{
  if(a.tileID != b.tileID)
    return a.tileID < b.tileID;
  if(a.materialSetHash != b.materialSetHash)
    return a.materialSetHash < b.materialSetHash;
  if(a.alphaMode != b.alphaMode)
    return a.alphaMode < b.alphaMode;
  if(a.twoSided != b.twoSided)
    return a.twoSided < b.twoSided;
  return firstGeometryID(a) < firstGeometryID(b);
}

bool equalGroups(const std::vector<MergeGroup>& a, const std::vector<MergeGroup>& b)
{
  if(a.size() != b.size())
    return false;
  for(size_t i = 0; i < a.size(); ++i)
  {
    const MergeGroup& x = a[i];
    const MergeGroup& y = b[i];
    if(x.tileID != y.tileID || x.materialSetHash != y.materialSetHash || x.alphaMode != y.alphaMode
       || x.twoSided != y.twoSided || x.geometryIDs != y.geometryIDs || x.triangleCount != y.triangleCount
       || x.vertexCount != y.vertexCount || x.clusterCountEstimate != y.clusterCountEstimate)
      return false;
  }
  return true;
}

} // namespace

MergePlan buildMergePlan(std::span<const GeometryMeta> metas, const MergePlannerConfig& config)
{
  const NormalizedConfig cfg = normalizeConfig(config);

  MergePlan plan;
  plan.paths.assign(metas.size(), GeometryPath::Skip);
  plan.skipReasons.resize(metas.size());

  // Small candidates, bucketed by merge key. std::map keeps iteration deterministic.
  std::map<GroupKey, std::vector<size_t>> smallByKey;

  // ---- 1) per-geometry classification (first matching rule wins) ----
  for(size_t i = 0; i < metas.size(); ++i)
  {
    const GeometryMeta& meta = metas[i];
    plan.totalInputTriangles += meta.triangleCount;

    const char* skipReason = nullptr;
    if(meta.instanceCount == 0)
      skipReason = "no instances";
    else if(meta.hasSkinOrMorph)
      skipReason = "dynamic/skinned geometry";
    else if(!meta.isStatic)
      skipReason = "non-static geometry";
    else if(meta.hasUnsupportedAttributes)
      skipReason = "unsupported vertex attributes";
    else if(meta.alphaMode == 2)
      skipReason = "alpha-blend transparency unsupported";
    else if(meta.alphaMode > 2)
      skipReason = "unknown alpha mode";
    else if(meta.triangleCount == 0)
      skipReason = "empty geometry";

    if(skipReason != nullptr)
    {
      plan.paths[i]       = GeometryPath::Skip;
      plan.skipReasons[i] = skipReason;
      continue;
    }

    if(meta.triangleCount >= cfg.minClusterTriangles)
    {
      plan.paths[i] = GeometryPath::ClusterDag;
      plan.totalClusterDagTriangles += meta.triangleCount;
      continue;
    }

    smallByKey[GroupKey{meta.tileID, meta.materialSetHash, meta.alphaMode, meta.twoSided}].push_back(i);
  }

  // ---- 2) greedy packing per (tile, material, alphaMode, twoSided) bucket ----
  for(const auto& [key, bucket] : smallByKey)
  {
    const uint32_t keyTileID          = std::get<0>(key);
    const uint64_t keyMaterialSetHash = std::get<1>(key);
    const uint8_t  keyAlphaMode       = std::get<2>(key);
    const bool     keyTwoSided        = std::get<3>(key);

    std::vector<size_t> indices = bucket;
    std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
      const uint32_t idA = metas[a].geometryID;
      const uint32_t idB = metas[b].geometryID;
      if(idA != idB)
        return idA < idB;
      return a < b; // duplicate IDs: keep input order, still deterministic
    });

    std::vector<size_t> pack;
    uint64_t            packTriangles = 0;

    auto emitPack = [&]() {
      if(pack.empty())
        return;

      // Packs only exceed the cap when they hold a single geometry that is itself larger
      // than mergeMaxTriangles (possible only when mergeMaxTriangles < minClusterTriangles);
      // such a pack must not be merged. Packs below mergeMinTriangles are dissolved as well.
      // This greedy fill deliberately does not rebalance across packs: filling in ascending
      // geometryID order up to mergeMaxTriangles, then dropping sub-threshold packs, keeps
      // the result deterministic and reproducible.
      if(packTriangles < cfg.mergeMinTriangles || packTriangles > cfg.mergeMaxTriangles)
      {
        for(size_t index : pack)
        {
          plan.paths[index] = GeometryPath::InstanceOnly;
          plan.totalInstanceOnlyTriangles += metas[index].triangleCount;
        }
        pack.clear();
        packTriangles = 0;
        return;
      }

      MergeGroup group;
      group.tileID          = keyTileID;
      group.materialSetHash = keyMaterialSetHash;
      group.alphaMode       = keyAlphaMode;
      group.twoSided        = keyTwoSided;
      group.geometryIDs.reserve(pack.size());
      for(size_t index : pack)
      {
        group.geometryIDs.push_back(metas[index].geometryID);
        group.triangleCount += metas[index].triangleCount;
        group.vertexCount += metas[index].vertexCount;
        plan.paths[index] = GeometryPath::MergeThenCluster;
      }
      group.clusterCountEstimate = estimateClusterCount(group.triangleCount, cfg.clusterSize);
      plan.totalMergedTriangles += group.triangleCount;
      plan.groups.push_back(std::move(group));

      pack.clear();
      packTriangles = 0;
    };

    for(size_t index : indices)
    {
      const uint64_t triangles = metas[index].triangleCount;

      if(triangles > cfg.mergeMaxTriangles)
      {
        // Never merge a single oversized small geometry; it stays instanced.
        emitPack();
        plan.paths[index] = GeometryPath::InstanceOnly;
        plan.totalInstanceOnlyTriangles += triangles;
        continue;
      }

      if(!pack.empty() && packTriangles + triangles > cfg.mergeMaxTriangles)
        emitPack();

      pack.push_back(index);
      packTriangles += triangles;
    }
    emitPack();
  }

  // ---- 3) deterministic group order ----
  std::sort(plan.groups.begin(), plan.groups.end(), mergeGroupLess);

  return plan;
}

bool runMergePlannerSelfTest(std::string* error)
{
  auto expect = [error](bool condition, const char* what) {
    if(condition)
      return true;
    if(error != nullptr)
      *error = std::string("merge planner self-test failed: ") + what;
    return false;
  };

  auto makeMeta = [](uint32_t id, uint64_t triangles, uint32_t instances, uint32_t tile, uint64_t material) {
    GeometryMeta meta;
    meta.geometryID      = id;
    meta.triangleCount   = triangles;
    meta.vertexCount     = triangles; // one vertex per triangle keeps expectations simple
    meta.instanceCount   = instances;
    meta.tileID          = tile;
    meta.materialSetHash = material;
    return meta;
  };

  auto planOf = [](const std::vector<GeometryMeta>& metas, const MergePlannerConfig& config = {}) {
    return buildMergePlan(std::span<const GeometryMeta>(metas), config);
  };

  auto allPathsAre = [&](const MergePlan& plan, GeometryPath path) {
    for(GeometryPath p : plan.paths)
    {
      if(p != path)
        return false;
    }
    return true;
  };

  // ---- empty input ----
  {
    const MergePlan plan = buildMergePlan(std::span<const GeometryMeta>());
    if(!expect(plan.paths.empty(), "empty input must produce no paths"))
      return false;
    if(!expect(plan.skipReasons.empty(), "empty input must produce no skip reasons"))
      return false;
    if(!expect(plan.groups.empty(), "empty input must produce no groups"))
      return false;
    if(!expect(plan.totalInputTriangles == 0 && plan.totalClusterDagTriangles == 0 && plan.totalMergedTriangles == 0
                     && plan.totalInstanceOnlyTriangles == 0,
                 "empty input must produce zero totals"))
      return false;
  }

  // ---- large geometry, and shared instances of a large geometry, both get their own DAG ----
  {
    std::vector<GeometryMeta> metas{makeMeta(42, 5000, 1, 3, 0xabc), makeMeta(43, 20000, 64, 4, 0xdef)};
    const MergePlan          plan = planOf(metas);
    if(!expect(allPathsAre(plan, GeometryPath::ClusterDag), "large geometries must take the ClusterDag path"))
      return false;
    if(!expect(plan.groups.empty(), "large geometries must not create merge groups"))
      return false;
    if(!expect(plan.totalClusterDagTriangles == 25000, "large geometries must be counted in totalClusterDagTriangles"))
      return false;
    if(!expect(plan.totalInputTriangles == 25000, "totalInputTriangles must include large geometries"))
      return false;
  }

  // ---- four small opaque geometries in one tile/material bucket reach the threshold ----
  {
    std::vector<GeometryMeta> metas{makeMeta(4, 300, 1, 0, 7), makeMeta(2, 300, 1, 0, 7), makeMeta(3, 300, 1, 0, 7),
                                    makeMeta(1, 300, 2, 0, 7)};
    const MergePlan          plan = planOf(metas);
    if(!expect(plan.groups.size() == 1, "four small geometries above threshold must form exactly one group"))
      return false;
    const MergeGroup& group = plan.groups.front();
    if(!expect(group.geometryIDs == std::vector<uint32_t>{1, 2, 3, 4}, "group geometryIDs must be sorted ascending"))
      return false;
    if(!expect(group.tileID == 0 && group.materialSetHash == 7 && group.alphaMode == 0 && !group.twoSided,
               "group must carry the merge key"))
      return false;
    if(!expect(group.triangleCount == 1200, "group triangleCount must sum its members"))
      return false;
    if(!expect(group.vertexCount == 1200, "group vertexCount must sum its members"))
      return false;
    if(!expect(group.clusterCountEstimate == 10, "clusterCountEstimate must be ceil(1200 / 128) == 10"))
      return false;
    if(!expect(allPathsAre(plan, GeometryPath::MergeThenCluster), "group members must take the MergeThenCluster path"))
      return false;
    if(!expect(plan.totalMergedTriangles == 1200, "totalMergedTriangles must sum emitted groups"))
      return false;
  }

  // ---- small geometries below the threshold stay instanced ----
  {
    std::vector<GeometryMeta> metas{makeMeta(1, 100, 1, 0, 7), makeMeta(2, 100, 1, 0, 7)};
    const MergePlan          plan = planOf(metas);
    if(!expect(plan.groups.empty(), "sub-threshold pack must not emit a group"))
      return false;
    if(!expect(allPathsAre(plan, GeometryPath::InstanceOnly), "sub-threshold members must be InstanceOnly"))
      return false;
    if(!expect(plan.totalInstanceOnlyTriangles == 200, "sub-threshold members must be counted as instance-only"))
      return false;
    if(!expect(plan.totalMergedTriangles == 0, "dissolved pack must not contribute merged triangles"))
      return false;
  }

  // ---- skip reasons ----
  {
    std::vector<GeometryMeta> metas;

    GeometryMeta noInstances = makeMeta(1, 500, 0, 0, 1);
    metas.push_back(noInstances);

    GeometryMeta skinned = makeMeta(2, 500, 1, 0, 1);
    skinned.hasSkinOrMorph = true;
    metas.push_back(skinned);

    GeometryMeta dynamic = makeMeta(3, 500, 1, 0, 1);
    dynamic.isStatic     = false;
    metas.push_back(dynamic);

    GeometryMeta unsupported = makeMeta(4, 500, 1, 0, 1);
    unsupported.hasUnsupportedAttributes = true;
    metas.push_back(unsupported);

    GeometryMeta blend = makeMeta(5, 500, 1, 0, 1);
    blend.alphaMode    = 2;
    metas.push_back(blend);

    GeometryMeta unknownAlpha = makeMeta(6, 500, 1, 0, 1);
    unknownAlpha.alphaMode    = 3;
    metas.push_back(unknownAlpha);

    GeometryMeta empty = makeMeta(7, 0, 1, 0, 1);
    metas.push_back(empty);

    const MergePlan plan = planOf(metas);
    if(!expect(allPathsAre(plan, GeometryPath::Skip), "unsupported geometries must take the Skip path"))
      return false;

    const char* expectedReasons[] = {"no instances", "dynamic/skinned geometry", "non-static geometry",
                                     "unsupported vertex attributes", "alpha-blend transparency unsupported",
                                     "unknown alpha mode", "empty geometry"};
    for(size_t i = 0; i < metas.size(); ++i)
    {
      if(!expect(!plan.skipReasons[i].empty(), "skipped geometry must have a non-empty skip reason"))
        return false;
      if(!expect(plan.skipReasons[i] == expectedReasons[i], "skip reason text must match the documented rule"))
        return false;
    }
    if(!expect(plan.totalInputTriangles == 3000, "totalInputTriangles must include skipped geometry"))
      return false;
    if(!expect(plan.totalClusterDagTriangles == 0 && plan.totalMergedTriangles == 0
                     && plan.totalInstanceOnlyTriangles == 0,
                 "skipped geometry must not contribute to any path total"))
      return false;
  }

  // ---- mergeMaxTriangles cap: the fifth geometry opens a separate pack ----
  {
    MergePlannerConfig config;
    config.mergeMaxTriangles = 4096; // still >= mergeMinTriangles (1024)

    std::vector<GeometryMeta> metas{makeMeta(1, 1000, 1, 0, 1), makeMeta(2, 1000, 1, 0, 1), makeMeta(3, 1000, 1, 0, 1),
                                    makeMeta(4, 1000, 1, 0, 1), makeMeta(5, 1000, 1, 0, 1)};
    const MergePlan          plan = planOf(metas, config);
    if(!expect(plan.groups.size() == 1, "only the first pack reaches the merge threshold"))
      return false;
    const MergeGroup& group = plan.groups.front();
    if(!expect(group.geometryIDs == std::vector<uint32_t>{1, 2, 3, 4}, "cap must split the fifth geometry into its own pack"))
      return false;
    if(!expect(group.triangleCount == 4000, "pack must hold 4 * 1000 triangles"))
      return false;
    if(!expect(group.triangleCount <= config.mergeMaxTriangles, "group must respect mergeMaxTriangles"))
      return false;
    if(!expect(plan.paths[4] == GeometryPath::InstanceOnly, "sub-threshold separate pack must fall back to InstanceOnly"))
      return false;
    for(size_t i = 0; i < 4; ++i)
    {
      if(!expect(plan.paths[i] == GeometryPath::MergeThenCluster, "packed members must be MergeThenCluster"))
        return false;
    }
    if(!expect(plan.totalMergedTriangles == 4000 && plan.totalInstanceOnlyTriangles == 1000,
               "cap test totals must match the emitted group and the leftover"))
      return false;
  }

  // ---- group order and key separation (tileID, alphaMode, twoSided) ----
  {
    std::vector<GeometryMeta> metas{makeMeta(10, 600, 1, 9, 1), makeMeta(11, 600, 1, 9, 1), // tile 9 opaque
                                    makeMeta(20, 600, 1, 2, 1), makeMeta(21, 600, 1, 2, 1), // tile 2 opaque
                                    makeMeta(30, 600, 1, 2, 1), makeMeta(31, 600, 1, 2, 1), // tile 2 alpha-mask
                                    makeMeta(40, 600, 1, 9, 1), makeMeta(41, 600, 1, 9, 1)}; // tile 9 two-sided
    metas[4].alphaMode = 1;
    metas[5].alphaMode = 1;
    metas[6].twoSided  = true;
    metas[7].twoSided  = true;

    const MergePlan plan = planOf(metas);
    if(!expect(plan.groups.size() == 4, "distinct tiles/alpha modes/twoSided flags must form distinct groups"))
      return false;
    if(!expect(plan.groups[0].tileID == 2 && plan.groups[0].alphaMode == 0, "groups must be sorted by tileID then alphaMode"))
      return false;
    if(!expect(plan.groups[1].tileID == 2 && plan.groups[1].alphaMode == 1, "groups must be sorted by tileID then alphaMode"))
      return false;
    if(!expect(plan.groups[2].tileID == 9 && plan.groups[2].alphaMode == 0 && !plan.groups[2].twoSided,
               "groups must be sorted by tileID, then twoSided (false first)"))
      return false;
    if(!expect(plan.groups[3].tileID == 9 && plan.groups[3].alphaMode == 0 && plan.groups[3].twoSided,
               "two-sided geometries must be split into their own group"))
      return false;
    if(!expect(plan.groups[3].geometryIDs == std::vector<uint32_t>{40, 41}, "two-sided group must contain only its members"))
      return false;
  }

  // ---- config clamping ----
  {
    MergePlannerConfig config;
    config.clusterSize         = 0; // clamped to 1
    config.minClusterTriangles = 100;
    config.mergeMinTriangles   = 100;
    config.mergeMaxTriangles   = 1000;
    std::vector<GeometryMeta> metas{makeMeta(1, 60, 1, 0, 1), makeMeta(2, 60, 1, 0, 1)};
    const MergePlan          plan = planOf(metas, config);
    if(!expect(plan.groups.size() == 1, "clusterSize == 0 must be clamped and merging must still work"))
      return false;
    if(!expect(plan.groups[0].clusterCountEstimate == 120, "clusterSize must clamp to 1 for clusterCountEstimate"))
      return false;
  }
  {
    MergePlannerConfig config;
    config.minClusterTriangles = 4096;
    config.mergeMinTriangles   = 1024;
    config.mergeMaxTriangles   = 2048;
    std::vector<GeometryMeta> metas{makeMeta(1, 3000, 1, 0, 1)};
    const MergePlan          plan = planOf(metas, config);
    if(!expect(plan.paths[0] == GeometryPath::InstanceOnly, "single small geometry above the cap must stay InstanceOnly"))
      return false;
    if(!expect(plan.groups.empty(), "single small geometry above the cap must not emit a group"))
      return false;
  }
  {
    MergePlannerConfig config;
    config.mergeMinTriangles = 2000;
    config.mergeMaxTriangles = 500; // clamped up to mergeMinTriangles
    std::vector<GeometryMeta> metas{makeMeta(1, 1000, 1, 0, 1), makeMeta(2, 1000, 1, 0, 1)};
    const MergePlan          plan = planOf(metas, config);
    if(!expect(plan.groups.size() == 1, "mergeMaxTriangles must clamp to at least mergeMinTriangles"))
      return false;
    if(!expect(plan.groups[0].triangleCount == 2000, "clamped cap must allow a 2000 triangle group"))
      return false;
  }

  // ---- totals consistency on a mixed scene, and determinism ----
  {
    std::vector<GeometryMeta> metas{makeMeta(0, 5000, 4, 0, 1), // large -> ClusterDag
                                    makeMeta(1, 400, 1, 0, 1),  // small, merged
                                    makeMeta(2, 400, 1, 0, 1),  // small, merged
                                    makeMeta(3, 400, 1, 0, 1),  // small, merged
                                    makeMeta(4, 100, 1, 0, 1),  // small, merged
                                    makeMeta(5, 100, 1, 1, 2),  // small, alone -> InstanceOnly
                                    makeMeta(6, 250, 1, 0, 1)}; // alpha blend -> Skip
    metas[6].alphaMode = 2;

    const MergePlan plan  = planOf(metas);
    const MergePlan again = planOf(metas);

    if(!expect(plan.paths == again.paths, "determinism: paths must be identical across calls"))
      return false;
    if(!expect(plan.skipReasons == again.skipReasons, "determinism: skipReasons must be identical across calls"))
      return false;
    if(!expect(equalGroups(plan.groups, again.groups), "determinism: groups must be identical across calls"))
      return false;
    if(!expect(plan.totalInputTriangles == again.totalInputTriangles
                     && plan.totalClusterDagTriangles == again.totalClusterDagTriangles
                     && plan.totalMergedTriangles == again.totalMergedTriangles
                     && plan.totalInstanceOnlyTriangles == again.totalInstanceOnlyTriangles,
                 "determinism: totals must be identical across calls"))
      return false;

    uint64_t input = 0, dag = 0, merged = 0, instanced = 0;
    for(size_t i = 0; i < metas.size(); ++i)
    {
      input += metas[i].triangleCount;
      switch(plan.paths[i])
      {
        case GeometryPath::ClusterDag:
          dag += metas[i].triangleCount;
          break;
        case GeometryPath::MergeThenCluster:
          merged += metas[i].triangleCount;
          break;
        case GeometryPath::InstanceOnly:
          instanced += metas[i].triangleCount;
          break;
        case GeometryPath::Skip:
          break;
      }
    }
    if(!expect(plan.totalInputTriangles == input, "totals: totalInputTriangles must match the input sum"))
      return false;
    if(!expect(plan.totalClusterDagTriangles == dag, "totals: totalClusterDagTriangles must match ClusterDag members"))
      return false;
    if(!expect(plan.totalMergedTriangles == merged, "totals: totalMergedTriangles must match MergeThenCluster members"))
      return false;
    if(!expect(plan.totalInstanceOnlyTriangles == instanced, "totals: totalInstanceOnlyTriangles must match InstanceOnly members"))
      return false;
    if(!expect(dag + merged + instanced <= input, "totals: path sums must not exceed totalInputTriangles"))
      return false;
    if(!expect(plan.totalMergedTriangles == 1300, "totals: mixed scene merged triangles must be 1300"))
      return false;

    uint64_t groupTriangles = 0;
    for(const MergeGroup& group : plan.groups)
    {
      if(!expect(!group.geometryIDs.empty(), "group must not be empty"))
        return false;
      if(!expect(std::is_sorted(group.geometryIDs.begin(), group.geometryIDs.end()), "group geometryIDs must be sorted"))
        return false;
      if(!expect(group.triangleCount >= MergePlannerConfig{}.mergeMinTriangles
                       && group.triangleCount <= MergePlannerConfig{}.mergeMaxTriangles,
                   "group triangleCount must stay within [mergeMinTriangles, mergeMaxTriangles]"))
        return false;
      if(!expect(group.clusterCountEstimate
                     == (group.triangleCount + MergePlannerConfig{}.clusterSize - 1) / MergePlannerConfig{}.clusterSize,
                 "group clusterCountEstimate must be ceil(triangleCount / clusterSize)"))
        return false;
      groupTriangles += group.triangleCount;
    }
    if(!expect(groupTriangles == plan.totalMergedTriangles, "totals: group triangles must sum to totalMergedTriangles"))
      return false;
  }

  return true;
}

} // namespace fvm
