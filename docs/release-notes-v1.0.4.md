# LTW Turbo v1.0.4

发布日期：2027-01-02
版本号：1.0.4（versionCode 6）
架构：arm64-v8a
主要验证环境：Minecraft Java 1.12.2 + Forge + Dynamic Surroundings 4.0.1

## 概述

v1.0.4 是继 v1.0.3 之后的正式版本，主要补齐固定管线通用光照与 `glArrayElement` 兼容路径，修复箭矢夜间满亮问题，并完成一轮配置、探针与热路径清理。

## 固定管线兼容性

- 实现通用固定管线光照：支持 8 盏灯、`glLightModel*`、`glMaterial*`、`glColorMaterial` 状态；默认 shader 顶点阶段计算环境光、漫反射、镜面高光、衰减与聚光。
- 保留 Minecraft GUI 物品专用光照分支（`fp_gui_item_shading_active`），避免影响快捷栏、背包和手持物品的既有亮度表现。
- 实现 `glArrayElement`：支持 CPU 指针与 VBO 偏移读取启用中的客户端数组，并同步当前颜色、法线与纹理坐标。
- 补齐 `glNormal3b/bv/d/dv/i/iv/s/sv`、`glLightf/i/iv`、`glLightModelf/i/iv`、`glMaterialf/fv/i/iv` 等包装器与 override 表，移除 `stubs.c` 中对应空实现。
- 客户端法线数组支持交错与独立布局、CPU/VBO 路径，以及 `GL_BYTE`/`GL_SHORT`/`GL_INT` 归一化和 `GL_FLOAT`。
- 即时模式、矩形批次和显示列表顶点布局扩展为 `pos3 + color4 + uv2 + normal3`，显示列表快照与合并缓存同步记录法线绑定和光照状态版本。

## 渲染修复

- 修复夜间箭矢满亮：`RenderArrow` 使用 `POSITION_TEX` 顶点格式且没有 unit1 顶点数组，现复用 `RenderManager` 通过 `glMultiTexCoord2f(GL_TEXTURE1, ...)` 设置的粘性 lightmap 坐标，使箭矢随实体光照变暗；太阳、月亮、世界边界不受影响。
- 修复无顶点色绘制把 lightmap UV 写入 `uColor` 导致的全绿回归：仅 `usecolor == 1` 的 ITEM 路径携带 `uColor.xy`，其他常量 lightmap 绘制统一走 `uLightMapUV4`。
- App“渲染”设置新增“箭矢满亮”开关，对应 `/sdcard/LTW-Turbo/config.json` 的 `arrowFullBright`，默认关闭；开启后箭矢强制满亮，方便夜间寻找箭矢。配置在游戏启动时读取，切换后需重新进入游戏生效。

## 性能与清理

- 诊断探针改为编译期开关 `LTW_ENABLE_PROBES`（默认关闭），默认构建不包含 lightmap/纹理/GUI/云等热路径探针日志，可通过 `LTW_DEBUG_PROBES=1` 或 `ndk-build LTW_DEBUG_PROBES=1` 开启。
- 重写 `ltw_config.c`：移除 64KB 静态缓冲与固定条目限制，改为动态分配；支持 JSON 转义、嵌套对象/数组/null 跳过、截断与非法 JSON 拒绝，文件创建后可重试加载。
- 清理死代码：`string_utils.c` 仅保留 shader 兼容层使用的原语；`stubs.c` 删除与 override 表重名的冗余 stub（1554→1318）。
- 优化热路径：`uLightMapUV4` 按值缓存上传、sampler uniform 每 program 仅上传一次、GUI 光照 uniform 值缓存、shader cache 与 compat uniform cache 改为开放寻址索引，并增加 context 隔离与删除失效。
- `glsl_optimizer` 增加互斥锁串行化全局单例，释放临时绑定表，失败日志与调试输出仅在探针构建编译。
- `Android.mk` 的 `LOCAL_LDFLAGS` 改为 `+=`，避免覆盖链接参数。

## 构建与升级

- 版本号由 1.0.3（versionCode 5）升至 1.0.4（versionCode 6）。
- 使用与 v1.0.3 一致的正式版 Release 构建流程与签名密钥，可直接覆盖安装升级。

## 说明

主要验证集中在 Minecraft 1.12.2 + Forge + Dynamic Surroundings 4.0.1；其他版本和模组组合的兼容性仍在持续完善中。
