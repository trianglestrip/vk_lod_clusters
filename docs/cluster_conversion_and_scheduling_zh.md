# vk_lod_clusters 分析：Cluster 转换、流式调度与适用模型条件

> 分析对象：`D:\gitProject\vk_lod_clusters`（clone 自 `nvpro-samples/vk_lod_clusters`，commit `5da505b`，Apache-2.0）。
> 目的：弄清它的 cluster 离线转换链路和运行时调度链路，并给出后续把模型转成 cluster 数据的准入条件。
> 所有结论均以本快照源码/文档为依据，代码位置用相对链接标出。

## 0. 一页总结

1. **转换是完全自动的离线管线**：glTF（仅带索引三角形）→ 按 accessor 指针 + 材质集哈希 + 简化覆盖哈希去重 → 每个唯一几何用 meshoptimizer `clodBuild` 迭代“切 cluster → 分 group → 简化”直到只剩 1 个 cluster，形成 DAG → 每组建 LOD 空间层级树 → 压缩 → `.nvsngeo` 缓存。
2. **实现里已经自带了一套完整的“流式调度”**：设备端逐帧遍历 DAG 时把缺失的 group 写入 load 请求列表、按访问年龄写 unload 候选；CPU 端按静态每帧上限和显存预算执行加载/卸载，再回写 patch。没有 CPU 逐实例遍历，也没有基于帧时间的闭环控制。
3. **真正的调度缺口是优先级**：load 请求按遍历顺序（可选按相机距离排序实例，默认关）先到先得；没有按屏幕面积/中心/可见性排序，也没有类似 fbxViewer 的 tile 激活、成本上限或帧时间反馈。文档自己也写了“按相机距离排序实例能改善加载优先级”。
4. **纳入当前 viewer 的话**，建议：保留 GPU 侧 DAG 遍历/流式，把 `maxLoads`/传输字节交给现有 `BudgetController` 控制，给 load 请求加优先级，拾取/属性用 instanceID+clusterID 映射，交互期调高 `--loderror` 或走小件代理。
5. **哪些模型能转 cluster**：硬条件（可转）与收益条件（值得转）不同。硬条件见 §4.1；收益上，默认 128 三角/cluster，至少要有几百到上千三角、静态、不透明或 alpha-mask、且最好多实例共享同一几何；微小唯一网格、透明混合、蒙皮动画模型不适合。

---

## 1. 总体数据流

```
离线（fbx2fvm / 本样例的 Scene::loadGLTF）
  glTF 节点/网格
    ├─ 过滤：非索引三角形、alpha blend、名字匹配 skip 规则 → 不转
    ├─ 几何去重（accessor 指针 + 材质集哈希 + simplifyOverrides 哈希）→ 唯一几何
    └─ 每个唯一几何：
         clodBuild：clusterize → partition(group) → simplify(group) → 循环到单 cluster
         → storeGroup（组数据/状态位/每 cluster 偏移）
         → buildGeometryLodOverlap（细/粗重叠组表，hit-streaming 用）
         → buildGeometryLodHierarchy（每 LOD 级空间树 + 顶部 root）
         → 压缩（meshlet 编码 + 位置/UV 丢最低位 + 材质调色板）
         → 缓存 .nvsngeo
运行时（Vulkan renderer）
  init：每个几何最低细节 group 常驻；其余 group 按需流式
  每帧：
    1. cmdBeginFrame：回收已完成卸载、应用已完成请求/上传任务
    2. cmdPreTraversal：应用流式 patch（group 地址/驻留表）
    3. 实例预处理（可选按距离排序）
    4. traversal_init：实例视锥/像素尺寸/Hi-Z 剔除 → 入队根节点
    5. traversal_run / traversal_run_groups（持久/多趟 kernel）：
         按角误差遍历 DAG → 输出可见 cluster；缺失 group 写 load 请求；记录年龄
    6. post traversal：年龄过滤写 unload 候选；GPU 提交读回
    7. 光栅（mesh shader 或 compute 软光栅）或光追绘制；Hi-Z 更新
    8. CPU 下一帧 readback：按预算执行 load/unload → 下一帧 patch 生效
```

---

## 2. Cluster 转换链路

### 2.1 输入与过滤（[scene_gltf.cpp](../src/scene_gltf.cpp)）

- 只接受 **带索引的三角形图元**（`isSupportedPrimitiveGLTF`：`primitive_type_triangles` + `indices != nullptr` + `attributes_count != 0`，[scene_gltf.cpp:198-204](../src/scene_gltf.cpp#L198-L204)）。三角带/扇形、非索引图元直接跳过。
- 支持的顶点属性（[scene_gltf.cpp:1318-1356](../src/scene_gltf.cpp#L1318-L1356)）：`POSITION`、`NORMAL`、`TANGENT`、`TEXCOORD_0`、`TEXCOORD_1`；`enabledAttributes` 默认只开 normal（`--attributes 1`），需要贴图时用 `--attributes 7`（normal+tex0）等。**顶点色等属性不读取**。
- 节点/材质过滤：`--skipnodes`、`--skipmeshes`、`--skipmaterials`（正则）；`--skipmaterials` 匹配“首材质名”。
- 透明：**alpha blend 默认直接跳过**（`skipAlphaBlended = true`，[scene.hpp:276](../src/scene.hpp#L276)、[scene_gltf.cpp:966-973](../src/scene_gltf.cpp#L966-L973)）；alpha mask 默认保留（`skipAlphaMasked = false`），并在 cluster/三角形状态位里记录 `CLUSTER_STATE_ALPHAMASKED`。双面（`double_sided`）同样记录 `CLUSTER_STATE_TWOSIDED`。
- 贴图：默认 `enableTexturedMaterials = false`；开启 `--texturedmaterials 1` 后读 base-color（以及可选 normal map，`--skipnormalmaps`），贴图在初始化时按 `--maxtexturemegabytes` 预算一次性加载，**不带流式**（[docs/materials.md](materials.md)）。
- 蒙皮/变形/动画：代码未读取 glTF skin、morph target、animation，只使用节点层级变换矩阵与网格几何。若输入 glTF 带这些数据，会被当成静态几何（结果不对），因此**动态模型不应走这条管线**。
- 节点变换：沿父链累乘 local matrix；支持 `EXT_mesh_gpu_instancing`（TRANSLATION/ROTATION/SCALE）生成实例，且 meshopt 压缩的 bufferView 不允许用于该扩展（[scene_gltf.cpp:381-383](../src/scene_gltf.cpp#L381-L383)）。

### 2.2 几何去重与实例（[scene_gltf.cpp:568-708](../src/scene_gltf.cpp#L568-L708)）

- 去重 key = 该 mesh 各受支持图元的 **POSITION/NORMAL/索引/TEXCOORD accessor 指针地址** + 材质集哈希（`primSlots` + 材质是否 alphaMasked/twoSided + 槽数）+ `simplifyOverrides` 命中哈希。
  - 含义：只有引用**同一 accessor**（以及同结构材质、同简化配置）的 mesh 才会共享几何；内容相同但 accessor 不同的 mesh 不会自动合并。
- 实例记录：`geometryID` + `materialSetID` + 世界矩阵。材质 ID 随实例走，所以同一几何可被不同材质实例复用。材质集按内容去重。
- 每个唯一几何只处理一次；多线程按三角形数从大到小调度（[scene_gltf.cpp:743-750](../src/scene_gltf.cpp#L743-L750)）。

### 2.3 LOD 构建（[scene_cluster_lod.cpp:674-835](../src/scene_cluster_lod.cpp#L674-L835) + [meshopt_clusterlod.h](../src/meshopt_clusterlod.h)）

`Scene::buildGeometryLod` 配置并调用 `clodBuild`：

1. **初始切 cluster**：`clusterize` 用 `meshopt_buildMeshletsSpatial`（默认 `meshoptPreferRayTracing = true` 时 `cluster_spatial = true`，fill weight 0.5）或 `meshopt_buildMeshletsFlex`（`--meshoptpreferrt 0` 时，split factor 2.0）。每个 cluster 默认上限 **128 三角形 / 128 顶点**（`--clusterconfig 4`），`min_triangles` 为 RT 模式下 32。
2. **分 group**：用 `meshopt_partitionClusters`（空间分区，`partition_spatial = true`，`partition_sort = true`）把 cluster 聚成 group。`clodInfo.partition_size` 会从 `--clustergroupsize`（默认 32）向下调，使最坏情况 `partition_size + partition_size/3 <= clusterGroupSize`（默认变 24，最坏 32 个 cluster/组）。
3. **组内简化**：给每个 group 锁边界（`lockBoundary`），用 meshoptimizer `meshopt_simplify` 按权重（法线 0.5、UV 0.5、切线 0、切线符号 0.2、材质 0.1，均可 CLI / 每 mesh JSON 覆盖）简化到目标 50% 三角形（`lodLevelDecimationFactor = 0.5`）；若简化结果没降到 `simplify_threshold`（0.85）以下，该组标成 terminal（error = FLT_MAX）停止合并。
4. **重复**：对简化后的 cluster 再 `clusterize` → `partition` → `simplify`，直到只剩 1 个 cluster；因此产生 **DAG**（group→generated clusters 的关系不是树）。最后要求 LOD 链根为单 cluster，否则报错退出（[scene_cluster_lod.cpp:801-806](../src/scene_cluster_lod.cpp#L801-L806)）。
5. **误差/包围球**：每个 group 存保守包围球和最大二级误差（quadric error），并做单调化：`error = max(previousError * 1.5, currentError)`（`lodErrorMergePrevious` 1.5）。运行时用“误差/距离”与像素阈值比较（见 §3.3）。
6. **存储**：`storeGroup` 为每 cluster 去重局部顶点、写 cluster 头（16 B，含 3 个 24-bit 偏移：positions/attributes/triangles）、写入组缓冲；材质状态位汇总到 group 级（alphaMasked/twoSided 及其 mixed 位）。
7. **空间层级**：`buildGeometryLodHierarchy` 对每个 LOD 级用 `meshopt_spatialClusterPoints`（preferred width 8，硬上限 32 子节点）把 group 包围球聚成树，再建一个把所有 LOD 级 root 作为子节点的顶层 root；节点 AABB 递归求并（[scene_cluster_lod.cpp:837-1007](../src/scene_cluster_lod.cpp#L837-L1007)）。
8. **重叠表**：`buildGeometryLodOverlap` 按 DAG 建“细/粗重叠组”压缩表（20-bit group 索引），供 hit-streaming/hit LOD 使用（[scene_cluster_lod.cpp:1024](../src/scene_cluster_lod.cpp#L1024)）。
9. **KDOP/AABB**：几何 KDOP 框架覆盖所有 LOD 级的顶点（低 LOD 会把顶点移出原始 hull，所以不能只看原始级），组/几何 bbox 同理；用于实例剔除与流式命中。
10. **输出**：`geometry.triangles/vertexPositions/vertexAttributes` 构建完成后释放；最终留下 group 数据、`lodLevels`、`lodNodes`、overlap 表。

### 2.4 压缩与缓存（[scene_cluster_compression.cpp](../src/scene_cluster_compression.cpp)）

- 默认压缩（`--compressed 1`）：位置和 UV 丢最低 7 位尾数（`compressionPosDropBits = 7` / `compressionTexDropBits = 7`）；三角索引用 `meshopt_encodeMeshlet`（约 3 倍）；多材质三角形用每 cluster 调色板编码。
- 压缩在 CPU 写缓存时做，流式加载时 CPU 解压再上传（`Scene::decompressGroup`）。
- 缓存文件默认 `.nvsngeo`，可内存映射（`--mappedcache 1`，≥2 GiB 缓存强制映射）；文件里有逐几何的输入校验哈希（三角形/顶点数、材质集哈希、简化覆盖哈希），不匹配会重新处理或报错。
- 大场景（原始几何 > `forcepreprocessmegabytes`，默认 2048 MiB）会强制先做一次预处理写缓存；`--processingonly 1` 可在写缓存后退出，`--processingpartial 1` 支持断点续处理；并行线程比例默认 50%，并行处理内存预算默认物理内存 60%；适合离线转换而不是运行时。

### 2.5 数据布局与硬上限（[shaders/shaderio_scene.h](../shaders/shaderio_scene.h)）

| 项目 | 默认/值 | 说明 |
|---|---|---|
| cluster 三角形/顶点 | 128 / 128（`--clusterconfig 4`） | CLI 预设最大 128 三角形 / 256 顶点；`SHADERIO_MAX_CLUSTER_TRIANGLES=256`、`SHADERIO_MAX_CLUSTER_VERTICES=256`，但 packed primitive 路径限制 `1 << PACKED_TRIANGLE_BITS = 128` 三角形，超出加载失败 |
| cluster 组大小 | 32（内部 target 24，最坏 32） | 组是流式加载/驻留单位；`SHADERIO_MAX_GROUP_CLUSTERS=128` |
| 每几何 LOD 级数 | `SHADERIO_MAX_LOD_LEVELS = 32` | 数组、根节点子节点数（最大 32）都按此设计，转换后级数不能超过 32 |
| 层级树节点子节点数 | preferred 8，最大 32 | `SHADERIO_MAX_NODE_CHILDREN=32` |
| 每 cluster 本地材质槽 | 最多 63 | `SHADERIO_MAX_LOCAL_MATERIALS = 63`；默认单材质，`--multimaterials 1` 开启 |
| 重叠表 group 索引 | 20-bit | `SHADERIO_GROUP_OVERLAP_ENTRY_BITS=20` |
| 每帧 traversal/cluster 队列 | `1 << 20`（约 100 万）项 | `--rendertraversalbits` / `--renderclusterbits` 默认 20；溢出被钳制并在 UI 警告 |
| cluster 头 | 16 B，24-bit 组内偏移 | 顶点/三角形数据按 cluster 连续存放 |

---

## 3. 运行时调度（流式 + LOD 选择）

核心文件：[scene_streaming.cpp](../src/scene_streaming.cpp)、[scene_streaming.hpp](../src/scene_streaming.hpp)、[scene_streaming_utils.hpp](../src/scene_streaming_utils.hpp)、[renderer_raster_clusters_lod.cpp](../src/renderer_raster_clusters_lod.cpp)、[shaders/traversal_init.comp.glsl](../shaders/traversal_init.comp.glsl)、[shaders/traversal_run.comp.glsl](../shaders/traversal_run.comp.glsl)、[shaders/traversal_run_groups.comp.glsl](../shaders/traversal_run_groups.comp.glsl)、[shaders/traversal.glsl](../shaders/traversal.glsl)、[shaders/streaming.glsl](../shaders/streaming.glsl)。

### 3.1 初始化与常驻集

- 每个几何的**最低细节 group（LOD 链根部）永久常驻**，在初始化时上传（[scene_streaming.cpp:217-265](../src/scene_streaming.cpp#L217-L265)、[scene_streaming.cpp:394-413](../src/scene_streaming.cpp#L394-L413)）；即使没有流式也有最低细节可画。
- 常驻表 `StreamingResident` 记录所有驻留 group（含持久 group），映射 `geometryID/groupID → group 地址 + cluster 区间`；活跃 group 列表 `activeGroups` 供 shader 迭代，卸载时用尾部元素填补（[scene_streaming_utils.hpp](../src/scene_streaming_utils.hpp) 中 `StreamingResident`）。
- 每个几何存 `streamingGroupAddresses[groupIndex]`：合法地址表示驻留；非法值（最高位置 1）的低位编码“最近一次被请求的帧号”，用于同帧去重请求。

### 3.2 每帧执行顺序

以光栅渲染器为准（[renderer_raster_clusters_lod.cpp:595-834](../src/renderer_raster_clusters_lod.cpp#L595-L834)）：

1. `SceneStreaming::cmdBeginFrame`：回收已完成 update 的卸载存储；处理已完成的 storage/request 任务；按 host 决策准备 `StreamingUpdate`（load/unload patch）。设备上先跑 `stream_update_scene` 应用 patch。
2. 可选实例距离排序（`--instancesorting 1`，默认 **false**）：`traversal_presort.comp.glsl` 算每个实例包围盒最近点到相机的距离，写入 key/value，由 GPU `vrdxCmdSortKeyValue` 基数排序。
3. `traversal_init.comp.glsl`（每实例一线程）：
   - 视锥测试（当前 frame 或上一帧矩阵，两趟剔除模式不同）；
   - 最小像素尺寸剔除（`cullMinPixelSize`，默认 1 px，无损阈值）；
   - Hi-Z 遮挡测试（单趟用上一帧 Hi-Z，两趟第 2 趟用当前帧 Hi-Z）；
   - 两趟剔除 + reject lists（`--twopassculling 1`，默认关；reject lists 默认开）：第 1 趟记录被遮挡但视锥内的实例/节点/组/簇位掩码，第 2 趟只重测可见性，不重跑完整遍历；
   - 通过则把实例对应的几何根节点入队（`lodNodes[0]`），或对“仅需最低细节”走单 cluster 快捷路径。
4. `traversal_run.comp.glsl` / `traversal_run_groups.comp.glsl`：
   - 从根节点按 `TraversalMetric`（包围球 + 误差）和**屏幕角误差阈值**递归展开，直到“足够粗”（`testForTraversal`）或到达 group/cluster 叶子；
   - 节点、组、cluster 都做视锥 + Hi-Z（以及小像素尺寸）剔除；
   - 组内的 cluster 选择按“当前组的误差是否够粗 + 上一级（generating）组的误差是否不够粗”判定，保证无洞/无重叠（拼接条件依赖包围球/误差单调）；
   - 若目标 group 未驻留：把 `(geometryID, groupID)` 写入本帧 load 请求列表（合并到 `maxLoads` 以内，超出的只增加 `loadCounter` 不写）；用 `atomicMax` 更新“最后请求帧号”实现同帧去重；然后停止向下遍历（用当前能用的较粗数据）；
   - 已驻留 group：更新年龄/访问记录，输出 cluster 到屏幕空间分类（硬件 mesh shader / 软件 compute 光栅按阈值分流）。
   - 默认用持久 traversal kernel（`--persistenttraversal 1`）做工作窃取式队列；非持久路径按树深度逐层 dispatch（`m_maxNodeTreeDepth` 趟）。
5. `cmdPostTraversal`：`stream_agefilter_groups.comp.glsl` 扫描活跃 group，按年龄（`--streamingagethreshold`，默认 16 帧）和卸载阈值写 unload 请求；随后把请求 readback 到 host（环形任务队列，最多 3 个在途任务）。
6. 绘制（mesh shader 或 compute 光栅；混合/光追路径另有 BLAS 等）、Hi-Z 更新、统计。

### 3.3 LOD 选择与剔除参数

- 误差判定（[shaders/traversal.glsl:349-374](../shaders/traversal.glsl#L349-L374)）：
  `errorOverDistance = maxQuadricError * uniformScale / max(nearPlane, distance - radius * uniformScale)`，
  当 `errorOverDistance >= errorOverDistanceThreshold * errorScale` 时视为“够粗”（可停止细化）。阈值来自 `--loderror`（默认 1 像素），乘以 projection 系数；组/cluster 共用同一套单调误差，保证 DAG cut 拼接正确。
- `cullMinPixelSize` 默认 1（无损）；`--swrasterthreshold 8`：投影最长边小于 8 像素的 cluster 转 compute 软光栅。
- `errorScale`：光追非主可见实例用 `--cullederrorscale 2`；hit-streaming 额外按 ray cone 收紧；`--adaptiveerror 1` 时按流式 load factor 调整像素误差（<0.70 恢复更细、>0.80 缓慢放宽、>0.95 每帧 ×1.05 救急；默认关，见 [renderer.cpp:600-634](../src/renderer.cpp#L600-L634)）。
- 光追专有（本机 MX550 不可用）：BLAS 共享/合并/缓存、partitioned TLAS、hit-based streaming（用光追命中反向触发邻域细节加载）、path tracing/hybrid。光栅路径才与 MX550 相关。

### 3.4 流式预算与宿主决策（[scene_streaming.cpp:702-1180](../src/scene_streaming.cpp#L702-L1180)）

关键默认值（[scene_streaming_utils.hpp:26-56](../src/scene_streaming_utils.hpp#L26-L56)、[resources.hpp:60-130](../src/resources.hpp#L60-L130)）：`maxPerFrameLoadRequests=128`、`maxPerFrameUnloadRequests=1024`、`maxGroups=65536`、`maxTransferMegaBytes=32`、`maxGeometryMegaBytes=2048`、`maxClasMegaBytes=2048`、`maxBlasCachingMegaBytes=1024`、纹理 `maxTextureMegaBytes=4096`；负值表示按设备本地堆百分比。

Host 决策顺序：

1. `loadCount = min(request.maxLoads, loadCounter)`、`unloadCount = min(maxUnloads, unloadCounter)`。
2. **先卸载**再加载（回收驻留对象与存储）；若 group 被 BLAS 缓存钉住且 load factor < 0.95 则拒绝卸载（RT 路径）并可能排队退休。
3. **按设备请求列表顺序加载**（即遍历顺序，不是按距离/优先级排序）；遇到加载错误/预算不足：小组（`clusterCount < 8`）直接 `break`，大组 `continue` 尝试后面的组；跳过本帧已驻留的 group。
4. 每个候选 group 依次检查：CLAS scratch/allocator（RT）、`canTransfer`（每帧传输预算）、`canStore`（几何存储预算）、`canAllocateGroup`（驻留表上限）；失败则释放已分配资源并跳过/终止。
5. 成功则分配、CPU 解压、追加传输，记录 geometry patch；上传完成后设备端 `stream_update_scene` 生效。
6. **卸载条件**：`ageThreshold = (loadFactor < streamingUnloadThreshold) ? 很大 : streamingAgeThreshold`；默认 `streamingUnloadThreshold = 0` 所以严格按 16 帧未访问卸载；load factor 反映几何存储使用率（`getLoadFactor()`），`--adaptiveerror` 用它调 LOD 误差。

调度特征总结：

| 维度 | 实现 |
|---|---|
| 触发 | GPU 遍历发现的缺失 group；无 CPU 预测/预取 |
| 去重 | `streamingGroupAddresses` 帧标记 `atomicMax`，同帧只请求一次 |
| 优先级 | 遍历顺序 + 请求槽位顺序（可选的实例距离排序是唯一的顺序优化，且默认关）；**无屏幕面积/中心/覆盖度优先级** |
| 预算 | 每帧请求条数、每帧传输字节、几何/CLAS/纹理显存总量（静态阈值）；无帧时间闭环 |
| 卸载 | 访问年龄 + 组/簇/轻量阈值；RT 缓存 BLAS 可能拒绝卸载 |
| 帧延迟 | 请求从设备 readback 到 host 决策、上传、patch 生效跨若干帧（任务环最多 3 个在途；异步传输默认关：`--asynctransfer 0`） |
| 自适应 | 只有 `--adaptiveerror`（基于显存 load factor 调像素误差），不是帧时间控制器 |
| 精细度/实例 | 全部在 GPU 每帧重新决定，CPU 不逐实例遍历；无效画布队列溢出会钳制并警告 |

---

## 4. 什么条件下的模型可以转 cluster

### 4.1 硬条件（代码/数据格式直接决定的）

| 条件 | 要求 | 依据/后果 |
|---|---|---|
| 图元类型 | 带索引三角形 | 非索引、strip/fan 被 `isSupportedPrimitiveGLTF` 跳过（FBX 转换时需先三角化/索引化） |
| 静态性 | 只有节点变换，无蒙皮/变形/动画 | 代码不读 skin/morph/animation；动态模型会被当作静态（错误结果） |
| 透明度 | 不透明或 alpha-mask；**alpha blend 默认不支持** | `skipAlphaBlended=true`，透明实例被跳过；样例没有顺序透明/混合 pass |
| 双面 | 支持（材质状态位） | `twoSided` 写入 cluster/三角形状态位 |
| 属性 | POSITION + 可选 NORMAL/TANGENT/TEXCOORD_0/1 | 其余属性（顶点色等）忽略；默认只开 normal，贴图需 `--attributes` 开 UV 和 `--texturedmaterials` |
| 材质数 | 默认单材质；多材质需 `--multimaterials 1`，每 cluster 最多 63 个本地槽 | 超出会合并到 slot 0 |
| 大小/层级上限 | 每 cluster ≤128 三角形（硬上限 256 字段但 packed 路径 128）；顶点 ≤256；LOD 级数 ≤32；组 cluster ≤128；节点子节点 ≤32 | 超出加载失败/截断；构建必须收敛到单 cluster 根，否则报错退出 |
| 几何规模 | 大场景需离线预处理写 `.nvsngeo`（>2 GiB 原始数据强制），支持断点续处理 | 运行时直接转很慢且占内存 |
| 拓扑/位置 | 位置相同的顶点会被 `meshopt_generatePositionRemap` 视为连接顶点，用于锁边界/分块；开放边界在简化时会被锁定 | 开放/破碎网格简化受限（见 4.2） |
| 输入格式 | 样例只读 glTF/GLB；换成 FVM/FBX 需自己写转换器写入它的 group/DAG 结构（或复用 `meshopt_clusterlod.h` 产出同类数据） | 数据格式与缓存版本校验严格（`geoVersion`） |

### 4.2 收益条件（技术上能转，但值得转吗）

默认参数下 **128 三角形 / cluster、32 cluster / group、每级简化 50%**，据此给经验阈值（注意这些是工程建议，不是代码强制）：

1. **每个唯一几何的三角形数**：
   - < 约 256 三角形：只有 1–2 个 cluster，没有 DAG/多级 LOD 可切，转 cluster 只剩固定开销；
   - 约 1k 三角形（≈8 cluster，1 个组）起才有意义；
   - 上万到百万三角形：收益最大（连续 LOD + 流式 + 亚像素剔除）。
2. **是否多实例共享**：一个几何的 DAG 只建一份，310k 实例共享少量几何时价值很高；**10 万个互不相同的小网格，每个只有几十/几百三角形 → 不建议**，应继续走实例化/合批或只做去重。
3. **屏幕表现**：模型常被近距离大屏显示、或视角变化导致大小差异大、或细碎三角形多（CAD 细面/植被）→ 收益大；始终远处小屏、或平面大三角形 → 收益小。
4. **视觉约束**：
   - 贴图/法线贴图丰富的模型需调 `--simplifyuvweight`/`--simplifynormalweight`（默认 0.5），否则 LOD 远处可能 UV 拉扯/法线变平；
   - 植被等双面薄片用 `--simplifydilatetwosided`（默认开）/ `--simplifydilateall`；细长线状物/薄片简化误差大，效果差；
   - 开放网格边界被锁定，简化率明显低于闭合实体；闭合/流形表面最划算。
5. **动态与透明**：蒙皮动画、形态键、布料等每帧变形 → 不适用（除非先做蒙皮烘焙/多帧缓存）；透明混合 → 样例不支持（需要自研透明路径，或保留现有透明管线）。
6. **显存与目标硬件**：
   - 流式以 group 为单位，最低细节 group 永久常驻；几何预算默认 2 GB、每帧传输 32 MiB；大场景要按目标显存配置；
   - RT 特性（BLAS 共享/缓存、hit-streaming、path tracing）只对 N 卡光追有效；光栅路径需要 mesh shader（`VK_NV_mesh_shader`/`VK_EXT_mesh_shader`）或自己的软光栅回退；本机 MX550 只有光栅 + mesh shader，无 cluster AS/光追。
7. **简化可收敛性**：`simplify_threshold` 很严（0.85）时某些网格简化卡住会被标 terminal 并强制终止；退化的/极薄/非流形网格可能到不了高压缩比，预处理时间也可能很长。

### 4.3 快速判定表

| 模型类别 | 建议 |
|---|---|
| 单个/少量高密度大网格（建筑细部、扫描件、地形） | ✅ 适合（典型 Nanite 场景） |
| 中等数量唯一几何、每件几千~百万三角形、不透明/alpha-mask | ✅ 适合 |
| 大量实例共享少量几何（管网、重复构件） | ✅ 适合（DAG 只建一份；配合实例剔除；小件可继续走实例化） |
| 10 万级唯一小网格（每件几十~几百三角形） | ❌ 不建议直接转 cluster；先去重/合并/实例化，或仅对其中大件转 |
| 透明混合（玻璃、半透明） | ❌ 样例不支持；保留透明路径 |
| 蒙皮/变形/动画模型 | ❌ 不适用 |
| 大平面/低模/简单几何 | ❌ 无 LOD 收益 |
| 开放/破碎/细丝状几何 | ⚠️ 可转但压缩率差，需调简化参数或排除 |
| 顶点色/自定义属性驱动的材质 | ❌ 属性被忽略 |

### 4.4 目前 fbxViewer（FVM）后续接入建议的判定流程

```
对每个唯一几何（去重后）：
  1. 硬过滤：有索引三角形？静态？透明模式？属性是否在支持集？→ 否则走原实例路径
  2. 规模筛选：triangles >= 1024（建议阈值）且能分出 >= 8 个 128T cluster？→ 否则不转
  3. 成本/收益：实例数 * 屏幕占用潜力 vs 预处理/DAG/流式成本
  4. 资产标记建议写入 FVM 元数据：
     - 去重哈希、triangles、vertices、bbox、instance_count
     - alpha_mode(不透明/alpha-mask/alpha-blend)、two_sided
     - skinned/morph 标记、attributes 位掩码、材质槽数
     - cluster_eligible 标志 + 不转的原因码（便于统计）
  5. 预处理结果：cluster/group/LOD 级数/总组数/压缩后字节数/构建耗时，
     超出预算或构建失败则回退到非 cluster 路径并记录原因
```

---

## 5. 若以它为基座叠加 fbxViewer 调度：需要改的点

1. **用现有预算控制器替换静态阈值**：`maxLoads`/`maxTransferBytes`/`maxGeometryBytes` 目前是常量；可由 fbxViewer 的帧时间 p90/中位数 AIMD 控制器在每个 `cmdBeginFrame` 改 `StreamingConfig`（或传给请求/上传逻辑），并保留 `--maxgeomegabytes` 作为硬上限。
2. **接入优先级**：设备端 load 请求顺序即遍历顺序；可以在 host 端对 readback 的 `loadGeometryGroups` 按（相机距离/屏幕投影面积/所属 tile 优先级）排序；或在设备端写请求时按实例/节点优先级分桶。样例已实现 `--instancesorting`（距离排序），可打开做起点，但它只排实例不排 tile/屏幕面积。
3. **驻留/卸载**：现有 age filter 只按 16 帧年龄；要保护当前可见/选中/被拾取的 group，避免可见内容被卸载；对应 fbxViewer 的 selected tile 保护。
4. **交互降载**：样例有 `--loderror` 可调像素误差、`--adaptiveerror`（显存 load factor 驱动）；可在相机移动时调高 `--loderror` 或对大量小件继续用现有 50 px 代理盒/实例化路径。
5. **拾取/属性/可见性**：样例没有拾取、逐实例隐藏、属性查询；需要可见性缓冲（`--visualize 2` 或自己写）输出 `instanceID/geometryID`，再映射回 FVM 的属性表/场景节点；逐实例可见性需要在 traversal_init 或 draw 前加过滤位。
6. **实例化混合**：样例支持几何去重 + `EXT_mesh_gpu_instancing`；大量小件可留在 fbxViewer 现有 GPU 实例路径（单次 MDI），大件走本管线，共用深度/Hi-Z 与预算。不要直接把 10 万唯一小网格全转 cluster。
7. **移植性**：Vulkan + nvpro_core2；本机 MX550 可跑 mesh shader 光栅路径（`VK_EXT_mesh_shader` 支持），但无 RT cluster AS/光追；Iris Xe 连 mesh shader 都没有，需自带软光栅/其他回退。

---

## 6. 源码索引

| 主题 | 位置 |
|---|---|
| LOD 生成理论/选择/空间层级 | [docs/lod_generation.md](lod_generation.md) |
| glTF 加载、过滤、去重、实例化 | [src/scene_gltf.cpp](../src/scene_gltf.cpp) |
| clodBuild 配置、组存储、层级树、重叠表 | [src/scene_cluster_lod.cpp](../src/scene_cluster_lod.cpp) |
| meshoptimizer clusterlod 拷贝 | [src/meshopt_clusterlod.h](../src/meshopt_clusterlod.h) |
| 压缩与解压 | [src/scene_cluster_compression.cpp](../src/scene_cluster_compression.cpp) |
| 流式系统文档 | [docs/streaming.md](streaming.md)、[docs/scene_processing.md](scene_processing.md) |
| 流式宿主实现 | [src/scene_streaming.cpp](../src/scene_streaming.cpp)、[src/scene_streaming.hpp](../src/scene_streaming.hpp)、[src/scene_streaming_utils.hpp](../src/scene_streaming_utils.hpp) |
| 每帧调度/光栅管线 | [src/renderer_raster_clusters_lod.cpp](../src/renderer_raster_clusters_lod.cpp) |
| 实例/LOD 遍历 shader | [shaders/traversal_init.comp.glsl](../shaders/traversal_init.comp.glsl)、[shaders/traversal_run.comp.glsl](../shaders/traversal_run.comp.glsl)、[shaders/traversal_run_groups.comp.glsl](../shaders/traversal_run_groups.comp.glsl)、[shaders/traversal.glsl](../shaders/traversal.glsl) |
| 流式请求/年龄过滤/更新 shader | [shaders/stream_agefilter_groups.comp.glsl](../shaders/stream_agefilter_groups.comp.glsl)、[shaders/streaming.glsl](../shaders/streaming.glsl)、[shaders/stream_update_scene.comp.glsl](../shaders/stream_update_scene.comp.glsl) |
| 默认选项与说明 | [src/lodclusters.cpp](../src/lodclusters.cpp)、[docs/commandline.md](commandline.md)、[src/renderer.hpp](../src/renderer.hpp)、[src/resources.hpp](../src/resources.hpp)、[src/scene.hpp](../src/scene.hpp) |
| 结构体/硬上限 | [shaders/shaderio_scene.h](../shaders/shaderio_scene.h)、[src/scene.hpp](../src/scene.hpp) |
| 两趟剔除/离散 LOD/混合渲染 | [docs/raster_twopass_culling.md](raster_twopass_culling.md)、[docs/raster_discrete_lod.md](raster_discrete_lod.md)、[docs/raster_hybrid.md](raster_hybrid.md) |

## 7. 本机构建记录（2026-12-15）

- 工具链：VS2022 17.14 / MSVC 19.44，CMake 3.31，生成器 `Visual Studio 17 2022` x64。
- nvpro_core2：`D:\gitProject\nvpro_core2`，切到与样例同期的提交 `f2e34bd0fe97768cd3ffd4a2e2b8f8fc30fab8a5`（2026-12-01）。注意不要用 main（2026-12-08 的 `97ba61d`）配本样例，会出现 `nvvk::GBuffer`/`fmt` 等头文件漂移。
- Vulkan SDK：官方安装器从 `vulkan.lunarg.com` 拉远程元数据失败，改为从安装包内嵌 7z 归档手动解出 `Bin`/`Lib`/`Helpers` 到 `C:\VulkanSDK\1.4.341.0`，`Include` 取自 Vulkan-Headers `v1.4.341`、Vulkan-Utility-Libraries `vulkan-sdk-1.4.341.0`（含 `vulkan/utility`、`vk_enum_string_helper.h`）以及 shaderc 头文件。构建时需设置 `VULKAN_SDK=C:\VulkanSDK\1.4.341.0`。
- 配置：`-DUSE_DLSS=OFF`（避免下载 NGX）。关闭 DLSS 后样例有两个头文件缺口，已在本地 `src/resources.cpp` 补 `#include <nvvk/gbuffers.hpp>`、`src/renderer_hybrid_clusters_lod.cpp` 补 `#include <fmt/format.h>`。
- 结果：`build\Release\vk_lod_clusters.exe` 构建成功（nvpro_core2 静态库一并编译），输出在 `_bin\Release\`（含 `shaderc_shared.dll`）；`--help` 正常运行。
- 运行限制：本机 MX550 的 `vulkaninfo` 只有 `VK_EXT/NV_mesh_shader`，没有 `VK_KHR_acceleration_structure`/`ray_tracing_pipeline`/`ray_query`；而当前样例 `main.cpp` 无条件把它们列为必需设备扩展，因此本机在创建 Vulkan 设备时失败，光栅路径也无法启动（需改 `main.cpp` 把 RT 扩展设为可选并跳过 RT 代码路径，或换支持光追的显卡）。
