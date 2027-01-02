# LTW Turbo v1.0.5

发布日期：2027-01-02
版本号：1.0.5（versionCode 7）
架构：arm64-v8a
主要验证环境：Minecraft Java 1.12.2 + Forge + Dynamic Surroundings 4.0.1

## 概述

v1.0.5 是 v1.0.4 的兼容性修复版本，修正 `glGetString` 的 OpenGL 版本伪装格式，解决 Cleanroom/Kirino 启动时无法解析 GL 版本而崩溃的问题，同时修复 Iris 解析 GL/GLSL 版本字符串失败的问题。

## 问题原因

- v1.0.3/v1.0.4 沿用了 PR #18 的写法，把底层驱动版本字符串直接拼接 `" LTW-Turbo"` 返回，例如 `OpenGL ES 3.2 v1.r49p1-... LTW-Turbo`。
- 桌面 OpenGL 规范要求 `GL_VERSION` 以数字版本号（`major.minor` 或 `major.minor.release`）开头，空格后才是厂商附加信息。Cleanroom 的 Kirino 引擎解析 `GL_VERSION` 时取首段按 `.` 分割并转成整数，`OpenGL` 无法转成数字，抛出 `Failed to parse the OpenGL version.` 异常并崩溃。
- `GL_SHADING_LANGUAGE_VERSION` 同样返回 `OpenGL ES GLSL ES ... LTW-Turbo`，不符合桌面 GLSL 版本格式，Iris 的 `SEMVER_PATTERN` 也无法匹配。

## 修复内容

- `glGetString(GL_VERSION)` 改为标准桌面格式 `3.3.0 LTW-Turbo`。
- `glGetString(GL_SHADING_LANGUAGE_VERSION)` 改为 `4.60 LTW-Turbo`，与 `shader_wrapper` 优化器的目标版本 460 保持一致。
- `GL_RENDERER` 仍返回真实设备驱动名称，便于日志和问题定位。
- Cleanroom/Kirino 现在可以正确解析版本号；由于 LTW 当前尚未实现 GL 4.5/4.6 的 DSA、compute shader、SSBO 等接口，Kirino 会按自身逻辑将渲染标记为不支持并回退原版渲染路径，不再在启动时崩溃。
- Iris 解析 `GL_VERSION` / `GL_SHADING_LANGUAGE_VERSION` 时不再抛出 `Could not parse GL version` 异常。

## 验证

- 使用与 Cleanroom `GLDeviceInfo.parseVersion` 和 Iris `StandardMacros.getGlVersion` 相同的解析逻辑做离线验证：旧字符串解析失败，新字符串分别得到 Kirino `3.3`、Iris GL `330`、Iris GLSL `460`。
- `clang -fsyntax-only` 探针关闭/开启两种配置通过。
- Release 构建流程与签名密钥与 v1.0.4 一致，可直接覆盖安装升级。

## 说明

本版本修复的是版本字符串格式导致的启动崩溃；Cleanroom 的 Kirino GL 4.6 渲染引擎需要 LTW 补齐对应的桌面 GL 4.3-4.6 接口后才能启用。主要兼容性验证仍集中在 Minecraft 1.12.2 + Forge + Dynamic Surroundings 4.0.1，其他版本和模组组合的回归待反馈。
