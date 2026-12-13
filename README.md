# Cabbird Gather Egg（奇波蛋一键收集）

面向 [Cabbird](https://github.com/CabbirdAP/Cabbird) v1.5.0 框架的独立第三方插件（纯公开 C ABI v1 SDK，无硬编码偏移 / 无需单独维护 Profile），支持**一键扫描并自动收集当前地图上的全部奇波蛋**：

- **全图四源融合扫描**：同步服务端全图动态刷新奇波蛋（`MapService.GetRemoteDynamicObjectsIdByType`），结合重生点动态蛋（`GetObjectsIdByTypeFromRebornPos` + `TDWorldRebornPosTable`）、静态地图表奇波蛋（`GetObjectsIdByType`）以及当前 AOI 实时加载的奇波蛋实体（`EntityManager.GetAllEntities`），不遗漏任何刷新点。
- **一键智能路线收集**：按最近邻路线自动瞬移前往每个未收集的奇波蛋，全程使用 `cabbird.unity.player-motion` 悬空防坠落并通过 `cabbird.unity.player-teleport` + `WorldAOIMgr.UpdateAOI` + `NavMeshManager` 贴地安全落位。
- **原生协议快速拾取与顺带清扫**：直接通过 `MapService.TryInteractObject` 与托管 `ReplyInbox` 确认收集，跳过冗长抱蛋过场动画；到达后可顺带拾取附近范围内的集群奇波蛋，免去重复瞬移。
- **筛选与安全保护**：
  - 支持**仅收集稀有 / 闪耀 / 奇特奇波蛋**（基于游戏原生 `TDPetEggTable.IsRareKiboEggByWorldItemId` 与稀有度阈值）。
  - 实时显示当前地图奇波蛋数量、稀有蛋数量与蛋包当前数量，**蛋包已满时自动停止**。
  - 支持自动关闭获得奇波蛋弹窗（`pageGetPetEgg` 等）、全部完成后自动返回出发位置、以及可选绑定启停快捷键。

## 第三方插件源安装

在 Cabbird 的 **插件 → 第三方插件 → 添加插件源** 中添加：

```text
https://github.com/YuFermion/CabbirdGatherEgg/releases/latest/download/pluginmaster.json
```

然后在 **可用** 标签页中搜索 **Gather Egg**（奇波蛋一键收集）安装并启用即可。

## 云端自动构建（GitHub Actions）

本仓库内置 [.github/workflows/plugin.yml](.github/workflows/plugin.yml)：

- 每次向分支推送或提交 PR 时，自动在 `windows-2022` 拉取 Cabbird v1.5.0 公开 SDK 与验证工具，执行本地化门禁检查（`check_plugin_i18n.ps1`）、CMake 配置与编译（`/MD` + `/utf-8` + C++20）、`cabbird-plugin.exe validate` 包结构校验，并上传打包产物。
- 推送与 `manifest.json` 版本一致的 `vX.Y.Z` Tag 时，自动创建 GitHub Release 并附带 `.zip` 插件包与 `pluginmaster.json`。
