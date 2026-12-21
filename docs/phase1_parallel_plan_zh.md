# Phase 1/3 并行实施计划（解耦工作流）

> 分支：`feature/fvm-clusters-progressive`（fork: `trianglestrip/vk_lod_clusters`）
> 目标：在不改动同一文件的前提下，并行推进「10w+ 小模型先合并/去重再 cluster」与「超显存/超预算渐进式」两条主线。
> 约束：所有工作流禁止修改他人拥有的文件；禁止提交（commit/push）由集成者统一完成；禁止同时运行构建（构建由集成者统一执行）。

## 工作流划分与文件所有权

| 编号 | 工作流 | 负责文件（仅这些） | 依赖 |
|---|---|---|---|
| WS1 | 帧时自适应预算模块 `FrameBudgetController`（AIMD + 目标帧率死区 + 跳变突发 + LOD 误差缩放） | 新增 `src/frame_budget.hpp`、`src/frame_budget.cpp` | 无（纯 C++，不依赖 Vulkan） |
| WS2 | 流式加载请求优先级：按 LOD 级别「粗级优先」稳定排序 + 统计 | `src/scene_streaming.cpp`、`src/scene_streaming.hpp`、`src/scene_streaming_utils.hpp` | 无（仅宿主侧，不改着色器/缓冲布局） |
| WS3 | glTF 内容哈希去重（Phase 1 去重口径，替代 accessor 指针身份） | `src/scene_gltf.cpp`、`src/scene.hpp`（仅新增 `SceneConfig::contentDedup`） | 无（默认关闭，保留旧路径） |
| WS4 | 小几何「合并后 cluster」规划器（Goal A 决策逻辑，纯逻辑模块） | 新增 `src/cluster_merge_planner.hpp`、`src/cluster_merge_planner.cpp` | 无（纯 C++，不依赖 Vulkan） |
| 集成 | CLI/UI 接线、FrameBudget 接入渲染循环与 `SceneStreaming` 配额、构建修复、自测与文档 | 其余文件（`src/lodclusters.cpp`、`src/lodclusters_ui.cpp`、`src/main.cpp`、`docs/` 等） | WS1–WS4 |

## 接口契约

### WS1 `FrameBudgetController`
- `fvm::FrameBudgetConfig`：`targetFps`、`deadbandMs`、`increaseStep`、`decreaseFactor`、`minScale`/`maxScale`、`burstScale`、`interactionScaleCap`、`minLoadsPerFrame`/`maxLoadsPerFrame`、`minTransferBytesPerFrame`/`maxTransferBytesPerFrame`、`smoothingFrames`。
- `fvm::FrameBudgetController`：`update(float frameMs, bool interacting)`、`onCameraJump()`、`state()` 返回 `loadQuota`、`transferQuotaBytes`、`lodErrorScale`、`scale`、`frameMsP50`。
- 帧时用最近 N 帧中位数平滑；高于目标 + 死区 → 乘性降 `scale`；低于目标 - 死区 → 加性/小步升；`onCameraJump` 立即乘 `burstScale`；交互期 `scale` 不超过 `interactionScaleCap`。
- 提供 `runFrameBudgetSelfTest(std::string* error)`，覆盖收敛、钳制、突发、交互上限。

### WS2 粗级优先
- `StreamingConfig` 新增 `bool sortLoadsByLodLevel = true;`。
- `handleCompletedRequest` 中在计算 `loadCount` 后，对前 `loadCount` 条请求按 `(groupInfos[groupID].lodLevel 降序（0 为最精细，越大越粗）, geometryID, groupID)` 稳定排序；非法 ID 放末尾且不崩溃。
- `StreamingStats` 新增 `uint32_t loadRequestsSorted = 0;`（顺序发生变化的条目数，每帧刷新）。
- 不改 `shaderio_streaming.h`、不改缓冲布局、不改着色器。

### WS3 内容哈希去重
- `SceneConfig` 新增 `bool contentDedup = false;`。
- 开启时 `meshIdentifier` 中的四个 accessor 指针替换为规范化内容哈希（POSITION/NORMAL/TEXCOORD_0 用 `cgltf_accessor_read_float` 归一化为 float 后哈希；索引用 `cgltf_accessor_read_index` 归一化为 uint32 后哈希；包含元素数量与类型）。
- 按 accessor 指针缓存哈希，每个 accessor 只算一次；保留材质集哈希与 simplify override 哈希在 key 中。
- 关闭时行为与现状逐字节一致；开启时不得误合并不同内容。

### WS4 合并规划器
- `GeometryMeta`（几何三角形/顶点数、实例数、材质集哈希、tileID、alphaMode、twoSided、静态/蒙皮标记）与 `MergePlannerConfig`（cluster 大小、建 DAG 的最小三角形数、合并上限等）。
- 输出 `MergePlan`：每个几何的路径（`ClusterDag` / `InstanceOnly` / `MergeThenCluster` / `Skip`）以及按 `(tileID, materialSetHash, alphaMode, twoSided)` 分组的合并组。
- 规则：alpha-blend/动态/蒙皮/不支持属性 → `Skip`；大几何（≥ `minClusterTriangles`）→ `ClusterDag`（多实例共享同一 DAG）；小几何按组累加，达到阈值 → `MergeThenCluster`，否则 `InstanceOnly`；组内三角形数不超过 `mergeMaxTriangles`。
- 提供 `runMergePlannerSelfTest(std::string* error)`。

## 验收
1. 各工作流产出可编译代码，接口与契约一致，不改他人文件。
2. 集成后 `cmake --build build --config Release --target vk_lod_clusters`（`VULKAN_SDK=C:\VulkanSDK\1.4.341.0`，`USE_DLSS=OFF`）通过。
3. 两个自测函数在独立测试程序中通过。
4. 更新 `docs/fvm_hybrid_clusters_progressive_plan_zh.md` 的 Phase 状态。

## 执行结果（2026-12-21）

| 工作流 | 结果 | 审阅/修复 |
|---|---|---|
| WS1 | `src/frame_budget.hpp/.cpp` 新增；自测通过（MSVC `/W4 /WX`） | 接受并修订：契约里“20 ms 帧在 60 fps 目标下应升 scale”数学上不成立（20 ms=50 fps），自测改为 30 fps 目标验证上升、60 fps 目标验证下降；review 后调整为——① 默认 `initialScale=1.0`（初始配额等于现有静态上限，不降低上线吞吐）；② 交互期 `interactionScaleCap` 改为**临时**上限（不覆盖学习到的 scale，相机停下立即恢复）；③ 超过 `target+deadband` 才乘性降，否则加性升（探针），否则在 60 Hz 垂直同步下 frame time=16.67 ms 永远落在死区内无法恢复；自测同步更新 |
| WS2 | `sortLoadsByLodLevel=true`（粗级优先）、`loadRequestsSorted` 统计落地 | 方向经源码证据确认：`lodLevel` 0 为最精细，**降序**即粗级优先（计划文档初稿“升序”已更正）；review 后补 `--sortloads` CLI 与 UI 复选框/统计行 |
| WS3 | `SceneConfig::contentDedup` + 规范化内容哈希（FNV-1a + splitmix64 finalizer）落地；子代理在回报前中断，但改动完整 | 修复：新 bool 使 `SceneConfig` 变大 4 B，触发 `CacheFileHeader size unaligned` 静态断言 → 将 `contentDedup` 移到 `optimizeClustersLevel` 之后并使用 `reservedData[11]`，结构体保持 132 B、既有字段偏移不变，加 `static_assert(sizeof(SceneConfig)==132)`；补 `--contentdedup` CLI |
| WS4 | `src/cluster_merge_planner.hpp/.cpp` 新增；自测通过（MSVC `/W4`） | 接受 |
| 集成 | `SceneStreaming::setRuntimeBudget(loadQuota, transferQuotaBytes)`；`LodClusters` 在 `onRender` 用墙钟帧时驱动 `FrameBudgetController`、相机移动/瞬移检测（瞬移 `onCameraJump`），headless 自动禁用以保证确定性；`--framebudget`/`--framebudgetfps`/`--sortloads`/`--contentdedup` CLI；UI 预算面板 | `vk_lod_clusters.exe` Release 构建通过，无 error/warning |

验证记录：
- 独立测试程序（`cl /std:c++20 /W4` 编译 `frame_budget.cpp` + `cluster_merge_planner.cpp`）：`FrameBudget self-test PASS`、`MergePlanner self-test PASS`。
- 端到端内容去重（`--processingonly 1`，临时合成双网格 glTF，两个 mesh 引用内容相同但 accessor 不同的 bunny 数据）：
  - 默认（关闭）：`geometries 2`，cache 2,355,672 B；
  - `--contentdedup 1`：`geometries 1`，cache 1,179,368 B。
- 注意：MX550 无 RT 扩展、`main.cpp` 仍无条件要求 RT 设备扩展，交互/headless 渲染路径本机尚无法启动（与本次并行任务无关，属 Phase 0 已知项）。

遗留（下一阶段）：`lodErrorScale` 接入遍历误差阈值；`FrameBudgetController` 改用 GPU 计时（当前为墙钟帧时，受垂直同步限制）；GPU 请求优先级桶；请求溢出不再静默丢弃；`cluster_merge_planner` 接入 `scene_gltf`/`fbx2fvm` 转换与合并实现；Phase 4。
