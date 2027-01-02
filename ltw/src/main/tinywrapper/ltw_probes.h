/**
 * 文件功能：诊断探针编译开关。
 *
 * 探针代码（lightmap/纹理/着色器可视化/统计日志等）保留在源码中，但默认
 * 不参与编译：生产构建热路径没有运行时开关判断、查询或日志开销。
 *
 * 需要排查问题时再显式开启：
 *   - Gradle/NDK：设置环境变量 LTW_DEBUG_PROBES=1 后重新构建（见
 *     ltw/build.gradle 与 Android.mk）；
 *   - 或直接在 LOCAL_CFLAGS 加 -DLTW_ENABLE_PROBES=1。
 *
 * 开启后仍可用原开关控制具体探针：环境变量 LTW_LIGHTMAP_TRACE /
 * LTW_TEX_TRACE，以及共享配置 lightmapTrace / texTrace / shaderDebug。
 */
#ifndef LTW_PROBES_H
#define LTW_PROBES_H

#ifndef LTW_ENABLE_PROBES
#define LTW_ENABLE_PROBES 0
#endif

#endif // LTW_PROBES_H
