# FVM 兼容与超显存渐进式：在 vk_lod_clusters 上的扩展方案（设计草案）

> 状态：设计草案（分支 `feature/fvm-clusters-progressive`），Phase 1 内容去重 + Phase 3 帧时预算/粗级优先加载已实现，其余未实现。
> 基线：`nvpro-samples/vk_lod_clusters` commit `5da505b`（Apache-2.0）。
> 相关文档：[`cluster_conversion_and_scheduling_zh.md`](cluster_conversion_and_scheduling_zh.md)（转换/调度现状与模型准入）、
> [`streaming.md`](streaming.md)、[`lod_generation.md`](lod_generation.md)、[`raster_twopass_culling.md`](raster_twopass_culling.md)。

## 0. 一页总结

本分支要在 vk_lod_clusters 的基础上补两块能力，使它能够承接 fbxViewer（FVM）已经处理的 BIM/CAD 场景：

1. **目标 A（兼容流程）**：对 fbxViewer 已经能处理的“10w+ 类似小模型”，**先按 FVM 的口径合并（内容去重 → 共享几何实例化 → 必要时 tile 内静态合批），再决定是否/如何做 cluster LOD**。不把 10 万个小网格一个个直接转 cluster，而是：
   - 大几何（≥ ~1k tris，可分出 ≥ 8 个 128T cluster）→ 直接 `clodBuild` 走 cluster DAG；
   - 多实例共享的几何 → DAG 只建一份，实例仍走 GPU 实例化（Phase 1）；
   - 海量唯一小网格 → 先按 tile + 材质集静态合并成 merged geometry，合并后达到阈值再 `clodBuild`；达不到的继续走实例化 MDI（Phase 2）。
2. **目标 B（超显存/超能力的渐进式）**：当可见内容超过几何显存预算、每帧传输预算、驻留表/遍历队列上限或请求回读延迟时，系统必须**渐进细化而不是失败或丢内容**：
   - 最低细节 group 永久常驻 + 缺页时停在最近已驻留的粗级（无空洞）；
   - GPU 请求带优先级，宿主用帧时间闭环预算（AIMD + target-fps 死区 + 跳变突发）消费；
   - 超预算时**抬高 LOD 像素误差/降细度**，而不是裁掉可见 tile（stop refinement, not cull）；
   - 分级驻留 + 可见/选中保护 + 异步传输 + 多帧在途任务。

## 1. 目标与不变量

### 1.1 两个目标

| 编号 | 目标 | 验收口径 |
|---|---|---|
| A | FVM 风格“小模型先合并再 cluster”的兼容转换与混合渲染 | 10w 级小网格场景：转换成功率、显存/帧时不劣于 fbxViewer 现有实例化路径，大件获得连续 LOD 收益 |
| B | 可见集超出显存 / 超出 cluster 能力时的渐进式显示 | 受限预算（如 256 MB 几何预算、8 MiB/帧传输）下：无空洞、无 use-after-free、首帧可见、随停留时间单调细化到目标 LOD |

### 1.2 不变量

- **无空洞/无重叠**：cluster 选择沿用 `lod_generation.md` 的保守包围球 + 单调化二次误差（`error = max(prev*1.5, cur)`）与“组内整体换级”规则；缺页一律用已驻留粗级/最低 LOD 兜底。
- **可拾取、可隐藏、可隔离、可查属性**：合并后的几何必须保留 `sourceInstanceID` 映射，渲染结果不改变实例级 CAD 语义。
- **不截断可见内容**：预算控制只作用于“流入/细化速度”和“LOD 细度”，不直接丢弃当前可见对象。
- **可回归**：全驻留模式（`--streaming 0`）与强制小预算模式都要能确定性对比（相机路径固定帧数 + 图像/统计指标）。

## 2. 现状与缺口

| 维度 | vk_lod_clusters 现状 | 缺口 |
|---|---|---|
| 去重 | 只按 glTF accessor 指针 + 材质集哈希；同内容不同 accessor 不合并 | 无法利用 FVM 的量化内容哈希去重 |
| 小网格 | 每个唯一几何都走 `clodBuild`；< 256 tris 只有 1–2 个 cluster，纯开销 | 10w 唯一小网格会爆队列/元数据/内存，且无 LOD 收益 |
| 几何合并 | 无 tile 级静态合批 | 无法把“互不相同的同材质小件”合成可 cluster 的大几何 |
| 实例 | 支持节点层级 + `EXT_mesh_gpu_instancing`；`--instancesorting` 可选（默认关） | 无投影面积/中心/可见性优先级 |
| 请求处理 | GPU 写 load/unload 请求；`loadCount = min(maxLoads, loadCounter)`，超出部分只增计数不写（即丢弃）；按请求顺序加载 | 无优先级排序、无帧时间闭环；溢出被静默吞掉 |
| 预算 | 静态常量：`maxPerFrameLoadRequests=128`、`maxPerFrameUnloadRequests=1024`、`maxGroups=65536`、`maxTransferMegaBytes=32`、`maxGeometryMegaBytes=2048` | 无 AIMD/目标帧率反馈；`--adaptiveerror` 只按显存 load factor 调误差 |
| 卸载 | `stream_agefilter_groups` 按 16 帧未访问写 unload；可见/选中无显式 pin | 需要分级驻留与可见保护 |
| 剔除 | 实例/节点/组/簇逐级视锥 + Hi-Z；`--twopassculling` + reject lists 可选 | 本项目光栅默认单趟用上帧 Hi-Z，运动伪影；fbxViewer 可借鉴两趟方案 |
| 语义 | 无拾取/隐藏/属性/隔离；alpha-blend 跳过；静态 only；顶点色忽略 | 需为 FVM 场景补 `sourceInstanceID` 映射与属性桥接 |

## 3. 目标 A：先合并、后 cluster 的兼容流程

### 3.1 三类资产与路径选择

| 类别 | 特征 | 路径 | 说明 |
|---|---|---|---|
| A1 大几何 | 唯一几何 ≥ ~1k tris（≥ 8 cluster），实例数任意 | **Cluster DAG**（现状） | 直接 `clodBuild`，连续 LOD + 流式 |
| A2 多实例共享几何 | 去重后少量几何 × 大量实例（FVM 管网/构件） | **共享 DAG + GPU 实例化**（Phase 1） | 每个唯一几何只建一份 DAG；实例仅存变换；空实例用 1 个 cluster 的显示由最高级 LOD 保证 |
| A3 海量唯一小网格 | 10w 级唯一网格，每个几十~几百三角形 | **先合并 → 再评估**（Phase 2） | 按 tile + 材质集静态合并为 merged geometry；合并后 ≥ ~1k tris 才 `clodBuild`；否则留在实例化 MDI 路径 |

判定沿用 `cluster_conversion_and_scheduling_zh.md` §4 的硬条件（带索引三角形、静态、不透明或 alpha-mask、属性在支持集内）与收益条件（三角形数、多实例共享、屏幕占比、闭合/流形）。

### 3.2 合并口径一：实例合并（Phase 1，低风险）

- 转换侧：FVM 内容哈希去重（FNV-1a + 逐字节比较，量化帧一致）替代 accessor 指针去重；同几何多实例生成 `geometryID + materialSetID + worldMatrix` 实例记录（复用 `EXT_mesh_gpu_instancing` 思路或自建实例缓冲）。
- 运行侧：`traversal_init` 已在做实例级视锥/像素尺寸/Hi-Z 剔除；对“只需最低 LOD”的实例走单 cluster 快捷路径（现有 `traversal_init` 已有 furthest-LoD shortcut）。
- 收益：10w~100w 实例 × 少量几何的场景，DAG/streaming 元数据只随唯一几何增长，不随实例增长。

### 3.3 合并口径二：tile 内静态合并再 cluster（Phase 2）

针对 A3（大量互不相同的小网格）：

1. **合并分组键**：`tileID + materialSetHash + alphaMode + twoSided + 属性位掩码`。同组内小几何（`tris < mergeThreshold`，默认 1024）合并为一个 merged geometry：
   - 顶点直接烘焙到 tile 局部坐标（tile 原点作为局部原点，保留 float 精度；外层仍用 tile/实例变换）；
   - 不合并不同材质集（避免每三角形材质走调色板导致 cluster 内部材质槽爆炸；若使用 `--multimaterials 1`，每 cluster 最多 63 本地槽，超出并入 slot 0）；
   - 合并后三角形数低于 `clusterMinTris`（默认 1024）的组不建 DAG，留在原实例化路径（或继续参与下一步合并）。
2. **源实例映射（拾取/隐藏/隔离的关键）**：
   - merged geometry 额外写一张 `sourceInstanceID` 表：per-vertex 或 per-triangle 的原始 FVM 实例 id（16/32-bit）；
   - 拾取路径（visibility buffer 或 1x1 R32UI pick）输出 packed `(mergedGeometryID, sourceInstanceID)`，再映射回 FVM 属性表/场景节点；
   - 逐实例隐藏/隔离：转换侧把被隐藏实例的三角形标记为可丢弃（或运行时给 merged geometry 维护 per-instance 掩码 SSBO，在顶点/片元/拾取阶段按 `sourceInstanceID` 过滤）；隔离同理只保留目标实例。
3. **LOD 连续性**：`clodBuild` 在 merged geometry 上按正常流程建 DAG（cluster 128T/128V → group ≤32 → 锁边界简化 50% → 收敛到单 cluster），误差按合并后的几何计算；tile 边界即 LOD 边界，相邻 tile 无需拼接。
4. **与 tile 剔除的关系**：外层仍先做 tile 级视锥/Hi-Z（复用 FVM tile AABB + 8 代理盒，比单个 merged AABB 更紧）；tile 命中后进入 cluster traversal。
5. **磁盘/显存**：merged geometry 与其 DAG 写入 FVM sidecar 段；压缩沿用 `meshopt_encodeMeshlet`（~3×）+ 位置/UV 丢低位 + 材质调色板。

### 3.4 两条渲染路径共存（混合）

```
FVM tile（外层剔除：视锥 + Hi-Z + 预算）
 ├─ 大几何 / merged geometry → cluster traversal → mesh shader / compute 软光栅（或 LOD 代理）
 └─ 小件实例（未合并/未达阈值）→ 实例化 MDI（fbxViewer 现有路径：1 条/批）
共用：同一深度缓冲、Hi-Z 金字塔、LOD 误差阈值、流式预算、拾取 pass（写 sourceInstanceID）
```

- 小件在 `traversal_init` 中以“单 cluster 快捷路径”等价处理，或由实例化 cull 直接消费（`tileActivation` 的 GPU 版本）。
- 统一 LOD 目标：`--loderror` 像素误差同时作用于两条路径；交互期可统一抬高误差/走代理立方体。

### 3.5 数据格式与转换管线（FVM v4 或 sidecar）

```
fbx2fvm:
  ufbx 解析 → 网格整形 → 量化(int16 / oct8) → 内容去重(FNV-1a + 逐字节)
  → 实例/属性/颜色构建 → 物理 Cell + Morton → tile 表 + 8 代理盒
  → 分类：cluster_eligible / skip_reason
  → 小网格静态合并（tile + 材质集）→ merged geometry + sourceInstanceID 表
  → 对 eligible 几何/merged geometry：clodBuild → group/DAG/层级树 → 压缩
  → 写 FVM 主段 + cluster sidecar 段（或沿用 .nvsngeo 缓存格式）
```

- sidecar 建议包含：每几何/每 merged 几何的 LOD 级数、group 数、压缩 group blob、层级树节点、包围球/单调误差、`sourceInstanceID` 表、合并映射（merged → 源实例列表）。
- 转换缓存与校验：输入哈希（三角形/顶点/材质集/合并配置）；失败回退到非 cluster 路径并写原因码。

## 4. 目标 B：超显存 / 超 cluster 能力的渐进式

### 4.1 “超出”的四个维度与现状

| 维度 | 现有行为 | 风险 |
|---|---|---|
| 几何显存预算（`maxGeometryMegaBytes`，默认 2048） | `canStore` 失败则跳过该 group，加载循环 `break`（小组）或 `continue`（大组） | 可见集整体超预算时只能一直用粗级 |
| 每帧传输预算（`maxTransferMegaBytes`，默认 32） | `canTransfer` 失败跳过 | 相机快速移动时细化滞后 |
| 驻留表/队列上限（`maxGroups=65536`、遍历/簇队列 `1<<20`、`maxPerFrameLoadRequests=128`） | 溢出钳制，load 请求超量只增 `loadCounter` 不写 | 后到请求被静默丢弃，无优先级 |
| 请求延迟 | GPU 写请求 → 帧末 readback → 宿主下一帧决策/解压/上传 → `stream_update_scene` patch（最多 3 个在途） | 2–4 帧可见性延迟；默认同步传输 |

### 4.2 渐进式设计

**原则：无空洞、永不丢可见内容、只调“流入速度”和“细度”。**

1. **请求带优先级**
   - GPU 写请求时按投影屏幕面积/屏幕中心距离/相机距离分桶（例如 4–8 桶），桶内 `atomicAdd` 次序无关；
   - CPU readback 后按桶顺序消费（高优先级先加载）；等价于 FVM `P=f(D,A,V)` 的 GPU 版。
   - 溢出保护：请求缓冲满时不再“只增计数”，而是写入低优先级溢出计数并在 HUD/统计告警，或丢弃最低桶并记 `droppedRequests`。

2. **帧时间闭环预算**
   - 把 `BudgetController`（GPU 耗时中位数 AIMD + target-fps 死区 + 相机跳变 burst）接到 `cmdBeginFrame` 的流式配置上：
     - AIMD 输出 `loadQuota`（每帧 load 数）和 `transferQuota`（每帧字节）；
     - 硬上限仍由 `maxGeometryMegaBytes`/`maxTransferMegaBytes` 兜底；
     - 交互中（输入活跃）降 quota，静止时升 quota 回填。

3. **分级驻留与卸载保护**
   - `Pinned`：每几何最低 LOD（永久）、当前选中/隔离/拾取对象、正在可见的 group（当帧被遍历访问）；
   - `WorkingSet`：可见 + 视锥边缘 + 近 30 帧访问过；
   - `Cache`：其余驻留，按 age + LRU 驱逐；
   - `stream_agefilter_groups` 在写 unload 候选前检查 pin 位图；`loadFactor > 0.95` 时：
     - 暂停 `Cache` 级加载；
     - 提升 `--loderror`（`--adaptiveerror` 现有逻辑扩展为同时看帧时间和显存）；
     - 先回收离屏 `Cache`，再考虑降低细度。

4. **超预算时的“渐进细化”而不是截断**
   - 首帧：所有几何最低 LOD 常驻即可见 → 立即出图（粗）；
   - 随后每帧按优先级把“当前可见、误差超阈值”的 group 逐批 patch 成更细一级；
   - 若可见细度总需求 > 显存：对屏幕占比小的 group 停在较粗级（抬高局部误差阈值），大件优先细化；
   - 取消“超预算丢可见 tile”的做法——预算只限制新加载和细化速度。
   - 与 fbxViewer 对应：保留“只钳制流入预算、不截断渲染集”的哲学，替代其“策略 B 屏内驱逐”。

5. **异步与多帧在途**
   - 采用 `--asynctransfer 1` 思路：传输队列/独立 staging 环（3 槽），读回与上传流水线化；
   - `StreamingUpdate` 以 epoch/version 标记，防止卸载与在途 patch 竞争（use-after-free）；
   - GL 后端等价物：PBO / persistent mapped ring + fence，GPU 侧间接表（`geometryID → groupAddress`）在 shader 可写缓冲中 patch。

### 4.3 扩展后的每帧时序（草案）

```
cmdBeginFrame:
  AIMD/预算更新 → loadQuota, transferQuota, lodErrorScale
  回收已完成 update 的卸载槽；处理已完成上传
  stream_update_scene（应用上一帧 patch：group 地址表 / 驻留表 / activeGroups）
traversal_init（实例：视锥 + Hi-Z + 最小像素剔除 + 优先级桶）
traversal_run（DAG/空间树遍历，误差判定）
  命中未驻留 group：写请求（带优先级桶，同帧去重）
  命中已驻留 group：更新访问帧/年龄，输出 cluster
stream_agefilter_groups：写 unload 候选（pin 保护）→ readback（环形，≤3 在途）
draw（cluster + 小件实例化，共用深度/Hi-Z）
update Hi-Z（可选两趟剔除 pass2）
cmdPostTraversal / cmdEndFrame：宿主按优先级+预算消费 load/unload → 解压 → 上传 staging
```

### 4.4 与 fbxViewer 调度器的映射

| fbxViewer 现有机制 | 在本样例中的对应/改造 |
|---|---|
| `ProgressiveScheduler` P=f(D,A,V) 排序 | 变为 GPU 请求优先级桶 + CPU 按桶消费 |
| `BudgetController` AIMD / target-fps / jump burst | 驱动 `loadQuota` / `transferQuota`（替换静态常量） |
| 工作集驱逐（在屏保护） | `stream_agefilter_groups` 扩展：pin 位图 + 分级驻留，不用“离屏 3 s 未访问”粗略规则 |
| LOD 代理立方体（<50 px） | 保留给极小件；大件用 cluster 粗级 fallback |
| 8 槽 fence 环 + 非阻塞回读 | 复用为请求/更新环（≤3 在途任务） |
| `--all-tiles` 全驻留哈希回归 | 对应 `--streaming 0` 全预载 + 固定相机路径对比 |
| 1x1 pick / 属性 / 隐藏 / 隔离 | 经 `sourceInstanceID` 映射（§3.3） |

## 5. 里程碑与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| Phase 0（已完成） | fork、分支、构建修复（`USE_DLSS=OFF` 两个 include）、现状分析文档 | 本分支可编译（`build\Release\vk_lod_clusters.exe`） |
| Phase 1（部分完成，2026-12-21） | **内容哈希去重（已完成，`--contentdedup`，默认关）** + 粗级优先加载排序（`--sortloads`，默认开）+ 合并规划器逻辑模块 + 实例共享 DAG + 小件保留实例化路径 | 内容去重已验证（重复 bunny 网格：2 几何→1 几何，cache 2.36 MB→1.18 MB）；GPU 实例共享 DAG 与 310k 场景对比待做 |
| Phase 2（规划器完成，转换/渲染待接） | tile + 材质集静态合并 → `clodBuild` → merged geometry + `sourceInstanceID` 映射 + 拾取；`cluster_merge_planner` 已给出 `ClusterDag / InstanceOnly / MergeThenCluster / Skip` 决策与合并分组 | 10w 唯一小网格合成场景：显存/帧时 ≤ 纯 cluster 路径；拾取/隐藏/隔离语义正确 |
| Phase 3（部分完成，2026-12-21） | **帧时闭环预算已完成**：`FrameBudgetController`（中位数 AIMD + 目标帧率死区 + 相机跳变突发 + 交互上限）驱动每帧 `loadQuota`/`transferQuotaBytes`（`--framebudget` 默认开，headless 保持静态限额确定性）；**粗级优先排序已完成**；GPU 请求优先级桶、`lodErrorScale` 接入遍历误差、请求溢出告警待做 | 相机路径固定帧数：p95 帧时稳定；加载顺序符合优先级；无丢请求 |
| Phase 4（未开始） | 超预算渐进细化（抬误差/降细度而非丢弃）+ pin 保护 + 异步传输 + 压力测试 | 256 MB 几何预算 / 8 MiB 传输下：无空洞、无 UAF、首帧可见、停留后细化到目标 LOD |

验收方法：
- `--streaming 0`（全预载）与流式模式在静态相机下逐像素/逐统计对比（近似一致性）；
- 固定帧数相机路径（`--runcamerapath`）跑确定性 benchmark，记录 p50/p95、load latency、缺页 fallback 率、显存峰值；
- 强制小预算压力测试 + 单元/集成测试用例覆盖 `stream_update_scene` 与卸载竞争。

## 6. 风险与开放问题

- **合并后的 LOD 边界**：tile 边界即 LOD 边界，跨 tile 的连续过渡不如单几何 DAG 平滑；可通过 tile 空间重叠/边缘对齐缓解，或对相邻 tile 共享合并（代价更高）。
- **材质碎片化**：合并键含材质集，材质越碎合并收益越低；必要时先做材质集归并或限制每组材质槽数量。
- **拾取语义**：merged geometry 的 `sourceInstanceID` 表会增加内存/带宽；需评估 per-triangle（紧凑）vs per-vertex 的取舍。
- **clodBuild 预处理成本**：大场景需离线预处理写缓存（样例已有 `.nvsngeo` 缓存与断点续处理机制）；合并会引入新的缓存失效规则。
- **alpha-blend / 动态模型**：样例不支持顺序透明与蒙皮/形态键——FVM 的透明实例与动态数据必须留在独立路径。
- **硬件与后端**：本机 MX550 无 RT 扩展且 `main.cpp` 当前无条件要求 RT 设备扩展（光栅路径也要先改成可选）；GL 4.6 后端无 mesh shader，cluster 光栅要么 `GL_NV_mesh_shader`，要么 compute 软光栅，要么先做“共享 DAG + 两级 Hi-Z + 请求流式”而不做真 cluster 光栅。
- **队列/表硬上限**：`SHADERIO_MAX_LOD_LEVELS=32`、`SHADERIO_MAX_NODE_CHILDREN=32`、packed triangle 128 等硬限制需在转换侧显式校验并回退。
- **确定性**：流式模式下激活集与加载时序相关，回归测试需以“全预载模式”或强制同步模式作为对比基线。
