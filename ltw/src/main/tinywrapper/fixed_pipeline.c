/**
 * 文件功能：桌面固定管线（GL 1.x）模拟。
 *
 * 设计要点：
 *  - 默认 shader 懒加载（首次绘制时），GLSL 300 es
 *  - 即时模式顶点收集到 CPU 缓冲，glEnd 时一次性上传
 *  - 矩阵列主序（与桌面 GL 一致），MVP = Projection * ModelView
 *  - 客户端数组模式下顶点由应用侧指针提供，绘制时绑定
 *  - 显示列表录制/回放：批量状态摊分 + 每 op 几何缓存（VAO/VBO/EBO）
 *  - 纹理/程序/缓冲绑定的 CPU 跟踪，减少每帧驱动查询
 *  - 所有状态都是 context 无关的进程级状态（固定管线只有一个）
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <math.h>
#include <GLES3/gl3.h>
#include "GL/gl.h"
#include "fixed_pipeline.h"
#include "egl.h"
#include "env.h"
#include "ltw_config.h"
#include "debug.h"

// ---- 内部常量 ----
#define FP_MAX_STACK_DEPTH 32
#define FP_MAX_VERTICES 65536
#define FP_TEXENV_UNITS 3
#define FP_MAX_LIGHTS 8
#define FP_STRIDE (3 + 4 + 2 + 3)      // pos3 + color4 + uv2 + normal3
#define FP_VERTEX_BYTES (FP_STRIDE * sizeof(GLfloat))

#define FP_ATTR_POS 0
#define FP_ATTR_COLOR 1
#define FP_ATTR_UV 2
#define FP_ATTR_UV1 3   // unit1（光照贴图）纹理坐标，方块渲染的昼夜亮度
#define FP_ATTR_NORMAL 4

// ---- 显示列表（Display List）支持 ----
// Minecraft <=1.12 的生物模型通过 glNewList/glCallList 编译回放，
// GLES 没有显示列表，这里在编译期录制固定管线调用、glCallList 时回放。

// op 类型
#define DL_OP_IMMEDIATE      1   // glBegin/glEnd 顶点快照
#define DL_OP_CLIENT_DRAW    2   // 客户端数组 glDrawArrays/glDrawElements
#define DL_OP_BIND_TEXTURE   3   // 列表内 glBindTexture(GL_TEXTURE_2D)
#define DL_OP_TEXTURE_ENABLE 4   // 列表内 glEnable/glDisable(GL_TEXTURE_2D)
#define DL_OP_CALL_LIST      5   // 列表内 glCallList（嵌套）

#define DL_MAX_LISTS      (1u << 16)            // id 上限（含 0 号占位）
#define DL_MAX_COMPILE    8                     // 嵌套编译深度
#define DL_MAX_EXEC_DEPTH 32                    // 递归执行深度
#define DL_OP_CAP         (8u * 1024u * 1024u)  // 单 op 数据上限
#define DL_LIST_CAP       (16u * 1024u * 1024u) // 单列表数据上限
#define DL_TOTAL_CAP      (64u * 1024u * 1024u) // 全部列表数据上限

// 载荷布局（头 + 可变长数据，数据区 8 字节对齐）
typedef struct {
    GLenum mode;
    uint32_t count;
    uint32_t verts_off;    // 顶点数据偏移（pos3+color4+uv2+normal3 交错，FP_STRIDE）
} dl_immediate_payload_t;

// 客户端数组快照（abo == 0：CPU 指针，数据已拷贝，*_off 相对顶点基址；
// abo != 0：VBO 路径，*_off 为 buffer 内字节偏移）
typedef struct {
    bool vertex_enabled;
    bool texcoord_enabled;
    bool texcoord1_enabled;
    bool color_enabled;
    bool normal_enabled;
    GLint vertex_size;
    GLenum vertex_type;
    GLsizei vertex_stride;
    GLint texcoord_size;
    GLenum texcoord_type;
    GLsizei texcoord_stride;
    GLint texcoord1_size;
    GLenum texcoord1_type;
    GLsizei texcoord1_stride;
    GLint color_size;
    GLenum color_type;
    GLsizei color_stride;
    GLenum normal_type;
    GLsizei normal_stride;
    GLint vertex_abo;
    GLint texcoord_abo;
    GLint texcoord1_abo;
    GLint color_abo;
    GLint normal_abo;
    GLintptr vertex_off;
    GLintptr texcoord_off;
    GLintptr texcoord1_off;
    GLintptr color_off;
    GLintptr normal_off;
} fp_dl_client_snapshot_t;

typedef struct {
    fp_dl_client_snapshot_t snap;
    GLenum mode;
    GLint first;
    GLsizei count;
    bool indexed;
    uint8_t texcoord1_touched; // 录制前本次绘制是否设置过 unit1 客户端指针
    GLenum itype;          // indexed 时有效
    GLuint indices_ebo;    // 录制时的源 EBO（0=客户端索引）
    GLintptr indices_src_off; // 客户端索引: 0；EBO: 字节偏移
    uint32_t vertex_len;   // CPU 顶点数据长度（0=VBO 偏移路径）
    uint32_t indices_len;  // CPU 索引数据长度
    uint32_t vertex_off;   // 顶点数据区偏移（相对 payload 起始）
    uint32_t indices_off;  // 索引数据区偏移（相对 payload 起始）
} dl_client_draw_payload_t;

typedef struct {
    GLenum target;
    GLuint texture;
    GLenum unit;           // 录制时的活动纹理单元
} dl_bind_texture_payload_t;

typedef struct {
    GLuint enabled;        // 0/1
    GLenum unit;           // 录制时的活动纹理单元
} dl_texture_enable_payload_t;

typedef struct {
    GLuint list;
} dl_call_list_payload_t;

// MathCode: 整表合并缓存。把同一个显示列表里格式一致、无状态
// 插入的 CLIENT_DRAW op 合并进一个大 VBO/EBO，回放时一次 glDrawElements。
typedef struct {
    GLuint vao;
    GLuint vbo;
    GLuint ebo;
    GLsizei draw_count;    // 合并后的三角形索引总数
    bool use_color;        // 合并 op 的 uUseColor（格式一致才允许合并）
    bool gui_shading;      // 合并 op 是否走 GUI 物品光照（格式一致才允许合并）
    bool normal_bound;     // 合并 VAO 是否绑定了逐顶点法线
    bool valid;            // 缓存已建立且属于当前 context
    bool attempted;        // 已尝试过合并（失败则回退旧路径，避免每帧重试）
    const void* ctx;       // 建立缓存的 context_t*
} dl_merge_cache_t;

// 列表存储
typedef struct {
    uint32_t type;
    uint32_t size;         // 数据字节数
    uint8_t* data;
    // ---- 回放几何缓存（惰性建立，仅 CPU 快照路径）----
    // 顶点/索引数据在录制后不可变，首次回放时一次性上传到私有 VBO/EBO 并
    // 定型为一个 VAO；此后每次回放只需 bind VAO + draw，避免每帧把同样的
    // 顶点重新 glBufferData（实体密集场景的主要 CPU/驱动开销来源）。
    // EGL context 重建后缓存句柄清零（见 fp_dl_reset_caches），惰性重建。
    GLuint cache_vao;
    GLuint cache_vbo;
    GLuint cache_ebo;
    GLenum cache_mode;     // 缓存后的绘制模式（QUADS 已展开为 TRIANGLES）
    GLsizei cache_count;   // 缓存后的绘制数量
    GLsizei cache_first;   // 非索引路径的 first（数据整体上传后为相对基址偏移）
    GLenum cache_itype;    // 索引类型（展开路径恒为 GL_UNSIGNED_INT）
    uint8_t cache_indexed; // 1=glDrawElements（走 cache_ebo），0=glDrawArrays
    uint8_t cache_valid;   // 缓存是否已建立且属于当前 context
    const void* cache_ctx; // 建立缓存的 context_t*，防止跨 context 误用
} dl_op_entry_t;

typedef struct {
    uint32_t id;
    bool allocated;        // 由 glGenLists 保留
    bool compiled;         // glNewList..glEndList 完成
    bool failed;           // 录制内存不足，整表丢弃
    bool pending_delete;   // 执行中被删除，执行结束后释放
    uint32_t exec_count;   // 正在执行的引用计数
    uint32_t op_count;
    uint32_t op_cap;
    dl_op_entry_t* ops;
    dl_merge_cache_t merge;   // 整表合并缓存（LTW_DL_MERGE）
    size_t bytes;          // 该列表数据总字节
} fp_dl_list_t;

static fp_dl_list_t** dl_table = NULL;   // 下标 = id
static uint32_t dl_table_cap = 0;
static size_t dl_total_bytes = 0;
static uint32_t dl_next_hint = 1;     // dl_gen 扫描起始点

// 编译栈（支持防御性嵌套）
static GLuint dl_compile_stack[DL_MAX_COMPILE];
static GLenum dl_compile_modes[DL_MAX_COMPILE];
static int dl_compile_depth = 0;

// 执行链（防递归）
static GLuint dl_exec_chain[DL_MAX_EXEC_DEPTH];
static int dl_exec_depth = 0;

static GLuint dl_list_base_id = 0;

// ---- 显示列表批量回放状态 ----
// 一次 glCallList 执行期间，默认 program / 私有 VAO / unit0 纹理只绑定一次；
// 每个 CLIENT_DRAW op 用各自的缓存 VAO 直接绘制。旧路径每 op 做一次
// 绑定-查询-上传-解绑，动物等实体密集场景（同表被数十个实体每帧复用、
// 每个实体 ~10 个 op）会退化为每帧数千次驱动调用 + 数千次顶点重传，
// 帧率跌到个位数。这里把状态开销摊到每次列表执行上。
static bool dl_replay_active = false;
static bool dl_replay_dirty = true;      // 纹理等状态变化后，绘制前需重设 uniforms
static bool dl_last_uuse_color = false;  // 上一次缓存绘制实际设置的 uUseColor
static bool dl_last_gui_shading = false; // 上一次缓存绘制设置的 uGuiLighting
static bool dl_last_uv1_active = false;  // 上一次缓存绘制设置的 fp_client_uv1_active
static GLuint dl_last_lighting_revision = 0; // 上一次缓存绘制上传的光照状态版本
static GLuint dl_current_vao = 0;        // MathCode: 批量回放期间当前绑定的 VAO，
                                         // 连续缓存 op 之间不再切回 fp_vao
static bool dl_merge_enabled = true;     // MathCode: 整表合并开关（LTW_DL_MERGE）
static GLint dl_saved_vao = 0;
static GLint dl_saved_program = 0;
static GLint dl_saved_abo = 0;
static GLint dl_saved_eab = 0;
static GLint dl_saved_active_tex = GL_TEXTURE0;
static GLint dl_saved_bound_tex = 0;
static bool dl_saved_texture_valid = false;
// MathCode 2026-12-18：显示列表回放会按列表内录制值改写 unit0 纹理开/关，
// 回放结束必须恢复，否则该状态泄漏到普通绘制（水/手变白根因候选）。
static bool dl_saved_texture_enabled = true;
static bool dl_saved_single_channel = false;
// 显示列表内的 glBindTexture/glEnable/glDisable 可能作用于 unit1（lightmap/
// 云颜色纹理），回放结束同样要还原真实绑定与 CPU 跟踪状态。
static GLint dl_saved_bound_tex1 = 0;
static bool dl_saved_texture1_enabled = false;
static bool dl_saved_texture2_enabled = false;
static bool dl_saved_tex1_color = false;

static void dl_execute_list(GLuint list);
static void fp_dl_reset_caches(void);
static void fp_dl_free_merged(fp_dl_list_t* l);

// ---- 默认 shader ----
// MathCode: 默认 shader 增加受伤红闪模拟（uLightTint/uLightColor，2026-08）
// MathCode: 方块昼夜亮度（2026-08）：MC 1.12 方块渲染在 unit1 提供 lightmap
// 亮度 UV（GL_SHORT，值 0-15），固定管线 unit1 以 GL_MODULATE 把 lightmap
// 纹理乘进片元色。GLES 无固定管线，这里用第二套 UV + lightmap 纹理采样模拟。
static const char* fp_vertex_shader_src =
    "#version 300 es\n"
    "layout(location=0) in vec4 aPos;\n"
    "layout(location=1) in vec4 aColor;\n"
    "layout(location=2) in vec2 aUV;\n"
    "layout(location=3) in vec2 aUV1;\n"
    "layout(location=4) in vec3 aNormal;\n"
    "uniform mat4 uMVP;\n"
    "uniform mat4 uModelView;\n"
    "uniform mat3 uNormalMatrix;\n"
    "uniform bool uNoFarClip;\n"
    "uniform bool uUseColor;\n"
    "uniform bool uLighting;\n"
    "uniform vec4 uCurColor;\n"
    "uniform bool uColorMaterial;\n"
    "uniform int uColorMaterialMode;\n"
    "uniform vec4 uMatAmbient;\n"
    "uniform vec4 uMatDiffuse;\n"
    "uniform vec4 uMatSpecular;\n"
    "uniform vec4 uMatEmission;\n"
    "uniform float uMatShininess;\n"
    "uniform vec4 uLightModelAmbient;\n"
    "uniform bool uLocalViewer;\n"
    "uniform int uLightMask;\n"
    "uniform vec4 uLightPos[8];\n"
    "uniform vec4 uLightAmbient[8];\n"
    "uniform vec4 uLightDiffuse[8];\n"
    "uniform vec4 uLightSpecular[8];\n"
    "uniform vec4 uLightAtten[8];\n"
    "uniform vec4 uLightSpot[8];\n"
    "out vec4 vColor;\n"
    "out vec2 vUV;\n"
    "out vec2 vUV1;\n"
    "out vec3 vNormal;\n"
    "void main() {\n"
    "    vUV = aUV;\n"
    "    vUV1 = aUV1;\n"
    "    vec3 nIn = aNormal;\n"
    "    if(dot(nIn, nIn) < 1.0e-12) nIn = vec3(0.0, 0.0, 1.0);\n"
    "    vNormal = uNormalMatrix * nIn;\n"
    "    if(dot(vNormal, vNormal) < 1.0e-12) vNormal = vec3(0.0, 0.0, 1.0);\n"
    "    if(uLighting) {\n"
    "        vec4 baseColor = uUseColor ? aColor : uCurColor;\n"
    "        vec4 matAmb = uMatAmbient;\n"
    "        vec4 matDiff = uMatDiffuse;\n"
    "        vec4 matSpec = uMatSpecular;\n"
    "        vec4 matEmis = uMatEmission;\n"
    "        if(uColorMaterial) {\n"
    "            if(uColorMaterialMode == 4) { matAmb = baseColor; matDiff = baseColor; }\n"
    "            else if(uColorMaterialMode == 0) matAmb = baseColor;\n"
    "            else if(uColorMaterialMode == 1) matDiff = baseColor;\n"
    "            else if(uColorMaterialMode == 2) matSpec = baseColor;\n"
    "            else if(uColorMaterialMode == 3) matEmis = baseColor;\n"
    "        }\n"
    "        vec3 N = normalize(vNormal);\n"
    "        vec4 eye4 = uModelView * aPos;\n"
    "        vec3 eyePos = eye4.w != 0.0 ? eye4.xyz / eye4.w : eye4.xyz;\n"
    "        vec3 lit = matEmis.rgb + uLightModelAmbient.rgb * matAmb.rgb;\n"
    "        for(int i = 0; i < 8; i++) {\n"
    "            if((uLightMask & (1 << i)) == 0) continue;\n"
    "            vec4 lp = uLightPos[i];\n"
    "            vec3 L;\n"
    "            float atten = 1.0;\n"
    "            if(lp.w == 0.0) {\n"
    "                L = normalize(lp.xyz);\n"
    "            } else {\n"
    "                vec3 toLight = lp.xyz - eyePos;\n"
    "                float dist = length(toLight);\n"
    "                if(dist > 1.0e-6) L = toLight / dist;\n"
    "                else L = vec3(0.0, 0.0, 1.0);\n"
    "                vec4 att = uLightAtten[i];\n"
    "                float d = att.x + att.y * dist + att.z * dist * dist;\n"
    "                atten = d > 0.0 ? 1.0 / d : 0.0;\n"
    "                if(att.w > -0.9999) {\n"
    "                    vec4 spot = uLightSpot[i];\n"
    "                    vec3 spotDir = normalize(spot.xyz);\n"
    "                    float sc = dot(-L, spotDir);\n"
    "                    if(sc < att.w) atten = 0.0;\n"
    "                    else if(att.w < 0.9999) {\n"
    "                        float t = clamp((sc - att.w) / (1.0 - att.w), 0.0, 1.0);\n"
    "                        atten *= (t > 0.0) ? pow(t, max(spot.w, 0.0)) : 0.0;\n"
    "                    }\n"
    "                }\n"
    "            }\n"
    "            float ndotl = max(dot(N, L), 0.0);\n"
    "            lit += atten * (matAmb.rgb * uLightAmbient[i].rgb +\n"
    "                            matDiff.rgb * uLightDiffuse[i].rgb * ndotl);\n"
    "            if(ndotl > 0.0) {\n"
    "                vec3 V = vec3(0.0, 0.0, 1.0);\n"
    "                if(uLocalViewer) {\n"
    "                    float eyeLen = length(eyePos);\n"
    "                    if(eyeLen > 1.0e-6) V = -eyePos / eyeLen;\n"
    "                }\n"
    "                vec3 hv = L + V;\n"
    "                float hlen = length(hv);\n"
    "                if(hlen > 1.0e-6) {\n"
    "                    vec3 H = hv / hlen;\n"
    "                    float ndoth = max(dot(N, H), 0.0);\n"
    "                    float spec = 0.0;\n"
    "                    if(ndoth > 0.0) spec = (uMatShininess > 0.0) ? pow(ndoth, uMatShininess) : 1.0;\n"
    "                    lit += atten * matSpec.rgb * uLightSpecular[i].rgb * spec;\n"
    "                }\n"
    "            }\n"
    "        }\n"
    "        vColor = vec4(min(lit, vec3(1.0)), matDiff.a);\n"
    "    } else {\n"
    "        vColor = aColor;\n"
    "    }\n"
    "    gl_Position = uMVP * aPos;\n"
    // 末地天空盒角点在低渲染距离下会超出天空投影远平面（原版 MC-41822）。
    // 仅对该笔绘制把 z 夹到远平面内，x/y/w 不变，投影几何与正常距离一致。
    "    if(uNoFarClip && gl_Position.w > 0.0) gl_Position.z = min(gl_Position.z, gl_Position.w * 0.999);\n"
    "}\n";

// MathCode 2026-10-04 [SHD] shader 可视化调试：config.json "shaderDebug"=1/2/3
// 时把 shader 内部值直接画到片元上（视觉裁决 GL 真值与 shader 实际执行的差异）：
// 1 = lightmap 采样色（图标全白=采样正确；暗=shader 内采样值暗）
// 2 = 顶点色 vColor（白=顶点色正确）
// 3 = 纹理采样 c（显示 atlas 采样内容）
// 0/缺省 = 正常渲染。调试完成后删除。
static char fp_fragment_shader_buf[4096];
static const char* fp_fragment_shader_src = fp_fragment_shader_buf;
// 原始 shader 源的静态底版（%s 处按 config 插入调试行）
static const char* fp_fragment_shader_tpl =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec4 vColor;\n"
    "in vec2 vUV;\n"
    "in vec2 vUV1;\n"
    "in vec3 vNormal;\n"
    "uniform sampler2D uTex;\n"
    "uniform bool uUseTex;\n"
    "uniform bool uUseColor;\n"
    "uniform vec4 uColor;\n"
    "uniform bool uSingle;\n"
    "uniform int uAlphaFunc;\n"
    "uniform float uAlphaRef;\n"
    "uniform bool uLightTint;\n"
    "uniform vec4 uLightColor;\n"
    "uniform sampler2D uLightMap;\n"
    "uniform int uUseLightMap;\n"
    "uniform highp vec4 uLightMapUV4;\n"
    "uniform bool uGuiLighting;\n"
    "uniform vec3 uGuiLight0;\n"
    "uniform vec3 uGuiLight1;\n"
    "uniform bool uLighting;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    vec4 c = vec4(1.0);\n"
    "    if(uUseTex) {\n"
    "        vec4 t = texture(uTex, vUV);\n"
    "        if(uSingle) c = vec4(t.r, t.r, t.r, t.r);\n"
    "        else c = t;\n"
    "    }\n"
    "    vec4 vc = (uUseColor || uLighting) ? vColor : uColor;\n"
    "    vec4 fc = c * vc;\n"
    "    if(uLightTint) fc.rgb = mix(fc.rgb, uLightColor.rgb, uLightColor.a);\n"
    "    if(uGuiLighting) {\n"
    "        vec3 n = normalize(vNormal);\n"
    "        float diffuse = max(dot(n, normalize(uGuiLight0)), 0.0)\n"
    "                     + max(dot(n, normalize(uGuiLight1)), 0.0);\n"
    "        fc.rgb *= min(0.4 + 0.6 * diffuse, 1.0);\n"
    "    }\n"
    "    // 昼夜亮度：原版 enableLightmap() 在 unit1 的纹理矩阵上做\n"
    "    // scale(1/256) + translate(8,8)，把 0..240 的 lightmap 像素坐标\n"
    "    // 变成每个 16x16 texel 的中心坐标。必须保留这个半 texel 偏移，\n"
    "    // 否则 240/16=0.9375 落在 texel14/15 边界，GUI 满亮物品会被\n"
    "    // GL_LINEAR 混入较暗的 texel14。\n"
    "    if(uUseLightMap == 1) fc.rgb *= texture(uLightMap, (vUV1 + 8.0) / 256.0).rgb;\n"
    "    else if(uUseLightMap == 2) {\n"
    "        vec2 lmuv2 = uUseColor ? uColor.xy : uLightMapUV4.xy;\n"
    "        fc.rgb *= texture(uLightMap, (lmuv2 + 0.5) / 16.0).rgb;\n"
    "    }\n"
    // 固定管线多纹理：Forge CloudRenderer 把世界云色写进 unit1 的 1x1
    // COLOR_TEX 并按 GL_MODULATE 与 unit0 云纹理相乘（原版/Forge 云几何
    // 顶点色只含 0.7/0.8/0.9 面明暗，不含昼夜天气色）。忽略 unit1 会让
    // 夜间雨天云保持白底灰（2026-12-30 夜间云亮白根因）。1x1 纹理任意
    // 坐标等价，取中心 (0.5,0.5)。
    "    else if(uUseLightMap == 3) fc *= texture(uLightMap, vec2(0.5));\n"
    "%s"
    "    bool atpass = true;\n"
    "    if(uAlphaFunc == 0) atpass = false;\n"
    "    else if(uAlphaFunc == 1) atpass = fc.a < uAlphaRef;\n"
    "    else if(uAlphaFunc == 2) atpass = abs(fc.a - uAlphaRef) < 0.0039;\n"
    "    else if(uAlphaFunc == 3) atpass = fc.a <= uAlphaRef;\n"
    "    else if(uAlphaFunc == 4) atpass = fc.a > uAlphaRef;\n"
    "    else if(uAlphaFunc == 5) atpass = abs(fc.a - uAlphaRef) >= 0.0039;\n"
    "    else if(uAlphaFunc == 6) atpass = fc.a >= uAlphaRef;\n"
    "    if(!atpass) discard;\n"
    "    fragColor = fc;\n"
    "}\n";

// ---- 内部状态 ----
static GLuint fp_program = 0;
// 实际绑定在 GL 上的 program。默认固定管线 program 采用“粘性”策略：
// 固定管线绘制结束后不再 glUseProgram(0)，而是保持 fp_program 绑定，
// 同时把 current_context->program（应用视角的逻辑值）恢复为 0；
// 下一次固定管线绘制直接复用，省掉每次 draw 的两次 glUseProgram。
static GLuint fp_actual_program = 0;
// 应用是否曾绑定过 GL_ELEMENT_ARRAY_BUFFER。未绑定过时其 EAB 恒为 0，
// QUADS 路径可免去每次 draw 的 GL_ELEMENT_ARRAY_BUFFER_BINDING 同步查询。
static bool fp_app_eab_bound = false;
static GLint fp_mvp_loc = -1;
static GLint fp_tex_loc = -1;
static GLint fp_usetex_loc = -1;
static GLint fp_usecolor_loc = -1;
static GLint fp_color_loc = -1;
static GLint fp_alphafunc_loc = -1;
static GLint fp_alpharef_loc = -1;
static GLint fp_single_loc = -1;
static GLint fp_lighttint_loc = -1;
static GLint fp_lightcolor_loc = -1;
static GLint fp_lightmap_loc = -1;
static GLint fp_uselightmap_loc = -1;
static GLint fp_lightmapuv_loc = -1;
static GLint fp_normalmatrix_loc = -1;
static GLint fp_guilighting_loc = -1;
static GLint fp_guilight0_loc = -1;
static GLint fp_guilight1_loc = -1;
static GLint fp_nofarclip_loc = -1;
static GLint fp_lighting_loc = -1;
static GLint fp_curcolor_loc = -1;
static GLint fp_modelview_loc = -1;
static GLint fp_colormaterial_loc = -1;
static GLint fp_colormaterialmode_loc = -1;
static GLint fp_localviewer_loc = -1;
static GLint fp_matambient_loc = -1;
static GLint fp_matdiffuse_loc = -1;
static GLint fp_matspecular_loc = -1;
static GLint fp_matemsision_loc = -1;
static GLint fp_matshininess_loc = -1;
static GLint fp_lightmodelambient_loc = -1;
static GLint fp_lightmask_loc = -1;
static GLint fp_lightpos_loc = -1;
static GLint fp_lightambient_loc = -1;
static GLint fp_lightdiffuse_loc = -1;
static GLint fp_lightspecular_loc = -1;
static GLint fp_lightatten_loc = -1;
static GLint fp_lightspot_loc = -1;
static GLuint fp_vbo = 0;
static GLuint fp_vbo_pos = 0;
static GLuint fp_vbo_color = 0;
static GLuint fp_vbo_uv = 0;
static GLuint fp_vbo_normal = 0;
static GLuint fp_vao = 0;
// 显示列表回放客户端索引时使用的 scratch EBO（随 context 重建）
static GLuint fp_index_ebo = 0;
static GLsizeiptr fp_index_ebo_cap = 0;
static GLuint fp_saved_vao = 0;
// 当前实际绑定在 GL 上的 VAO（CPU 跟踪，替代每次绘制前的
// glGetIntegerv(GL_VERTEX_ARRAY_BINDING) 同步查询）。内部所有 VAO 绑定
// 走 fp_gl_bind_vao()（相同则跳过驱动调用），应用侧绑定经 glBindVertexArray
// 包装器通知 fp_set_bound_vao()。
static GLuint fp_bound_vao = 0;
// fp_vao 的 attribute 启用位图缓存（bit = FP_ATTR_*）：连续同类绘制
// （区块/矩形/文字）格式不变时跳过重复的 glEnable/DisableVertexAttribArray。
// 任何应用侧 generic attribute 调用都会使缓存失效（fp_invalidate_attr_cache）。
static unsigned fp_attr_mask = 0;
static bool fp_attr_mask_valid = false;
static bool fp_vao_active = false;
// GL_PRIMITIVE_RESTART_FIXED_INDEX 是否已启用（CPU 跟踪，替代 glIsEnabled 查询）
static bool fp_restart_enabled = false;
static bool fp_init_done = false;

// 默认 shader uniform 缓存：值没变就不重传（每次批次提交省约 10 次 glUniform）
static bool fp_uniforms_initialized = false;
static GLfloat fp_last_mvp[FP_MATRIX_SIZE];
static GLint fp_last_tex = -1;
static GLint fp_last_usetex = -1;
static GLint fp_last_usecolor = -1;
static GLfloat fp_last_color[4];
static GLint fp_last_single = -1;
static GLint fp_last_lighttint = -1;
static GLfloat fp_last_lightcolor[4];
static GLint fp_last_alphafunc = -1;
static GLfloat fp_last_alpharef = 0.0f;
static GLint fp_last_uselightmap = -1;
static GLint fp_last_lightmapuv_set = -1;
static GLfloat fp_last_lightmap_uv[2] = {0.5f, 0.5f};
static GLfloat fp_last_gui_normal[9];
static GLfloat fp_last_gui_light0[3];
static GLfloat fp_last_gui_light1[3];
static GLint fp_last_nofarclip = -1;
static GLint fp_last_lighting = -1;
static GLfloat fp_last_modelview[FP_MATRIX_SIZE];
static GLfloat fp_last_curcolor[4];
static bool fp_last_modelview_valid = false;
static bool fp_last_curcolor_valid = false;
// 本次固定管线绘制是否为末地天空盒（关闭远平面裁剪，见 fp_is_end_sky_quad）
static bool fp_draw_nofarclip = false;

// alpha test 状态（MC 1.12 文字渲染依赖 GL_ALPHA_TEST）
static bool fp_alpha_test = false;
static GLenum fp_alpha_test_func = 0x0207;   // GL_ALWAYS
static GLfloat fp_alpha_ref = 0.0f;
// 桌面固定管线状态查询（glGetIntegerv/glGetBooleanv/glGetFloatv）模拟所需的状态：
// GLES 3.x 不认识这些 pname，直接转发会得到 GL_INVALID_ENUM 且输出保持不变。
// DS 的 OpenGlState 用它们做快照/恢复，读回 0 会把 GL_TEXTURE_2D、alpha test、
// depthMask 等错误地关掉。这里按真实调用顺序跟踪。
static bool fp_depth_mask = true;
static bool fp_normalize_enabled = false;
static bool fp_rescale_normal_enabled = false;
// GLES 只有填充光栅化，没有桌面 GL_POLYGON_MODE；记录应用设置供查询返回，
// 避免 glGetIntegerv(GL_POLYGON_MODE) 透传到 ES 驱动报 GL_INVALID_ENUM。
static GLenum fp_polygon_mode = GL_FILL;
// 桌面 GL_SHADE_MODEL 状态（默认 GL_SMOOTH），供 glGetIntegerv/glIsEnabled 查询。
static GLenum fp_shade_model_state = 0x1D01; // GL_SMOOTH
// 箭矢满亮开关（config.json arrowFullBright，默认关）：开启后 RenderArrow 这类
// 无顶点 lightmap 的 POSITION_TEX 绘制使用 (240,240) 而不是当前实体光照。
static bool fp_arrow_full_bright = false;
// 混合状态 CPU 跟踪：GL_BLEND 开关 + blend func。桌面 GL 默认 blend func
// 是 (ONE, ZERO)；MC 的 GlStateManager 总在 enableBlend 前显式设置，
// 这里主要用于批次快照的对比/应用/恢复。
static bool fp_blend_enabled = false;
static GLenum fp_blend_sfactor_rgb = GL_ONE;
static GLenum fp_blend_dfactor_rgb = GL_ZERO;
static GLenum fp_blend_sfactor_alpha = GL_ONE;
static GLenum fp_blend_dfactor_alpha = GL_ZERO;
// 客户端颜色数组是否真实启用（决定 shader 用顶点色还是当前色）
static bool fp_client_color_active = false;
// glClientActiveTexture 选中的客户端活动纹理单元。MC 1.12 的
// VertexBuffer.setupBufferState 会用 unit1 设置光照贴图坐标
// （glTexCoordPointer(2, GL_SHORT, 32, 24)），若不去重会覆盖 unit0 的
// 真实 UV（2 floats, offset 16），导致所有方块面采样到错误图集位置。
static GLenum fp_client_active_texture = GL_TEXTURE0;
// glActiveTexture 选中的活动纹理单元。固定管线模拟只消费 unit0 的纹理和
// 即时模式纹理坐标（unit1 是光照贴图，由默认 shader 忽略）。
static GLenum fp_active_texture = GL_TEXTURE0;
// 绑定的纹理是否为单通道（GL_ALPHA 映射 GL_R8），shader 走 uSingle 分支
static bool fp_bound_single_channel = false;

// 矩阵栈
static GLfloat fp_matrix_stack[FP_MATRIX_COUNT][FP_MAX_STACK_DEPTH][FP_MATRIX_SIZE];
static GLint fp_matrix_top[FP_MATRIX_COUNT] = {0, 0, 0};
static fp_matrix_mode_t fp_current_matrix = FP_MATRIX_MODELVIEW;

// 即时模式
static bool fp_immediate_active = false;
static GLenum fp_immediate_mode = 0;
static GLfloat* fp_immediate_vertices = NULL;
static GLsizei fp_immediate_count = 0;
static GLsizei fp_immediate_capacity = 0;
// 即时模式批量合并：MC 1.12 FontRenderer 每个字形一个 glBegin/glEnd，如果
// 每个 glEnd 都立刻上传 VBO + glDrawArrays，F3 一开每帧会多出几千次绘制。
// 这里把“状态一致”的连续 glBegin/glEnd 攒进同一个 CPU 缓冲，遇到状态变化、
// 应用侧绘制、清屏、读回或帧切换（eglSwapBuffers）再一次性提交。
static bool fp_batch_active = false;
static GLenum fp_batch_mode = 0;
static GLuint fp_batch_texture = 0;
static bool fp_batch_texture_enabled = false;
static bool fp_batch_single = false;
static bool fp_batch_light_tint = false;
static GLfloat fp_batch_light_color[4];
static bool fp_batch_alpha_test = false;
static GLenum fp_batch_alpha_func = GL_ALWAYS;
static GLfloat fp_batch_alpha_ref = 0.0f;
// 批次快照的混合状态：F3 段内 drawRect 会在行间开关 GL_BLEND/换 blend
// func，提交时（popMatrix）必须用录制时的混合状态绘制，否则文字会不带
// 混合画出（黑块）。
static bool fp_batch_blend_enabled = false;
static GLenum fp_batch_blend_sfactor_rgb = GL_ONE;
static GLenum fp_batch_blend_dfactor_rgb = GL_ZERO;
static GLenum fp_batch_blend_sfactor_alpha = GL_ONE;
static GLenum fp_batch_blend_dfactor_alpha = GL_ZERO;
static GLfloat fp_batch_mvp[FP_MATRIX_SIZE];
static GLfloat fp_batch_proj[FP_MATRIX_SIZE];
static GLfloat fp_batch_model[FP_MATRIX_SIZE];
// strip 图元批处理：每段 glBegin/glEnd 的起始顶点偏移，提交时用
// GL_PRIMITIVE_RESTART_FIXED_INDEX 断开，避免把两个字形的 strip 连成一条
// 大 strip 画出对角线。QUADS/LINES/TRIANGLES 不需要断开。
static GLsizei* fp_batch_prim_starts = NULL;
static GLsizei fp_batch_prim_count = 0;
static GLsizei fp_batch_prim_cap = 0;
// 批处理索引缓冲（strip 断开用），随 context 重建
static uint32_t* fp_batch_indices = NULL;
static GLsizei fp_batch_indices_cap = 0;
static GLuint fp_batch_ebo = 0;
// 下一次 fp_flush_immediate 是否走索引绘制（仅批处理 strip 时置位）
static bool fp_submit_indexed = false;
static const uint32_t* fp_submit_indices = NULL;
static GLsizei fp_submit_index_count = 0;
// QUADS 展开的可复用 scratch（避免每个 glEnd 一次 malloc/free）
static GLfloat* fp_quad_scratch = NULL;
static GLsizei fp_quad_scratch_cap = 0;
static GLfloat fp_current_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};

// F3 调试屏背景矩形批处理（阶段 B）：F3 每行 drawRect 都是
// glDrawArrays(GL_QUADS, POSITION, 4 顶点) + 关闭纹理 + 固定半透明底色。
// 立即绘制会让 F3 每帧多出 30 次 draw call；这里把这些矩形复制进 CPU 缓冲，
// 在矩阵/帧末冲刷点（popMatrix、swap、clear 等）合并成一次 glDrawArrays。
// 严格限定为 F3 底色（0x90505050、无顶点色数组、无纹理、正交投影），
// 其他 UI 矩形不命中时先冲刷已排队矩形再走原路径，保持绘制顺序。
static GLfloat* fp_rect_vertices = NULL;
static GLsizei fp_rect_vertex_count = 0;
static GLsizei fp_rect_vertex_cap = 0;
static GLfloat fp_rect_mvp[FP_MATRIX_SIZE];
static bool fp_rect_alpha_test = false;
static GLenum fp_rect_alpha_func = GL_ALWAYS;
static GLfloat fp_rect_alpha_ref = 0.0f;
static bool fp_rect_light_tint = false;
static GLfloat fp_rect_light_color[4];
static bool fp_rect_blend_enabled = false;
static GLenum fp_rect_blend_sfactor_rgb = GL_ONE;
static GLenum fp_rect_blend_dfactor_rgb = GL_ZERO;
static GLenum fp_rect_blend_sfactor_alpha = GL_ONE;
static GLenum fp_rect_blend_dfactor_alpha = GL_ZERO;

// ---- 固定管线雾状态（GLSL 1.20 兼容着色器用）----
// 桌面 glFog* 的参数由驱动保存，供 #version 120 着色器的 gl_Fog 结构体
// 与 gl_FogFragCoord 使用。LTW 默认 shader 不渲染雾，但 mod 着色器会读。
static GLfloat fp_fog_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
static GLfloat fp_fog_density = 1.0f;
static GLfloat fp_fog_start = 0.0f;
static GLfloat fp_fog_end = 1.0f;
static GLint fp_fog_mode = 0x2601; // GL_LINEAR
static GLfloat fp_fog_scale = 1.0f;
static GLfloat fp_current_texcoord[4] = {0.0f, 0.0f, 0.0f, 1.0f};

// 客户端数组
static GLint fp_client_vertex_size = 0;
static GLenum fp_client_vertex_type = GL_FLOAT;
static GLsizei fp_client_vertex_stride = 0;
static const void* fp_client_vertex_ptr = NULL;
static GLint fp_client_vertex_abo = 0;
static GLint fp_client_texcoord_size = 0;
static GLenum fp_client_texcoord_type = GL_FLOAT;
static GLsizei fp_client_texcoord_stride = 0;
static const void* fp_client_texcoord_ptr = NULL;
static GLint fp_client_texcoord_abo = 0;
static GLint fp_client_color_abo = 0;
// 记录各数组设置时的 ARRAY_BUFFER 绑定状态：设置时未绑定 buffer（abo==0）
// 说明 pointer 是客户端 CPU 指针（GLES 禁止，绘制时需拷贝到 VBO）；
// 已绑定（abo!=0）说明 pointer 是 VBO 偏移（可直通）。
// MathCode: 实体常量 lightmap 快照的 VBO 数据源缓存——MC Tessellator 用
// glBufferSubData 上传交错顶点数据（此刻 data 仍是有效 CPU 指针），记录
// (abo → data)，unit1 指针设置时（VBO 路径）用指针偏移免费解引用 UV1，
// 避免每帧 glGetBufferSubData/MapBufferRange 读回 GPU。
static struct {
    GLuint abo;
    GLintptr offset;
    const void* data;
    GLsizeiptr size;
} fp_vbo_upload_cache = {0, 0, NULL, 0};
// unit1（光照贴图）纹理坐标客户端数组：MC 1.12 方块渲染在 unit1 上提供
// lightmap 亮度 UV（GL_SHORT，值 0-15），固定管线把它乘进片元色实现昼夜
// 明暗。以前被忽略导致夜晚像白天（夜视效果）。
static GLint fp_client_texcoord1_size = 0;
static GLenum fp_client_texcoord1_type = GL_FLOAT;
static GLsizei fp_client_texcoord1_stride = 0;
static const void* fp_client_texcoord1_ptr = NULL;
static GLint fp_client_texcoord1_abo = 0;
static bool fp_client_texcoord1_enabled = false;
// MathCode: 2026-08-11 GUI 变色修复——unit1 指针"本次设置过"标记。
// MC 桌面语义：WorldVertexBufferUploader.draw 每次绘制前设置全部数组指针，
// 带 lightmap 的格式会设 unit1 指针，无 lightmap 的格式（GUI 矩形）不设。
// 仅凭残留指针/off 检查无法区分（Tessellator 复用全局缓冲，残留指针的
// 偏移恰好在本次缓冲范围内），导致 GUI 矩形被 lightmap 误调制（变色）。
// 此标记在 unit1 glTexCoordPointer 时置位，绘制入口消费并清零：
// 只有"本次绘制前设置过 unit1 指针"才视为 lightmap 数据有效。
static bool fp_client_texcoord1_touched = false;
// 当前绘制路径是否真实提供了 unit1 坐标（方块渲染）。与
// fp_client_texcoord1_enabled 分开：MC 的残留状态（GUI/文字段）不会误开
// lightmap 采样，否则文字/矩形会被 lightmap 纹理调制变色。
static bool fp_client_uv1_active = false;
// 实体常量 lightmap：生物/玩家/掉落物模型走显示列表回放，顶点无 unit1
// 坐标（桌面固定管线同样如此）。绘制时用"最近一次方块渲染的首顶点
// lightmap UV"做常量采样，实体整体亮度随场景昼夜变化。
static bool fp_lightmap_const_active = false;
// Tessellator 的 ITEM 顶点格式没有 UV1，手持物和背包图标都由下方的绘制分支
// 设置常量 lightmap。透视世界绘制读取 fp_cur_lm_uv；正交 GUI 绘制读取满亮镜像。
// 每笔绘制后由 draw 包装器清除 fp_lightmap_const_active，避免影响后续绘制。
static bool fp_const_from_draw = false;
// 最近一次方块渲染首顶点的 lightmap UV（归一化 0-1），由
// fp_upload_client_arrays 在 CPU 路径拷贝（数据在绘制时刻仍有效）。
static bool fp_last_lightmap_uv_valid = false;
static GLfloat fp_last_lightmap_uv_snap[2] = {0.0f, 0.0f};
// 诊断：LTW_LIGHTMAP_TRACE=1 时打印 lightmap 相关状态变化（需 LTW_ENABLE_PROBES=1）
#if LTW_ENABLE_PROBES
bool ltw_lightmap_trace = false;
bool ltw_tex_trace = false;
static unsigned ltw_tex_trace_frame = 0;
static int ltw_lm_trace_state = -1;
// [TEX] v2：ITEM 绘制 pending 标记（prepare 置位，set_default_uniforms 末尾消费打印）
static bool fp_tex_probe_pending = false;
#endif
static GLint fp_client_color_size = 0;
static GLenum fp_client_color_type = GL_FLOAT;
static GLsizei fp_client_color_stride = 0;
static const void* fp_client_color_ptr = NULL;
static GLenum fp_client_normal_type = GL_FLOAT;
static GLsizei fp_client_normal_stride = 0;
static const void* fp_client_normal_ptr = NULL;
// MathCode 2026-09-28：本次绘制是否真实调用过 glNormalPointer（ITEM 格式
// 判别）。每绘制消费清零，避免残留指针把 BLOCK/GUI 误判成 ITEM。
static bool fp_client_normal_touched = false;
static GLint fp_client_normal_abo = 0;
static bool fp_client_vertex_enabled = false;
static bool fp_client_texcoord_enabled = false;
static bool fp_client_color_enabled = false;
static bool fp_client_normal_enabled = false;

// 固定管线光照状态（GL_LIGHTING/GL_LIGHT0..7/材质/GL_COLOR_MATERIAL）。
// 方向光位置在 glLight(GL_POSITION) 调用时按当时的 MODELVIEW 变换到 eye
// space；GUI 标准物品光照（fp_gui_standard_lighting）与通用顶点光照共用
// 这些状态，通用光照由默认 shader 的顶点阶段计算。
static bool fp_lighting_enabled = false;
static bool fp_light_enabled[FP_MAX_LIGHTS];
static GLfloat fp_light_position[FP_MAX_LIGHTS][3];
static bool fp_light_position_valid[FP_MAX_LIGHTS];
static GLfloat fp_light_pos_eye[FP_MAX_LIGHTS][4];
static GLfloat fp_light_diffuse[FP_MAX_LIGHTS][4];
static GLfloat fp_light_ambient[FP_MAX_LIGHTS][4];
static GLfloat fp_light_specular[FP_MAX_LIGHTS][4];
static bool fp_light_diffuse_valid[FP_MAX_LIGHTS];
static bool fp_light_ambient_valid[FP_MAX_LIGHTS];
static bool fp_light_specular_valid[FP_MAX_LIGHTS];
static GLfloat fp_light_atten[FP_MAX_LIGHTS][4];   // const,linear,quad,cos(cutoff)
static GLfloat fp_light_spot[FP_MAX_LIGHTS][4];    // dir xyz, exponent
static GLfloat fp_light_model_ambient[4];
static bool fp_light_model_ambient_valid = false;
static bool fp_light_model_local_viewer = false;
static bool fp_light_model_two_side = false;
static GLfloat fp_mat_ambient[4];
static GLfloat fp_mat_diffuse[4];
static GLfloat fp_mat_specular[4];
static GLfloat fp_mat_emission[4];
static GLfloat fp_mat_shininess = 0.0f;
static GLfloat fp_current_normal[3] = {0.0f, 0.0f, 1.0f};
static GLuint fp_lighting_revision = 1;
static GLuint fp_lighting_uploaded_revision = 0;
static bool fp_gui_item_shading_active = false;
#if LTW_ENABLE_PROBES
static unsigned fp_gui_item_trace_count = 0;
static uint64_t fp_gui_item_trace_signatures[128];
#endif

// 纹理状态
// MathCode: GL_TEXTURE_2D 启用状态是每个纹理单元独立的（桌面语义）。
// 原版 disableLightmap() 会在光照贴图单元（unit1）上关纹理，若只用一个
// bool 会把 unit0 的启用状态也带成 false，导致 GUI（准心/装备栏等不显式
// enableTexture2D 的绘制）变成白色方块。
static bool fp_texture_enabled[FP_TEXENV_UNITS];
static GLuint fp_bound_texture = 0;
// unit1（光照贴图）绑定纹理，由 glBindTexture 包装器按活动单元 CPU 维护。
// 方块渲染时 MC 每帧把它绑到 lightmap 纹理（16x16 亮度渐变）。
static GLuint fp_bound_texture1 = 0;
// unit1 当前绑定是否为多纹理颜色调制纹理（Forge CloudRenderer 的 1x1
// COLOR_TEX；lightmap 是 16x16）。为真且 unit1 启用、无 UV1/常量 lightmap
// 时，shader 以模式 3 采样 unit1 乘进片元色。
static bool fp_bound_texture1_color_tex = false;
// unit0 绑定是否由 glBindTexture 包装器可靠维护。为真时绘制路径不再向驱动
// 查询 GL_TEXTURE_BINDING_2D（每字形 2 次同步查询，F3 文字路径的主要开销）。
static bool fp_bound_texture_valid = false;

// MathCode: 纹理环境状态模拟（2026-08 新增，修复生物受伤红闪）
// 桌面 GL_TEXTURE_ENV：GLES 3.x 没有 glTexEnv/纹理
// 合并。MC 1.12 用单元1（光照贴图）的 GL_COMBINE/GL_INTERPOLATE +
// GL_TEXTURE_ENV_COLOR 实现受伤红闪（env color = (1,0,0,0.3)）与亮度调整。
// 这里只跟踪固定管线实际用到的单元（0=主纹理 1=光照贴图 2=亮度纹理），
// 默认 shader 在绘制时按需应用。
typedef struct {
    GLint env_mode;      // GL_TEXTURE_ENV_MODE（默认 GL_MODULATE）
    GLint combine_rgb;   // GL_COMBINE_RGB
    GLint src0_rgb;      // GL_SOURCE0_RGB
    GLint src2_rgb;      // GL_SOURCE2_RGB（插值因子来源）
    GLint operand2_rgb;  // GL_OPERAND2_RGB
    GLfloat color[4];    // GL_TEXTURE_ENV_COLOR
} fp_texenv_unit_t;
static fp_texenv_unit_t fp_texenv_state[FP_TEXENV_UNITS];
// unit1 是否处于“常量色插值”合并模式（受伤红闪/亮度色的生效条件）
static bool fp_light_tint = false;

// 单通道纹理格式缓存：GL_TEXTURE_INTERNAL_FORMAT 在纹理分配后不会变化，
// 没必要每次 glBindTexture/绘制都向驱动查询。直接映射槽 + 世代号，
// glTexImage2D/glCopyTexImage2D 等可能改变格式的入口统一使缓存失效。
#define FP_TEXFMT_CACHE_SIZE 64
typedef struct {
    GLuint texture;
    bool single_channel;
    GLint width;
    GLint height;
    uint32_t epoch;
    const void* ctx;             // 建立缓存的 context_t*，防跨 context 误用
} fp_texfmt_entry_t;
static fp_texfmt_entry_t fp_texfmt_cache[FP_TEXFMT_CACHE_SIZE];
static uint32_t fp_texfmt_epoch = 1;

// 前向声明
static int fp_texenv_unit_index(GLenum unit);
static size_t fp_type_bytes(GLenum type);
static void fp_set_default_uniforms(void);
static void fp_refresh_bound_texture(void);
static void fp_batch_begin(void);
static bool fp_batch_state_matches(GLenum mode);
void fp_flush_immediate_batch(void);
static void fp_flush_rect_batch(void);
static void fp_attrib_reset(void);

// ---- 内部工具 ----
static void fp_mat_mul(GLfloat* out, const GLfloat* a, const GLfloat* b) {
    // out = a * b（列主序 4x4）
    GLfloat t[FP_MATRIX_SIZE];
    for(int c = 0; c < 4; c++) {
        for(int r = 0; r < 4; r++) {
            t[c * 4 + r] =
                a[0 * 4 + r] * b[c * 4 + 0] +
                a[1 * 4 + r] * b[c * 4 + 1] +
                a[2 * 4 + r] * b[c * 4 + 2] +
                a[3 * 4 + r] * b[c * 4 + 3];
        }
    }
    memcpy(out, t, sizeof(t));
}

static void fp_normal_matrix(GLfloat out[9]) {
    const GLfloat* m = fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]];
    GLfloat a = m[0], b = m[4], c = m[8];
    GLfloat d = m[1], e = m[5], f = m[9];
    GLfloat g = m[2], h = m[6], i = m[10];
    GLfloat cofactors[9] = {
        e * i - f * h, c * h - b * i, b * f - c * e,
        f * g - d * i, a * i - c * g, c * d - a * f,
        d * h - e * g, b * g - a * h, a * e - b * d
    };
    GLfloat determinant = a * cofactors[0] + b * cofactors[3] + c * cofactors[6];
    if(fabsf(determinant) < 1.0e-8f) {
        memset(out, 0, 9 * sizeof(*out));
        out[0] = out[4] = out[8] = 1.0f;
        return;
    }
    GLfloat inv_det = 1.0f / determinant;
    for(int n = 0; n < 9; n++) out[n] = cofactors[n] * inv_det;
}

static GLint fp_last_guilighting = -1;
static bool fp_color_material_enabled = false;
static bool fp_color_material_configured = false;
static GLenum fp_color_material_mode = GL_AMBIENT_AND_DIFFUSE;

static void fp_lighting_dirty(void) {
    fp_lighting_revision++;
    if(fp_lighting_revision == 0) fp_lighting_revision = 1;
}

static bool fp_is_orthographic_projection(void) {
    const GLfloat* projection = fp_matrix_stack[FP_MATRIX_PROJECTION]
                                               [fp_matrix_top[FP_MATRIX_PROJECTION]];
    return fabsf(projection[11]) < 1.0e-5f &&
           fabsf(projection[15] - 1.0f) < 1.0e-5f;
}

// MC 1.12.2 RenderArrow：POSITION_TEX（pos@0 + uv@12，stride 20，无颜色/法线/
// unit1 数组），绘制前 enableRescaleNormal，亮度由 RenderManager 在 doRender
// 前设置的 unit1 粘性 lightmap 坐标决定。太阳/月亮/世界边界也用 POSITION_TEX，
// 但不启用 GL_RESCALE_NORMAL，用该标志区分，避免被夜间 lightmap 压暗。
static bool fp_is_arrow_pos_tex_draw(bool orthographic) {
    if(orthographic || !fp_rescale_normal_enabled || !fp_texture_enabled[0]) return false;
    if(!fp_client_vertex_enabled || !fp_client_texcoord_enabled) return false;
    if(fp_client_color_enabled || fp_client_normal_enabled) return false;
    if(fp_client_vertex_size != 3 || fp_client_vertex_type != GL_FLOAT ||
       fp_client_vertex_stride != 20) return false;
    if(fp_client_texcoord_size != 2 || fp_client_texcoord_type != GL_FLOAT ||
       fp_client_texcoord_stride != 20) return false;
    if(fp_client_vertex_abo != fp_client_texcoord_abo) return false;
    if(fp_client_vertex_abo == 0 && (!fp_client_vertex_ptr || !fp_client_texcoord_ptr))
        return false;
    return (intptr_t)fp_client_texcoord_ptr - (intptr_t)fp_client_vertex_ptr == 12;
}

static bool fp_gui_standard_lighting(void) {
    if(!fp_lighting_enabled || !fp_color_material_enabled || !fp_color_material_configured ||
       !fp_light_enabled[0] || !fp_light_enabled[1] ||
       !fp_light_position_valid[0] || !fp_light_position_valid[1] ||
       !fp_light_diffuse_valid[0] || !fp_light_diffuse_valid[1] ||
       !fp_light_ambient_valid[0] || !fp_light_ambient_valid[1] ||
       !fp_light_specular_valid[0] || !fp_light_specular_valid[1] ||
       !fp_light_model_ambient_valid) return false;

    // 光照方向由 glLight(GL_POSITION) 调用时的 MODELVIEW 决定，不能写死成
    // enableGUIStandardItemLighting 的 -30°/165° 结果：GuiInventory 的玩家
    // 模型用 enableStandardItemLighting() 且外层还有 135°/180°/scale 变换，
    // 截获到的方向不同，但同样需要逐面漫反射（否则比原版亮 ~1.7 倍）。
    for(int channel = 0; channel < 3; channel++) {
        if(fabsf(fp_light_model_ambient[channel] - 0.4f) > 0.01f) return false;
        for(int light = 0; light < 2; light++) {
            if(!fp_light_position_valid[light] ||
               fabsf(fp_light_diffuse[light][channel] - 0.6f) > 0.01f ||
               fabsf(fp_light_ambient[light][channel]) > 0.01f ||
               fabsf(fp_light_specular[light][channel]) > 0.01f) return false;
        }
    }

    return fp_is_orthographic_projection();
}

#if LTW_ENABLE_PROBES
static uint64_t fp_gui_trace_hash_bytes(uint64_t hash, const void* data, size_t size) {
    const uint8_t* bytes = (const uint8_t*)data;
    for(size_t index = 0; index < size; index++) {
        hash = (hash ^ bytes[index]) * 1099511628211ull;
    }
    return hash;
}

static void fp_trace_gui_item(GLsizei count, bool orthographic, bool standard_lighting) {
    if(!ltw_lightmap_trace || !orthographic || count <= 0 ||
       fp_gui_item_trace_count >= 128) return;

    ptrdiff_t normal_offset = (fp_client_normal_ptr && fp_client_vertex_ptr)
                                  ? (intptr_t)fp_client_normal_ptr -
                                        (intptr_t)fp_client_vertex_ptr
                                  : -1;
    ptrdiff_t uv_offset = (fp_client_texcoord_ptr && fp_client_vertex_ptr)
                              ? (intptr_t)fp_client_texcoord_ptr -
                                    (intptr_t)fp_client_vertex_ptr
                              : -1;
    const GLfloat* modelview = fp_matrix_stack[FP_MATRIX_MODELVIEW]
                                               [fp_matrix_top[FP_MATRIX_MODELVIEW]];
    uint64_t signature = 14695981039346656037ull;
    signature = fp_gui_trace_hash_bytes(signature, &count, sizeof(count));
    signature = fp_gui_trace_hash_bytes(signature, &fp_bound_texture, sizeof(fp_bound_texture));
    signature = fp_gui_trace_hash_bytes(signature, &fp_client_vertex_abo,
                                        sizeof(fp_client_vertex_abo));
    signature = fp_gui_trace_hash_bytes(signature, &normal_offset, sizeof(normal_offset));
    signature = fp_gui_trace_hash_bytes(signature, &uv_offset, sizeof(uv_offset));
    signature = fp_gui_trace_hash_bytes(signature, modelview, 12 * sizeof(GLfloat));
    if(fp_client_vertex_abo == 0 && fp_client_vertex_ptr && fp_client_vertex_stride > 0) {
        signature = fp_gui_trace_hash_bytes(signature, fp_client_vertex_ptr,
                                            (size_t)fp_client_vertex_stride);
    }
    for(unsigned index = 0; index < fp_gui_item_trace_count; index++) {
        if(fp_gui_item_trace_signatures[index] == signature) return;
    }

    unsigned draw = ++fp_gui_item_trace_count;
    fp_gui_item_trace_signatures[draw - 1] = signature;
    GLfloat normal_matrix[9];
    fp_normal_matrix(normal_matrix);
    LTW_ERROR_PRINTF("[GUILIT] draw=%u count=%d enabled=%d standard=%d "
                     "light=%d/%d,%d/%d cm=%d/%d lm=%.2f,%.2f "
                     "L0=%.3f,%.3f,%.3f L1=%.3f,%.3f,%.3f "
                     "Ldiff=%.2f,%.2f,%.2f;%.2f,%.2f,%.2f "
                     "Lamb=%.2f,%.2f,%.2f;%.2f,%.2f,%.2f "
                     "Lamp=%.2f,%.2f,%.2f "
                     "MV=%.3f,%.3f,%.3f;%.3f,%.3f,%.3f;%.3f,%.3f,%.3f "
                     "N=%.3f,%.3f,%.3f;%.3f,%.3f,%.3f;%.3f,%.3f,%.3f",
                     draw, count, fp_gui_item_shading_active ? 1 : 0,
                     standard_lighting ? 1 : 0,
                     fp_light_enabled[0] ? 1 : 0, fp_light_position_valid[0] ? 1 : 0,
                     fp_light_enabled[1] ? 1 : 0, fp_light_position_valid[1] ? 1 : 0,
                     fp_color_material_enabled ? 1 : 0,
                     fp_color_material_configured ? 1 : 0,
                     fp_gui_lm_uv[0], fp_gui_lm_uv[1],
                     fp_light_position[0][0], fp_light_position[0][1], fp_light_position[0][2],
                     fp_light_position[1][0], fp_light_position[1][1], fp_light_position[1][2],
                     fp_light_diffuse[0][0], fp_light_diffuse[0][1], fp_light_diffuse[0][2],
                     fp_light_diffuse[1][0], fp_light_diffuse[1][1], fp_light_diffuse[1][2],
                     fp_light_ambient[0][0], fp_light_ambient[0][1], fp_light_ambient[0][2],
                     fp_light_ambient[1][0], fp_light_ambient[1][1], fp_light_ambient[1][2],
                     fp_light_model_ambient[0], fp_light_model_ambient[1],
                     fp_light_model_ambient[2],
                     modelview[0], modelview[4], modelview[8],
                     modelview[1], modelview[5], modelview[9],
                     modelview[2], modelview[6], modelview[10],
                     normal_matrix[0], normal_matrix[3], normal_matrix[6],
                     normal_matrix[1], normal_matrix[4], normal_matrix[7],
                     normal_matrix[2], normal_matrix[5], normal_matrix[8]);

    if(fp_client_vertex_abo != 0 || !fp_client_vertex_ptr || count <= 0 ||
       count > FP_MAX_VERTICES) {
        LTW_ERROR_PRINTF("[GUIITEM] draw=%u vbo=%d normalOff=%ld uvOff=%ld "
                         "tex0=%u tex1=%u texen0=%d texen1=%d",
                         draw, fp_client_vertex_abo, (long)normal_offset, (long)uv_offset,
                         fp_bound_texture, fp_bound_texture1,
                         fp_texture_enabled[0] ? 1 : 0, fp_texture_enabled[1] ? 1 : 0);
        return;
    }

    int8_t raw_normal[3] = {0, 0, 0};
    GLfloat position[3] = {0.0f, 0.0f, 0.0f};
    GLfloat uv[2] = {0.0f, 0.0f};
    if(normal_offset >= 0 && normal_offset + 3 <= fp_client_vertex_stride)
        memcpy(raw_normal, fp_client_normal_ptr, sizeof(raw_normal));
    if(fp_client_vertex_type == GL_FLOAT && fp_client_vertex_size >= 3) {
        memcpy(position, fp_client_vertex_ptr, sizeof(position));
    }
    if(uv_offset >= 0 && uv_offset + (ptrdiff_t)sizeof(uv) <= fp_client_vertex_stride &&
       fp_client_texcoord_type == GL_FLOAT)
        memcpy(uv, fp_client_texcoord_ptr, sizeof(uv));

    GLfloat normal[3];
    for(int row = 0; row < 3; row++) {
        int value = raw_normal[row];
        normal[row] = value < 0 ? (GLfloat)value / 128.0f : (GLfloat)value / 127.0f;
    }
    GLfloat eye_normal[3] = {
        normal_matrix[0] * normal[0] + normal_matrix[3] * normal[1] + normal_matrix[6] * normal[2],
        normal_matrix[1] * normal[0] + normal_matrix[4] * normal[1] + normal_matrix[7] * normal[2],
        normal_matrix[2] * normal[0] + normal_matrix[5] * normal[1] + normal_matrix[8] * normal[2]
    };
    GLfloat normal_length = sqrtf(eye_normal[0] * eye_normal[0] +
                                  eye_normal[1] * eye_normal[1] +
                                  eye_normal[2] * eye_normal[2]);
    if(normal_length > 1.0e-8f) {
        for(int axis = 0; axis < 3; axis++) eye_normal[axis] /= normal_length;
    }
    GLfloat diffuse0 = eye_normal[0] * fp_light_position[0][0] +
                       eye_normal[1] * fp_light_position[0][1] +
                       eye_normal[2] * fp_light_position[0][2];
    GLfloat diffuse1 = eye_normal[0] * fp_light_position[1][0] +
                       eye_normal[1] * fp_light_position[1][1] +
                       eye_normal[2] * fp_light_position[1][2];
    LTW_ERROR_PRINTF("[GUIITEM] draw=%u pos=%.3f,%.3f,%.3f uv=%.5f,%.5f "
                     "normal=%d,%d,%d eye=%.3f,%.3f,%.3f dot=%.3f,%.3f "
                     "tex0=%u tex1=%u texen0=%d texen1=%d",
                     draw, position[0], position[1], position[2], uv[0], uv[1],
                     raw_normal[0], raw_normal[1], raw_normal[2],
                     eye_normal[0], eye_normal[1], eye_normal[2], diffuse0, diffuse1,
                     fp_bound_texture, fp_bound_texture1,
                     fp_texture_enabled[0] ? 1 : 0, fp_texture_enabled[1] ? 1 : 0);

    if(normal_offset < 0 || normal_offset + 3 > fp_client_vertex_stride) return;
    for(GLsizei vertex = 0; vertex < count && vertex < 24; vertex += 4) {
        const int8_t* raw = (const int8_t*)fp_client_vertex_ptr +
                            (size_t)vertex * (size_t)fp_client_vertex_stride + normal_offset;
        GLfloat normal[3];
        for(int axis = 0; axis < 3; axis++) {
            normal[axis] = raw[axis] < 0 ? (GLfloat)raw[axis] / 128.0f
                                         : (GLfloat)raw[axis] / 127.0f;
        }
        GLfloat eye[3] = {
            normal_matrix[0] * normal[0] + normal_matrix[3] * normal[1] +
                normal_matrix[6] * normal[2],
            normal_matrix[1] * normal[0] + normal_matrix[4] * normal[1] +
                normal_matrix[7] * normal[2],
            normal_matrix[2] * normal[0] + normal_matrix[5] * normal[1] +
                normal_matrix[8] * normal[2]
        };
        GLfloat length = sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
        if(length > 1.0e-8f)
            for(int axis = 0; axis < 3; axis++) eye[axis] /= length;
        GLfloat dot0 = eye[0] * fp_light_position[0][0] +
                       eye[1] * fp_light_position[0][1] + eye[2] * fp_light_position[0][2];
        GLfloat dot1 = eye[0] * fp_light_position[1][0] +
                       eye[1] * fp_light_position[1][1] + eye[2] * fp_light_position[1][2];
        LTW_ERROR_PRINTF("[GUIFACE] draw=%u vertex=%d n=%d,%d,%d eye=%.2f,%.2f,%.2f "
                         "dot=%.2f,%.2f shade=%.2f",
                         draw, vertex, raw[0], raw[1], raw[2], eye[0], eye[1], eye[2],
                         dot0, dot1,
                         fminf(0.4f + 0.6f * (fmaxf(dot0, 0.0f) + fmaxf(dot1, 0.0f)), 1.0f));
    }
}
#endif

void fp_set_fixed_lighting_cap(GLenum cap, bool enabled) {
    if(cap == GL_LIGHTING) {
        fp_lighting_enabled = enabled;
        fp_lighting_dirty();
    } else if(cap >= GL_LIGHT0 && cap <= GL_LIGHT7) {
        int index = (int)(cap - GL_LIGHT0);
        if(index >= 0 && index < FP_MAX_LIGHTS) {
            fp_light_enabled[index] = enabled;
            fp_lighting_dirty();
        }
    } else if(cap == GL_COLOR_MATERIAL) {
        fp_color_material_enabled = enabled;
        fp_lighting_dirty();
    } else if(cap == GL_NORMALIZE) {
        fp_normalize_enabled = enabled;
    } else if(cap == GL_RESCALE_NORMAL) {
        fp_rescale_normal_enabled = enabled;
    }
}

// glDepthMask 包装器通知
void fp_set_depth_mask(bool enabled) { fp_depth_mask = enabled; }

// glPolygonMode 包装器通知（GLES 仅支持 GL_FILL，记录 front 模式用于查询）
void fp_set_polygon_mode(GLenum face, GLenum mode) {
    if(face == GL_FRONT || face == GL_FRONT_AND_BACK) fp_polygon_mode = mode;
}

// 桌面固定管线状态查询模拟。返回 true 表示 pname 已由 LTW 的 CPU 跟踪状态
// 回答，调用方不能再转发给 GLES（GLES 会报 GL_INVALID_ENUM 并保留旧值）。
bool fp_query_fixed_state_int(GLenum pname, GLint* out) {
    if(!out) return false;
    switch(pname) {
        case GL_TEXTURE_2D: {
            int idx = fp_texenv_unit_index(fp_active_texture);
            if(idx < 0 || idx >= FP_TEXENV_UNITS) return false;
            *out = fp_texture_enabled[idx] ? 1 : 0;
            return true;
        }
        case GL_ALPHA_TEST:      *out = fp_alpha_test ? 1 : 0; return true;
        case GL_ALPHA_TEST_FUNC: *out = (GLint)fp_alpha_test_func; return true;
        case GL_LIGHTING:        *out = fp_lighting_enabled ? 1 : 0; return true;
        case GL_COLOR_MATERIAL:  *out = fp_color_material_enabled ? 1 : 0; return true;
        case GL_LIGHT0: case GL_LIGHT1: case GL_LIGHT2: case GL_LIGHT3:
        case GL_LIGHT4: case GL_LIGHT5: case GL_LIGHT6: case GL_LIGHT7: {
            int index = (int)(pname - GL_LIGHT0);
            if(index >= 0 && index < FP_MAX_LIGHTS) {
                *out = fp_light_enabled[index] ? 1 : 0;
                return true;
            }
            return false;
        }
        case GL_DEPTH_WRITEMASK: *out = fp_depth_mask ? 1 : 0; return true;
        case GL_POLYGON_MODE:
            // 桌面 GL 返回 front/back 两个值；调用方（如 LWJGL glGetInteger）
            // 通常只给一个 int 缓冲，这里只写第一个值避免越界。
            *out = (GLint)fp_polygon_mode;
            return true;
        case GL_SHADE_MODEL:
            *out = (GLint)fp_shade_model_state;
            return true;
        case GL_FOG_MODE:
            *out = fp_fog_mode;
            return true;
        case GL_LIGHT_MODEL_LOCAL_VIEWER:
            *out = fp_light_model_local_viewer ? 1 : 0;
            return true;
        case GL_LIGHT_MODEL_TWO_SIDE:
            *out = fp_light_model_two_side ? 1 : 0;
            return true;
        case GL_NORMALIZE:       *out = fp_normalize_enabled ? 1 : 0; return true;
        case GL_RESCALE_NORMAL:  *out = fp_rescale_normal_enabled ? 1 : 0; return true;
        case GL_CURRENT_PROGRAM:
            *out = current_context ? (GLint)current_context->program : 0;
            return true;
        default: return false;
    }
}

bool fp_query_fixed_state_float(GLenum pname, GLfloat* out) {
    if(!out) return false;
    if(pname == GL_ALPHA_TEST_REF) {
        *out = fp_alpha_ref;
        return true;
    }
    // 桌面 GL 的向量/雾状态在 GLES 上同样没有对应查询，透传会报
    // GL_INVALID_ENUM；必须写满调用方期望的分量数（4 个 float）。
    if(pname == GL_FOG_COLOR) {
        memcpy(out, fp_fog_color, sizeof(fp_fog_color));
        return true;
    }
    if(pname == GL_CURRENT_COLOR) {
        memcpy(out, fp_current_color, sizeof(fp_current_color));
        return true;
    }
    if(pname == GL_FOG_DENSITY) { *out = fp_fog_density; return true; }
    if(pname == GL_FOG_START)   { *out = fp_fog_start; return true; }
    if(pname == GL_FOG_END)     { *out = fp_fog_end; return true; }
    GLint iv;
    if(fp_query_fixed_state_int(pname, &iv)) {
        *out = (GLfloat)iv;
        return true;
    }
    return false;
}

void fp_set_color_material(GLenum face, GLenum mode) {
    fp_color_material_configured = (face == GL_FRONT_AND_BACK &&
                                    mode == GL_AMBIENT_AND_DIFFUSE);
    fp_color_material_mode = mode;
    fp_lighting_dirty();
}

void fp_lightfv(GLenum light, GLenum pname, const GLfloat* params) {
    if(!params || light < GL_LIGHT0 || light > GL_LIGHT7) return;
    int index = (int)(light - GL_LIGHT0);
    if(index < 0 || index >= FP_MAX_LIGHTS) return;
    if(pname == GL_DIFFUSE || pname == GL_AMBIENT || pname == GL_SPECULAR) {
        GLfloat* dst = (pname == GL_DIFFUSE) ? fp_light_diffuse[index]
                      : (pname == GL_AMBIENT) ? fp_light_ambient[index]
                                               : fp_light_specular[index];
        memcpy(dst, params, 4 * sizeof(GLfloat));
        if(pname == GL_DIFFUSE) fp_light_diffuse_valid[index] = true;
        else if(pname == GL_AMBIENT) fp_light_ambient_valid[index] = true;
        else fp_light_specular_valid[index] = true;
    } else if(pname == GL_POSITION) {
        const GLfloat* m = fp_matrix_stack[FP_MATRIX_MODELVIEW]
                                              [fp_matrix_top[FP_MATRIX_MODELVIEW]];
        GLfloat x = params[0], y = params[1], z = params[2], w = params[3];
        GLfloat eye_x = m[0] * x + m[4] * y + m[8] * z + m[12] * w;
        GLfloat eye_y = m[1] * x + m[5] * y + m[9] * z + m[13] * w;
        GLfloat eye_z = m[2] * x + m[6] * y + m[10] * z + m[14] * w;
        GLfloat eye_w = m[3] * x + m[7] * y + m[11] * z + m[15] * w;
        if(w == 0.0f) {
            GLfloat length = sqrtf(eye_x * eye_x + eye_y * eye_y + eye_z * eye_z);
            if(length > 1.0e-8f) {
                fp_light_pos_eye[index][0] = eye_x / length;
                fp_light_pos_eye[index][1] = eye_y / length;
                fp_light_pos_eye[index][2] = eye_z / length;
                fp_light_pos_eye[index][3] = 0.0f;
                fp_light_position[index][0] = eye_x / length;
                fp_light_position[index][1] = eye_y / length;
                fp_light_position[index][2] = eye_z / length;
                fp_light_position_valid[index] = true;
            } else {
                fp_light_pos_eye[index][0] = 0.0f;
                fp_light_pos_eye[index][1] = 0.0f;
                fp_light_pos_eye[index][2] = 1.0f;
                fp_light_pos_eye[index][3] = 0.0f;
                fp_light_position_valid[index] = false;
            }
        } else if(fabsf(eye_w) > 1.0e-8f) {
            fp_light_pos_eye[index][0] = eye_x / eye_w;
            fp_light_pos_eye[index][1] = eye_y / eye_w;
            fp_light_pos_eye[index][2] = eye_z / eye_w;
            fp_light_pos_eye[index][3] = 1.0f;
            fp_light_position_valid[index] = false;
        } else {
            fp_light_pos_eye[index][0] = 0.0f;
            fp_light_pos_eye[index][1] = 0.0f;
            fp_light_pos_eye[index][2] = 0.0f;
            fp_light_pos_eye[index][3] = 1.0f;
            fp_light_position_valid[index] = false;
        }
    } else if(pname == GL_SPOT_DIRECTION) {
        const GLfloat* m = fp_matrix_stack[FP_MATRIX_MODELVIEW]
                                              [fp_matrix_top[FP_MATRIX_MODELVIEW]];
        GLfloat x = params[0], y = params[1], z = params[2];
        GLfloat dx = m[0] * x + m[4] * y + m[8] * z;
        GLfloat dy = m[1] * x + m[5] * y + m[9] * z;
        GLfloat dz = m[2] * x + m[6] * y + m[10] * z;
        GLfloat length = sqrtf(dx * dx + dy * dy + dz * dz);
        if(length > 1.0e-8f) {
            fp_light_spot[index][0] = dx / length;
            fp_light_spot[index][1] = dy / length;
            fp_light_spot[index][2] = dz / length;
        } else {
            fp_light_spot[index][0] = 0.0f;
            fp_light_spot[index][1] = 0.0f;
            fp_light_spot[index][2] = -1.0f;
        }
    } else if(pname == GL_SPOT_EXPONENT) {
        fp_light_spot[index][3] = params[0] < 0.0f ? 0.0f : params[0];
    } else if(pname == GL_SPOT_CUTOFF) {
        GLfloat cutoff = params[0];
        if(cutoff >= 180.0f) {
            fp_light_atten[index][3] = -1.0f;
        } else {
            if(cutoff < 0.0f) cutoff = 0.0f;
            fp_light_atten[index][3] =
                cosf(cutoff * 3.14159265358979f / 180.0f);
        }
    } else if(pname == GL_CONSTANT_ATTENUATION) {
        fp_light_atten[index][0] = params[0];
    } else if(pname == GL_LINEAR_ATTENUATION) {
        fp_light_atten[index][1] = params[0];
    } else if(pname == GL_QUADRATIC_ATTENUATION) {
        fp_light_atten[index][2] = params[0];
    } else {
        return;
    }
    fp_lighting_dirty();
}

void fp_light_modelfv(GLenum pname, const GLfloat* params) {
    if(!params) return;
    if(pname == GL_LIGHT_MODEL_AMBIENT) {
        memcpy(fp_light_model_ambient, params, 4 * sizeof(GLfloat));
        fp_light_model_ambient_valid = true;
    } else if(pname == GL_LIGHT_MODEL_LOCAL_VIEWER) {
        fp_light_model_local_viewer = (params[0] != 0.0f);
    } else if(pname == GL_LIGHT_MODEL_TWO_SIDE) {
        fp_light_model_two_side = (params[0] != 0.0f);
    } else {
        return;
    }
    fp_lighting_dirty();
}

void fp_materialfv(GLenum face, GLenum pname, const GLfloat* params) {
    (void)face;
    if(!params) return;
    switch(pname) {
        case GL_AMBIENT:
            memcpy(fp_mat_ambient, params, 4 * sizeof(GLfloat));
            break;
        case GL_DIFFUSE:
            memcpy(fp_mat_diffuse, params, 4 * sizeof(GLfloat));
            break;
        case GL_SPECULAR:
            memcpy(fp_mat_specular, params, 4 * sizeof(GLfloat));
            break;
        case GL_EMISSION:
            memcpy(fp_mat_emission, params, 4 * sizeof(GLfloat));
            break;
        case GL_AMBIENT_AND_DIFFUSE:
            memcpy(fp_mat_ambient, params, 4 * sizeof(GLfloat));
            memcpy(fp_mat_diffuse, params, 4 * sizeof(GLfloat));
            break;
        case GL_SHININESS:
            fp_mat_shininess = params[0] < 0.0f ? 0.0f : params[0];
            break;
        default:
            return;
    }
    fp_lighting_dirty();
}

static void fp_mat_identity(GLfloat* m) {
    memset(m, 0, FP_MATRIX_SIZE * sizeof(GLfloat));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void fp_mat_ortho(GLfloat* m, GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    fp_mat_identity(m);
    if(r == l || t == b || f == n) return;
    m[0]  = (GLfloat)(2.0 / (r - l));
    m[5]  = (GLfloat)(2.0 / (t - b));
    m[10] = (GLfloat)(-2.0 / (f - n));
    m[12] = (GLfloat)(-(r + l) / (r - l));
    m[13] = (GLfloat)(-(t + b) / (t - b));
    m[14] = (GLfloat)(-(f + n) / (f - n));
}

static void fp_mat_frustum(GLfloat* m, GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    fp_mat_identity(m);
    if(r == l || t == b || f == n) return;
    m[0]  = (GLfloat)(2.0 * n / (r - l));
    m[5]  = (GLfloat)(2.0 * n / (t - b));
    m[8]  = (GLfloat)((r + l) / (r - l));
    m[9]  = (GLfloat)((t + b) / (t - b));
    m[10] = (GLfloat)(-(f + n) / (f - n));
    m[11] = -1.0f;
    m[14] = (GLfloat)(-2.0 * f * n / (f - n));
}

static GLfloat* fp_current_matrix_ptr(void) {
    return fp_matrix_stack[fp_current_matrix][fp_matrix_top[fp_current_matrix]];
}

static void fp_apply_translate(GLfloat x, GLfloat y, GLfloat z) {
    GLfloat t[FP_MATRIX_SIZE];
    fp_mat_identity(t);
    t[12] = x; t[13] = y; t[14] = z;
    GLfloat m[FP_MATRIX_SIZE];
    memcpy(m, fp_current_matrix_ptr(), sizeof(m));
    fp_mat_mul(fp_current_matrix_ptr(), m, t);
}

static void fp_apply_scale(GLfloat x, GLfloat y, GLfloat z) {
    GLfloat t[FP_MATRIX_SIZE];
    fp_mat_identity(t);
    t[0] = x; t[5] = y; t[10] = z;
    GLfloat m[FP_MATRIX_SIZE];
    memcpy(m, fp_current_matrix_ptr(), sizeof(m));
    fp_mat_mul(fp_current_matrix_ptr(), m, t);
}

static void fp_apply_rotate(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    GLfloat rad = angle * (GLfloat)3.14159265358979 / 180.0f;
    GLfloat c = (GLfloat)cos(rad);
    GLfloat s = (GLfloat)sin(rad);
    GLfloat len = (GLfloat)sqrt(x * x + y * y + z * z);
    if(len == 0.0f) return;
    x /= len; y /= len; z /= len;
    GLfloat t[FP_MATRIX_SIZE];
    t[0]  = x * x * (1 - c) + c;     t[4]  = x * y * (1 - c) - z * s; t[8]  = x * z * (1 - c) + y * s; t[12] = 0;
    t[1]  = y * x * (1 - c) + z * s; t[5]  = y * y * (1 - c) + c;     t[9]  = y * z * (1 - c) - x * s; t[13] = 0;
    t[2]  = x * z * (1 - c) - y * s; t[6]  = y * z * (1 - c) + x * s; t[10] = z * z * (1 - c) + c;     t[14] = 0;
    t[3] = 0; t[7] = 0; t[11] = 0; t[15] = 1;
    GLfloat m[FP_MATRIX_SIZE];
    memcpy(m, fp_current_matrix_ptr(), sizeof(m));
    fp_mat_mul(fp_current_matrix_ptr(), m, t);
}

// 即时模式顶点追加
static void fp_immediate_push(GLfloat x, GLfloat y, GLfloat z) {
    if(!fp_immediate_active) return;
    // 批处理攒满后先提交再继续，避免顶点被静默丢弃；QUADS 提交时要展开成
    // 2 倍三角形，阈值按展开后仍不超 FP_MAX_VERTICES 计算。
    GLsizei batch_limit = (fp_immediate_mode == GL_QUADS)
                              ? (GLsizei)((GLsizei)(FP_MAX_VERTICES / 6) * 4)
                              : FP_MAX_VERTICES;
    if(fp_batch_active && fp_immediate_count >= batch_limit) {
        fp_flush_immediate_batch();
        fp_batch_begin();
        // 当前这段 glBegin/glEnd 跨了批次边界，新批次的第一个顶点偏移是 0
        if(fp_batch_prim_cap == 0) {
            GLsizei* nb = (GLsizei*)realloc(NULL, 64 * sizeof(GLsizei));
            if(nb) {
                fp_batch_prim_starts = nb;
                fp_batch_prim_cap = 64;
            }
        }
        if(fp_batch_prim_cap > 0) {
            fp_batch_prim_starts[0] = 0;
            fp_batch_prim_count = 1;
        }
    }
    if(fp_immediate_count >= fp_immediate_capacity) {
        GLsizei newcap = fp_immediate_capacity == 0 ? 1024 : fp_immediate_capacity * 2;
        if(newcap > FP_MAX_VERTICES) newcap = FP_MAX_VERTICES;
        if(newcap <= fp_immediate_capacity) return;   // 已到上限，丢弃
        GLfloat* nb = (GLfloat*)realloc(fp_immediate_vertices, (size_t)newcap * FP_VERTEX_BYTES);
        if(!nb) return;
        fp_immediate_vertices = nb;
        fp_immediate_capacity = newcap;
    }
    GLfloat* v = fp_immediate_vertices + (size_t)fp_immediate_count * FP_STRIDE;
    v[0] = x; v[1] = y; v[2] = z;
    v[3] = fp_current_color[0];
    v[4] = fp_current_color[1];
    v[5] = fp_current_color[2];
    v[6] = fp_current_color[3];
    v[7] = fp_current_texcoord[0];
    v[8] = fp_current_texcoord[1];
    v[9] = fp_current_normal[0];
    v[10] = fp_current_normal[1];
    v[11] = fp_current_normal[2];
    fp_immediate_count++;
}

// 编译默认 shader（懒加载）
static void fp_ensure_program(void) {
    if(fp_init_done) return;
    if(!current_context) return;

    // [SHD] 按 config 生成调试版 fragment shader（仅探针构建；0=正常渲染）
#if LTW_ENABLE_PROBES
    int shdbg = ltw_config_get_int("shaderDebug", 0);
    const char* dbg_line = "";
    if(shdbg == 1)
        // v3 坐标编码视图：uselm=0（主菜单/GUI 面板/文字）正常渲染可导航；
        // uselm=1 方块 → vUV1 坐标色；uselm=2 图标/实体 → uLightMapUV 坐标色
        // +蓝通道标记。图标"蓝底黄"= uniform 正确；"蓝底黑"= uniform 实际
        // (0,0) = 上传未生效实锤。
        dbg_line = "    if(uUseLightMap == 1) { fragColor = vec4(vUV1.x / 240.0, vUV1.y / 240.0, 0.0, 1.0); return; }\n"
                   "    if(uUseLightMap == 2) { fragColor = vec4(uColor.x / 16.0, uColor.y / 16.0, 1.0, 1.0); return; }\n";
    else if(shdbg == 2)
        dbg_line = "    fragColor = vec4(vColor.rgb, 1.0);\n    return;\n";
    else if(shdbg == 3)
        dbg_line = "    fragColor = vec4(c.rgb, 1.0);\n    return;\n";
    snprintf(fp_fragment_shader_buf, sizeof(fp_fragment_shader_buf),
             fp_fragment_shader_tpl, dbg_line);
    LTW_ERROR_PRINTF("[SHD] shaderDebug=%d", shdbg);
#else
    snprintf(fp_fragment_shader_buf, sizeof(fp_fragment_shader_buf),
             fp_fragment_shader_tpl, "");
#endif

    GLuint vs = es3_functions.glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = es3_functions.glCreateShader(GL_FRAGMENT_SHADER);
    if(!vs || !fs) { es3_functions.glDeleteShader(vs); es3_functions.glDeleteShader(fs); return; }

    es3_functions.glShaderSource(vs, 1, &fp_vertex_shader_src, NULL);
    es3_functions.glCompileShader(vs);
    GLint ok = 0;
    es3_functions.glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        GLchar log[512] = {0};
        es3_functions.glGetShaderInfoLog(vs, sizeof(log), NULL, log);
        LTW_ERROR_PRINTF("fp: vertex shader compile failed: %s", log);
        es3_functions.glDeleteShader(vs);
        es3_functions.glDeleteShader(fs);
        return;
    }

    es3_functions.glShaderSource(fs, 1, &fp_fragment_shader_src, NULL);
    es3_functions.glCompileShader(fs);
    es3_functions.glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        GLchar log[512] = {0};
        es3_functions.glGetShaderInfoLog(fs, sizeof(log), NULL, log);
        LTW_ERROR_PRINTF("fp: fragment shader compile failed: %s", log);
        es3_functions.glDeleteShader(vs);
        es3_functions.glDeleteShader(fs);
        return;
    }

    GLuint prog = es3_functions.glCreateProgram();
    es3_functions.glAttachShader(prog, vs);
    es3_functions.glAttachShader(prog, fs);
    es3_functions.glLinkProgram(prog);
    es3_functions.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if(!ok) {
        GLchar log[512] = {0};
        es3_functions.glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        LTW_ERROR_PRINTF("fp: program link failed: %s", log);
        es3_functions.glDeleteProgram(prog);
        es3_functions.glDeleteShader(vs);
        es3_functions.glDeleteShader(fs);
        return;
    }

    fp_program = prog;
    fp_mvp_loc = es3_functions.glGetUniformLocation(prog, "uMVP");
    fp_tex_loc = es3_functions.glGetUniformLocation(prog, "uTex");
    fp_usetex_loc = es3_functions.glGetUniformLocation(prog, "uUseTex");
    fp_usecolor_loc = es3_functions.glGetUniformLocation(prog, "uUseColor");
    fp_alphafunc_loc = es3_functions.glGetUniformLocation(prog, "uAlphaFunc");
    fp_alpharef_loc = es3_functions.glGetUniformLocation(prog, "uAlphaRef");
    fp_single_loc = es3_functions.glGetUniformLocation(prog, "uSingle");
    fp_color_loc = es3_functions.glGetUniformLocation(prog, "uColor");
    fp_lighttint_loc = es3_functions.glGetUniformLocation(prog, "uLightTint");
    fp_lightcolor_loc = es3_functions.glGetUniformLocation(prog, "uLightColor");
    fp_lightmap_loc = es3_functions.glGetUniformLocation(prog, "uLightMap");
    fp_uselightmap_loc = es3_functions.glGetUniformLocation(prog, "uUseLightMap");
    fp_lightmapuv_loc = es3_functions.glGetUniformLocation(prog, "uLightMapUV4");
    fp_normalmatrix_loc = es3_functions.glGetUniformLocation(prog, "uNormalMatrix");
    fp_guilighting_loc = es3_functions.glGetUniformLocation(prog, "uGuiLighting");
    fp_guilight0_loc = es3_functions.glGetUniformLocation(prog, "uGuiLight0");
    fp_guilight1_loc = es3_functions.glGetUniformLocation(prog, "uGuiLight1");
    fp_nofarclip_loc = es3_functions.glGetUniformLocation(prog, "uNoFarClip");
    fp_lighting_loc = es3_functions.glGetUniformLocation(prog, "uLighting");
    fp_curcolor_loc = es3_functions.glGetUniformLocation(prog, "uCurColor");
    fp_modelview_loc = es3_functions.glGetUniformLocation(prog, "uModelView");
    fp_colormaterial_loc = es3_functions.glGetUniformLocation(prog, "uColorMaterial");
    fp_colormaterialmode_loc = es3_functions.glGetUniformLocation(prog, "uColorMaterialMode");
    fp_localviewer_loc = es3_functions.glGetUniformLocation(prog, "uLocalViewer");
    fp_matambient_loc = es3_functions.glGetUniformLocation(prog, "uMatAmbient");
    fp_matdiffuse_loc = es3_functions.glGetUniformLocation(prog, "uMatDiffuse");
    fp_matspecular_loc = es3_functions.glGetUniformLocation(prog, "uMatSpecular");
    fp_matemsision_loc = es3_functions.glGetUniformLocation(prog, "uMatEmission");
    fp_matshininess_loc = es3_functions.glGetUniformLocation(prog, "uMatShininess");
    fp_lightmodelambient_loc = es3_functions.glGetUniformLocation(prog, "uLightModelAmbient");
    fp_lightmask_loc = es3_functions.glGetUniformLocation(prog, "uLightMask");
    fp_lightpos_loc = es3_functions.glGetUniformLocation(prog, "uLightPos[0]");
    fp_lightambient_loc = es3_functions.glGetUniformLocation(prog, "uLightAmbient[0]");
    fp_lightdiffuse_loc = es3_functions.glGetUniformLocation(prog, "uLightDiffuse[0]");
    fp_lightspecular_loc = es3_functions.glGetUniformLocation(prog, "uLightSpecular[0]");
    fp_lightatten_loc = es3_functions.glGetUniformLocation(prog, "uLightAtten[0]");
    fp_lightspot_loc = es3_functions.glGetUniformLocation(prog, "uLightSpot[0]");
#if LTW_ENABLE_PROBES
    // [LOC] 一次性打印全部 uniform location——诊断驱动 uniform 布局/重定位
    LTW_ERROR_PRINTF("[LOC] mvp=%d tex=%d usetex=%d usecolor=%d color=%d "
                     "alphafunc=%d alpharef=%d single=%d lighttint=%d lightcolor=%d "
                     "lightmap=%d uselightmap=%d lightmapuv=%d",
                     fp_mvp_loc, fp_tex_loc, fp_usetex_loc, fp_usecolor_loc,
                     fp_color_loc, fp_alphafunc_loc, fp_alpharef_loc, fp_single_loc,
                     fp_lighttint_loc, fp_lightcolor_loc, fp_lightmap_loc,
                     fp_uselightmap_loc, fp_lightmapuv_loc);
#endif

    es3_functions.glGenBuffers(1, &fp_vbo);
    es3_functions.glGenBuffers(1, &fp_vbo_pos);
    es3_functions.glGenBuffers(1, &fp_vbo_color);
    es3_functions.glGenBuffers(1, &fp_vbo_uv);
    es3_functions.glGenBuffers(1, &fp_vbo_normal);
    es3_functions.glGenVertexArrays(1, &fp_vao);
    es3_functions.glGenBuffers(1, &fp_index_ebo);
    es3_functions.glGenBuffers(1, &fp_batch_ebo);

    es3_functions.glDeleteShader(vs);
    es3_functions.glDeleteShader(fs);
    fp_init_done = true;
}

// 绑定 VAO 并同步 CPU 跟踪（替代绘制前的 glGetIntegerv(GL_VERTEX_ARRAY_BINDING)）
static void fp_gl_bind_vao(GLuint vao) {
    if(fp_bound_vao == vao) return;
    es3_functions.glBindVertexArray(vao);
    fp_bound_vao = vao;
}

// 切换实际绑定的 program（CPU 跟踪，相同则跳过 glUseProgram）
static void fp_raw_use_program(GLuint program) {
    if(fp_actual_program == program) return;
    es3_functions.glUseProgram(program);
    fp_actual_program = program;
}

// 应用侧 glUseProgram 包装器调用：同步实际绑定记录
void fp_notify_use_program(GLuint program) {
    fp_actual_program = program;
}

// 应用侧 glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ...) 通知
void fp_notify_eab_bind(void) {
    fp_app_eab_bound = true;
}

bool fp_app_eab_used(void) {
    return fp_app_eab_bound;
}

// 应用侧 generic attribute 调用（或内部绕过缓存的修改）后使缓存失效
void fp_invalidate_attr_cache(void) {
    fp_attr_mask_valid = false;
}

static void fp_attr_enable(GLuint index) {
    unsigned bit = 1u << index;
    if(fp_vao_active && fp_attr_mask_valid && (fp_attr_mask & bit)) return;
    es3_functions.glEnableVertexAttribArray(index);
    if(fp_vao_active) fp_attr_mask |= bit;
}

static void fp_attr_disable(GLuint index) {
    unsigned bit = 1u << index;
    if(fp_vao_active && fp_attr_mask_valid && !(fp_attr_mask & bit)) return;
    es3_functions.glDisableVertexAttribArray(index);
    if(fp_vao_active) fp_attr_mask &= ~bit;
}

// 提交即时模式顶点
static void fp_flush_immediate(void) {
    if(!fp_immediate_active || fp_immediate_count == 0) return;
    fp_ensure_program();
    if(!fp_program) { fp_immediate_count = 0; return; }

    // 即时模式绘制会临时关闭这些一次性绘制标志；绘制后必须恢复，
    // 否则 DL 回放中的即时模式 op 会清掉同表后续 op 的常量 lightmap/GUI 光照。
    bool saved_client_uv1_active = fp_client_uv1_active;
    bool saved_lightmap_const_active = fp_lightmap_const_active;
    bool saved_gui_item_shading_active = fp_gui_item_shading_active;
    bool saved_draw_nofarclip = fp_draw_nofarclip;

    // unit0 绑定由 glBindTexture 包装器 CPU 维护；只有缓存失效（上下文重建、
    // 防御性入口）才向驱动查询，避免每个字形 2 次同步 glGetIntegerv。
    if(!fp_bound_texture_valid) fp_refresh_bound_texture();

    GLenum mode = fp_immediate_mode;
    GLsizei count = fp_immediate_count;

    // 先保存应用绑定状态，并把 fp_vbo 绑定为当前 ARRAY_BUFFER，
    // glBufferData 操作的是"当前绑定的 buffer"，必须先绑定。
    GLint old_vao = (GLint)fp_bound_vao;
    GLint old_array_buffer = current_context ? (GLint)current_context->bound_buffers[0] : 0;
    GLint old_program = current_context ? (GLint)current_context->program : 0;
    glBindBuffer(GL_ARRAY_BUFFER, fp_vbo);

    // QUADS -> TRIANGLES：复制顶点展开
    if(mode == GL_QUADS && count >= 4 && (count & 3) == 0) {
        GLsizei quads = count >> 2;
        GLsizei tri_count = quads * 6;
        if(tri_count > FP_MAX_VERTICES) {
            glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_array_buffer);
            fp_immediate_count = 0;
            return;
        }
        if((size_t)tri_count > (size_t)fp_quad_scratch_cap) {
            GLfloat* nb = (GLfloat*)realloc(fp_quad_scratch, (size_t)tri_count * FP_VERTEX_BYTES);
            if(!nb) {
                glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_array_buffer);
                fp_immediate_count = 0;
                return;
            }
            fp_quad_scratch = nb;
            fp_quad_scratch_cap = tri_count;
        }
        GLfloat* expanded = fp_quad_scratch;
        if(!expanded) {
            glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_array_buffer);
            fp_immediate_count = 0;
            return;
        }
        for(GLsizei q = 0; q < quads; q++) {
            GLfloat* a = fp_immediate_vertices + (size_t)(q * 4 + 0) * FP_STRIDE;
            GLfloat* b = fp_immediate_vertices + (size_t)(q * 4 + 1) * FP_STRIDE;
            GLfloat* c = fp_immediate_vertices + (size_t)(q * 4 + 2) * FP_STRIDE;
            GLfloat* d = fp_immediate_vertices + (size_t)(q * 4 + 3) * FP_STRIDE;
            GLfloat* t = expanded + (size_t)(q * 6) * FP_STRIDE;
            memcpy(t + 0 * FP_STRIDE, a, FP_VERTEX_BYTES);
            memcpy(t + 1 * FP_STRIDE, b, FP_VERTEX_BYTES);
            memcpy(t + 2 * FP_STRIDE, c, FP_VERTEX_BYTES);
            memcpy(t + 3 * FP_STRIDE, a, FP_VERTEX_BYTES);
            memcpy(t + 4 * FP_STRIDE, c, FP_VERTEX_BYTES);
            memcpy(t + 5 * FP_STRIDE, d, FP_VERTEX_BYTES);
        }
        es3_functions.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)tri_count * FP_VERTEX_BYTES, expanded, GL_STREAM_DRAW);
        count = tri_count;
        mode = GL_TRIANGLES;
    } else {
        es3_functions.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)fp_immediate_count * FP_VERTEX_BYTES,
                                   fp_immediate_vertices, GL_STREAM_DRAW);
    }

    // 绑定默认 program + 属性（使用私有 VAO，避免污染应用绑定的 VAO）
    fp_gl_bind_vao(fp_vao);
    fp_raw_use_program(fp_program);
    if(current_context) current_context->program = fp_program;
    // 即时模式（GUI 文字/矩形）不带 unit1 坐标：禁用残留的 UV1 属性并
    // 关闭 lightmap 采样（含实体常量分支），防止文字被 lightmap 调制。
    // uGuiLighting 同样必须清零：DL 缓存绘制可能刚留下 GUI 物品光照，
    // 否则紧随其后的文字/矩形会被逐面光照压暗。
    fp_client_uv1_active = false;
    fp_lightmap_const_active = false;
    fp_gui_item_shading_active = false;
    fp_draw_nofarclip = false;
    fp_set_default_uniforms();
    {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_POS);
        es3_functions.glEnableVertexAttribArray(FP_ATTR_COLOR);
        es3_functions.glEnableVertexAttribArray(FP_ATTR_UV);
        es3_functions.glDisableVertexAttribArray(FP_ATTR_UV1);
        es3_functions.glEnableVertexAttribArray(FP_ATTR_NORMAL);
        es3_functions.glVertexAttribPointer(FP_ATTR_POS, 3, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES, NULL);
        es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, 4, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                            (const void*)(3 * sizeof(GLfloat)));
        es3_functions.glVertexAttribPointer(FP_ATTR_UV, 2, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                            (const void*)(7 * sizeof(GLfloat)));
        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                            (const void*)(9 * sizeof(GLfloat)));
        // 直接改写了 fp_vao 的 attribute 启用状态，缓存失效
        fp_invalidate_attr_cache();
    }

    if(fp_submit_indexed && fp_submit_indices && fp_submit_index_count > 0) {
        // 批处理 strip：把多段 TRIANGLE_STRIP/LINE_STRIP 用固定重启索引
        // （0xFFFFFFFF）连成一次 glDrawElements，段与段之间不会生成多余三角形。
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, fp_batch_ebo);
        es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                                   (GLsizeiptr)fp_submit_index_count * sizeof(uint32_t),
                                   fp_submit_indices, GL_STREAM_DRAW);
        bool restart_was_enabled = fp_restart_enabled;
        if(!restart_was_enabled) {
            es3_functions.glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
            fp_restart_enabled = true;
        }
        es3_functions.glDrawElements(fp_immediate_mode, fp_submit_index_count,
                                     GL_UNSIGNED_INT, NULL);
        if(!restart_was_enabled) {
            es3_functions.glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
            fp_restart_enabled = false;
        }
        // 清掉 fp_vao 上的 EBO，避免影响后续非索引路径
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    } else {
        es3_functions.glDrawArrays(mode, 0, count);
    }

    // 恢复状态
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_array_buffer);
    fp_gl_bind_vao((GLuint)old_vao);
    // MathCode: 即时模式路径绑定/解绑了 VAO，必须同步内部跟踪值，
    // 否则显示列表合并路径会误以为自己的 VAO 仍处于绑定状态而跳过绑定，
    // 用应用侧 VAO（可能没有 EBO）执行 glDrawElements → GL_INVALID_OPERATION。
    dl_current_vao = (GLuint)old_vao;
    if(old_program == 0) {
        // 默认 program 粘性保持：实际仍绑定 fp_program，只恢复逻辑 program=0
        if(current_context) current_context->program = 0;
    } else if(old_program != (GLint)fp_program) {
        fp_raw_use_program((GLuint)old_program);
        if(current_context) current_context->program = (GLuint)old_program;
    }

    // 恢复即时模式绘制前的一次性绘制状态（DL 回放中尤其重要）
    fp_client_uv1_active = saved_client_uv1_active;
    fp_lightmap_const_active = saved_lightmap_const_active;
    fp_gui_item_shading_active = saved_gui_item_shading_active;
    fp_draw_nofarclip = saved_draw_nofarclip;

    // 即时模式路径定制过 uniforms（uUseColor 等），批量回放中的
    // 后续缓存绘制需重设 uniforms，避免沿用即时模式的设置
    if(dl_replay_active) dl_replay_dirty = true;

    fp_immediate_count = 0;
}

// ---- 即时模式批量合并 ----
// 开始一个批次：快照当前绘制状态。同一批内的每个字形共享这份状态，
// 提交时用它还原，而不是用提交那一刻的矩阵/纹理/alpha 状态。
static void fp_batch_begin(void) {
    fp_batch_active = true;
    fp_batch_prim_count = 0;
    fp_batch_mode = fp_immediate_mode;
    fp_batch_texture = fp_bound_texture;
    fp_batch_texture_enabled = fp_texture_enabled[0];
    fp_batch_single = fp_bound_single_channel;
    fp_batch_light_tint = fp_light_tint;
    memcpy(fp_batch_light_color, fp_texenv_state[1].color,
           sizeof(fp_batch_light_color));
    fp_batch_alpha_test = fp_alpha_test;
    fp_batch_alpha_func = fp_alpha_test_func;
    fp_batch_alpha_ref = fp_alpha_ref;
    fp_batch_blend_enabled = fp_blend_enabled;
    fp_batch_blend_sfactor_rgb = fp_blend_sfactor_rgb;
    fp_batch_blend_dfactor_rgb = fp_blend_dfactor_rgb;
    fp_batch_blend_sfactor_alpha = fp_blend_sfactor_alpha;
    fp_batch_blend_dfactor_alpha = fp_blend_dfactor_alpha;
    const GLfloat* batch_proj =
        fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]];
    const GLfloat* batch_model =
        fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]];
    memcpy(fp_batch_proj, batch_proj, sizeof(fp_batch_proj));
    memcpy(fp_batch_model, batch_model, sizeof(fp_batch_model));
    fp_mat_mul(fp_batch_mvp, batch_proj, batch_model);
}

// 当前状态与批次快照是否一致（不一致则下一个 glBegin 必须拆分批次）
static bool fp_batch_state_matches(GLenum mode) {
    return fp_batch_mode == mode &&
           fp_batch_texture == fp_bound_texture &&
           fp_batch_texture_enabled == fp_texture_enabled[0] &&
           fp_batch_single == fp_bound_single_channel &&
           fp_batch_light_tint == fp_light_tint &&
           fp_batch_alpha_test == fp_alpha_test &&
           fp_batch_alpha_func == fp_alpha_test_func &&
           fp_batch_alpha_ref == fp_alpha_ref &&
           fp_batch_blend_enabled == fp_blend_enabled &&
           fp_batch_blend_sfactor_rgb == fp_blend_sfactor_rgb &&
           fp_batch_blend_dfactor_rgb == fp_blend_dfactor_rgb &&
           fp_batch_blend_sfactor_alpha == fp_blend_sfactor_alpha &&
           fp_batch_blend_dfactor_alpha == fp_blend_dfactor_alpha &&
           fp_batch_light_color[0] == fp_texenv_state[1].color[0] &&
           fp_batch_light_color[1] == fp_texenv_state[1].color[1] &&
           fp_batch_light_color[2] == fp_texenv_state[1].color[2] &&
           fp_batch_light_color[3] == fp_texenv_state[1].color[3];
}

// 一次性提交当前批次。应用侧任何可能改变绘制顺序/目标/状态的入口
// （glDrawArrays、glClear、glReadPixels、eglSwapBuffers 等）都必须先调用。
void fp_flush_immediate_batch(void) {
    // 先提交排队的 F3 背景矩形（在文字批次之下），再提交文字批次。
    fp_flush_rect_batch();
    if(!fp_batch_active) return;
    if(fp_immediate_count == 0) {
        // 空批次：直接作废，避免旧状态快照被后续不同状态的图元沿用
        fp_batch_active = false;
        fp_batch_prim_count = 0;
        return;
    }
    fp_ensure_program();
    if(!fp_program) {
        fp_immediate_count = 0;
        fp_batch_active = false;
        return;
    }

    // 保存应用当前状态，用批次快照绘制后恢复
    GLuint saved_tex = fp_bound_texture;
    bool saved_single = fp_bound_single_channel;
    bool saved_tex_enabled = fp_texture_enabled[0];
    bool saved_light_tint = fp_light_tint;
    GLfloat saved_light_color[4];
    memcpy(saved_light_color, fp_texenv_state[1].color,
           sizeof(saved_light_color));
    bool saved_alpha_test = fp_alpha_test;
    GLenum saved_alpha_func = fp_alpha_test_func;
    GLfloat saved_alpha_ref = fp_alpha_ref;
    bool saved_blend_enabled = fp_blend_enabled;
    GLenum saved_blend_sfactor_rgb = fp_blend_sfactor_rgb;
    GLenum saved_blend_dfactor_rgb = fp_blend_dfactor_rgb;
    GLenum saved_blend_sfactor_alpha = fp_blend_sfactor_alpha;
    GLenum saved_blend_dfactor_alpha = fp_blend_dfactor_alpha;
    GLfloat saved_proj[FP_MATRIX_SIZE];
    GLfloat saved_model[FP_MATRIX_SIZE];
    memcpy(saved_proj,
           fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
           sizeof(saved_proj));
    memcpy(saved_model,
           fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           sizeof(saved_model));

    // 应用批次快照：绑定录制时的纹理，并把矩阵栈临时变成“MVP=快照”
    es3_functions.glBindTexture(GL_TEXTURE_2D, fp_batch_texture);
    fp_bound_texture = fp_batch_texture;
    fp_bound_single_channel = fp_batch_single;
    fp_bound_texture_valid = true;
    fp_texture_enabled[0] = fp_batch_texture_enabled;
    fp_light_tint = fp_batch_light_tint;
    memcpy(fp_texenv_state[1].color, fp_batch_light_color,
           sizeof(fp_batch_light_color));
    fp_alpha_test = fp_batch_alpha_test;
    fp_alpha_test_func = fp_batch_alpha_func;
    fp_alpha_ref = fp_batch_alpha_ref;
    // 混合状态也按批次快照还原（GL 实际状态 + CPU 跟踪同步）：
    // F3 段内录制文字时 GL_BLEND 是关闭的，但提交时刻（popMatrix）可能
    // 已被行间 drawRect 的 enableBlend 打开，若不还原，文字会带着混合画。
    if(fp_batch_blend_enabled) es3_functions.glEnable(GL_BLEND);
    else es3_functions.glDisable(GL_BLEND);
    es3_functions.glBlendFuncSeparate(fp_batch_blend_sfactor_rgb,
                                      fp_batch_blend_dfactor_rgb,
                                      fp_batch_blend_sfactor_alpha,
                                      fp_batch_blend_dfactor_alpha);
    fp_blend_enabled = fp_batch_blend_enabled;
    fp_blend_sfactor_rgb = fp_batch_blend_sfactor_rgb;
    fp_blend_dfactor_rgb = fp_batch_blend_dfactor_rgb;
    fp_blend_sfactor_alpha = fp_batch_blend_sfactor_alpha;
    fp_blend_dfactor_alpha = fp_batch_blend_dfactor_alpha;
    memcpy(fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
           fp_batch_proj, sizeof(fp_batch_proj));
    memcpy(fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           fp_batch_model, sizeof(fp_batch_model));

    // strip 图元：给每段 glBegin/glEnd 生成 段内索引 + 0xFFFFFFFF 重启索引，
    // 一次 glDrawElements 画完整批，段与段之间不会连出多余三角形。
    bool use_restart = (fp_batch_mode == GL_TRIANGLE_STRIP ||
                        fp_batch_mode == GL_LINE_STRIP) &&
                       fp_batch_prim_starts && fp_batch_prim_count > 1 &&
                       fp_batch_ebo != 0;
    if(use_restart) {
        GLsizei total = fp_immediate_count;
        GLsizei need = total + fp_batch_prim_count;
        if(need > fp_batch_indices_cap) {
            GLsizei newcap = need > 4096 ? need : 4096;
            uint32_t* nb = (uint32_t*)realloc(fp_batch_indices,
                                              (size_t)newcap * sizeof(uint32_t));
            if(nb) {
                fp_batch_indices = nb;
                fp_batch_indices_cap = newcap;
            }
        }
        if(fp_batch_indices && fp_batch_indices_cap >= need) {
            size_t o = 0;
            for(GLsizei p = 0; p < fp_batch_prim_count; p++) {
                GLsizei start = fp_batch_prim_starts[p];
                GLsizei end = (p + 1 < fp_batch_prim_count)
                                  ? fp_batch_prim_starts[p + 1]
                                  : total;
                if(start < 0) start = 0;
                if(start > total) start = total;
                if(end > total) end = total;
                if(start > end) start = end;
                for(GLsizei i = start; i < end && o < (size_t)need; i++) {
                    fp_batch_indices[o++] = (uint32_t)i;
                }
                if(o < (size_t)need) fp_batch_indices[o++] = 0xFFFFFFFFu;
            }
            fp_submit_indexed = true;
            fp_submit_indices = fp_batch_indices;
            fp_submit_index_count = (GLsizei)o;
        }
    }

    // 提交。fp_immediate_active 置 true 让默认 shader 使用顶点色
    // （uUseColor=1），字形颜色按录制时的 glColor4f 逐顶点保留。
    GLenum saved_mode = fp_immediate_mode;
    bool saved_active = fp_immediate_active;
    fp_immediate_mode = fp_batch_mode;
    fp_immediate_active = true;
    fp_flush_immediate();
    fp_immediate_mode = saved_mode;
    fp_immediate_active = saved_active;
    fp_submit_indexed = false;
    fp_submit_indices = NULL;
    fp_submit_index_count = 0;

    // 恢复应用状态。GL 实际纹理绑定也要恢复：MC 的 GlStateManager 缓存绑定，
    // 如果这里把字形纹理留在 unit0，下一帧它会以为没换纹理而直接绘制，
    // 导致世界/HUD 采样到字体贴图。
    es3_functions.glBindTexture(GL_TEXTURE_2D, saved_tex);
    fp_bound_texture = saved_tex;
    fp_bound_single_channel = saved_single;
    fp_bound_texture_valid = true;
    fp_texture_enabled[0] = saved_tex_enabled;
    fp_light_tint = saved_light_tint;
    memcpy(fp_texenv_state[1].color, saved_light_color,
           sizeof(saved_light_color));
    fp_alpha_test = saved_alpha_test;
    fp_alpha_test_func = saved_alpha_func;
    fp_alpha_ref = saved_alpha_ref;
    // 恢复应用侧混合状态（GL + CPU）
    if(saved_blend_enabled) es3_functions.glEnable(GL_BLEND);
    else es3_functions.glDisable(GL_BLEND);
    es3_functions.glBlendFuncSeparate(saved_blend_sfactor_rgb,
                                      saved_blend_dfactor_rgb,
                                      saved_blend_sfactor_alpha,
                                      saved_blend_dfactor_alpha);
    fp_blend_enabled = saved_blend_enabled;
    fp_blend_sfactor_rgb = saved_blend_sfactor_rgb;
    fp_blend_dfactor_rgb = saved_blend_dfactor_rgb;
    fp_blend_sfactor_alpha = saved_blend_sfactor_alpha;
    fp_blend_dfactor_alpha = saved_blend_dfactor_alpha;
    memcpy(fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
           saved_proj, sizeof(saved_proj));
    memcpy(fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           saved_model, sizeof(saved_model));

    fp_batch_active = false;
    fp_batch_prim_count = 0;
}

bool fp_immediate_batch_pending(void) {
    return fp_batch_active && fp_immediate_count > 0;
}

// glBindVertexArray 包装器通知应用侧 VAO 绑定（CPU 跟踪，省驱动查询）
void fp_set_bound_vao(GLuint vao) {
    fp_bound_vao = vao;
}

// glEnable/glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX) 包装器通知，
// 批处理 strip 提交时用 CPU 标志代替 glIsEnabled 查询
void fp_set_restart_enabled(bool enabled) {
    fp_restart_enabled = enabled;
}

// ---- 矩阵 API ----
void fp_init(void) {
    // 上下文重建时（FCL 偶尔会重建 EGL context），GL 对象是 context 私有的，
    // 必须重置句柄并让 fp_ensure_program 在新 context 里重建。
    // MathCode: 开关优先级 = LTW_DL_MERGE 环境变量 > 共享配置 dlMerge > 默认开。
    if(getenv("LTW_DL_MERGE")) {
        dl_merge_enabled = env_istrue("LTW_DL_MERGE");
    } else {
        ltw_config_init();
        // MathCode: 2026-08-08 修复合并绘制 1282（Post render）与生物贴图错乱：
        // 合并路径每次绘制前强制绑定自己的 VAO+EBO，并修复内部 VAO 跟踪被
        // 即时模式/默认 program 路径解绑后不同步的问题；默认保持开启。
        dl_merge_enabled = ltw_config_get_bool("dlMerge", true);
    }
    if(getenv("LTW_ARROW_FULLBRIGHT")) {
        fp_arrow_full_bright = env_istrue("LTW_ARROW_FULLBRIGHT");
    } else {
        ltw_config_init();
        fp_arrow_full_bright = ltw_config_get_bool("arrowFullBright", false);
    }
    fp_init_done = false;
    fp_program = 0;
    fp_mvp_loc = fp_tex_loc = fp_usetex_loc = fp_usecolor_loc = -1;
    fp_lighttint_loc = fp_lightcolor_loc = -1;
    fp_lightmap_loc = fp_uselightmap_loc = fp_lightmapuv_loc = -1;
    fp_color_loc = fp_alphafunc_loc = fp_alpharef_loc = fp_single_loc = -1;
    fp_normalmatrix_loc = fp_guilighting_loc = fp_guilight0_loc = fp_guilight1_loc = -1;
    fp_nofarclip_loc = fp_lighting_loc = fp_curcolor_loc = fp_modelview_loc = -1;
    fp_colormaterial_loc = fp_colormaterialmode_loc = fp_localviewer_loc = -1;
    fp_matambient_loc = fp_matdiffuse_loc = fp_matspecular_loc = -1;
    fp_matemsision_loc = fp_matshininess_loc = fp_lightmodelambient_loc = -1;
    fp_lightmask_loc = fp_lightpos_loc = fp_lightambient_loc = -1;
    fp_lightdiffuse_loc = fp_lightspecular_loc = -1;
    fp_lightatten_loc = fp_lightspot_loc = -1;
    fp_vbo = fp_vbo_pos = fp_vbo_color = fp_vbo_uv = fp_vbo_normal = fp_vao = 0;
    fp_actual_program = 0;
    fp_app_eab_bound = false;
    fp_attr_mask = 0;
    fp_attr_mask_valid = false;
    fp_vao_active = false;
    fp_index_ebo = 0;
    fp_index_ebo_cap = 0;
    fp_batch_ebo = 0;
    fp_saved_vao = 0;
    fp_bound_vao = 0;
    fp_restart_enabled = false;
    fp_attrib_reset();
    fp_uniforms_initialized = false;
    fp_last_tex = -1;
    fp_last_lightmapuv_set = -1;
    fp_last_lighting = -1;
    fp_last_modelview_valid = false;
    fp_last_curcolor_valid = false;
    fp_lighting_uploaded_revision = 0;
    for(int m = 0; m < FP_MATRIX_COUNT; m++) {
        fp_matrix_top[m] = 0;
        fp_mat_identity(fp_matrix_stack[m][0]);
    }
    fp_current_matrix = FP_MATRIX_MODELVIEW;
    fp_immediate_active = false;
    fp_immediate_count = 0;
    fp_immediate_capacity = 0;
    free(fp_immediate_vertices); // 上一 context 遗留的缓冲一并释放，避免泄漏
    fp_immediate_vertices = NULL;
    free(fp_rect_vertices);
    fp_rect_vertices = NULL;
    fp_rect_vertex_count = 0;
    fp_rect_vertex_cap = 0;
    free(fp_batch_prim_starts);
    fp_batch_prim_starts = NULL;
    fp_batch_prim_count = 0;
    fp_batch_prim_cap = 0;
    free(fp_batch_indices);
    fp_batch_indices = NULL;
    fp_batch_indices_cap = 0;
    fp_submit_indexed = false;
    fp_submit_indices = NULL;
    fp_submit_index_count = 0;
    free(fp_quad_scratch);
    fp_quad_scratch = NULL;
    fp_quad_scratch_cap = 0;
    fp_current_color[0] = fp_current_color[1] = fp_current_color[2] = fp_current_color[3] = 1.0f;
    fp_current_texcoord[0] = fp_current_texcoord[1] = 0.0f;
    fp_current_texcoord[2] = 0.0f; fp_current_texcoord[3] = 1.0f;
    fp_client_vertex_enabled = fp_client_texcoord_enabled = fp_client_color_enabled = fp_client_normal_enabled = false;
    fp_client_vertex_size = 0;
    fp_client_vertex_type = GL_FLOAT;
    fp_client_vertex_stride = 0;
    fp_client_vertex_ptr = NULL;
    fp_client_vertex_abo = 0;
    fp_client_texcoord_size = 0;
    fp_client_texcoord_type = GL_FLOAT;
    fp_client_texcoord_stride = 0;
    fp_client_texcoord_ptr = NULL;
    fp_client_texcoord_abo = 0;
    fp_client_color_size = 0;
    fp_client_color_type = GL_FLOAT;
    fp_client_color_stride = 0;
    fp_client_color_ptr = NULL;
    fp_client_color_abo = 0;
    fp_client_color_active = false;
    fp_client_normal_type = GL_FLOAT;
    fp_client_normal_stride = 0;
    fp_client_normal_ptr = NULL;
    fp_client_normal_abo = 0;
    fp_client_normal_touched = false;
    fp_client_texcoord1_enabled = false;
    fp_client_texcoord1_size = 0;
    fp_client_texcoord1_type = GL_FLOAT;
    fp_client_texcoord1_stride = 0;
    fp_client_texcoord1_ptr = NULL;
    fp_client_texcoord1_abo = 0;
    fp_client_texcoord1_touched = false;
    fp_client_uv1_active = false;
    fp_lightmap_const_active = false;
    fp_const_from_draw = false;
    fp_draw_nofarclip = false;
#if LTW_ENABLE_PROBES
    fp_tex_probe_pending = false;
#endif
    fp_last_lightmap_uv_valid = false;
    fp_last_lightmap_uv_snap[0] = fp_last_lightmap_uv_snap[1] = 0.0f;
    // 实体常量 lightmap 的 VBO 上传缓存随旧 context 的缓冲一起失效
    fp_vbo_upload_cache.abo = 0;
    fp_vbo_upload_cache.offset = 0;
    fp_vbo_upload_cache.data = NULL;
    fp_vbo_upload_cache.size = 0;
    // lightmap 跨 context/跨帧镜像全部回到初始状态
    fp_multi_lm_valid = false;
    fp_multi_lm_uv[0] = fp_multi_lm_uv[1] = 0.0f;
    fp_cur_lm_valid = false;
    fp_cur_lm_uv[0] = fp_cur_lm_uv[1] = 0.0f;
    fp_gui_lm_valid = true;
    fp_gui_lm_uv[0] = fp_gui_lm_uv[1] = 240.0f;
    // 固定管线雾状态
    fp_fog_color[0] = fp_fog_color[1] = fp_fog_color[2] = fp_fog_color[3] = 0.0f;
    fp_fog_density = 1.0f;
    fp_fog_start = 0.0f;
    fp_fog_end = 1.0f;
    fp_fog_mode = 0x2601; // GL_LINEAR
    fp_fog_scale = 1.0f;
    // MathCode: 探针开关优先级 = LTW_LIGHTMAP_TRACE 环境变量 > 共享配置 lightmapTrace > 默认关。
#if LTW_ENABLE_PROBES
    if(getenv("LTW_LIGHTMAP_TRACE")) {
        ltw_lightmap_trace = env_istrue("LTW_LIGHTMAP_TRACE");
    } else {
        ltw_config_init();
        ltw_lightmap_trace = ltw_config_get_bool("lightmapTrace", false);
    }
    if(getenv("LTW_TEX_TRACE")) {
        ltw_tex_trace = env_istrue("LTW_TEX_TRACE");
    } else {
        ltw_config_init();
        ltw_tex_trace = ltw_config_get_bool("texTrace", false);
    }
    ltw_tex_trace_frame = 0;
    ltw_lm_trace_state = -1;
#endif
    fp_client_active_texture = GL_TEXTURE0;
    fp_active_texture = GL_TEXTURE0;
    fp_texture_enabled[0] = fp_texture_enabled[1] = fp_texture_enabled[2] = false;
    fp_bound_texture = 0;
    fp_bound_texture1 = 0;
    fp_bound_texture1_color_tex = false;
    fp_bound_texture_valid = false;
    fp_batch_active = false;
    for(int i = 0; i < FP_TEXENV_UNITS; i++) {
        fp_texenv_state[i].env_mode = GL_MODULATE;
        fp_texenv_state[i].combine_rgb = GL_MODULATE;
        fp_texenv_state[i].src0_rgb = GL_TEXTURE;
        fp_texenv_state[i].src2_rgb = GL_CONSTANT;
        fp_texenv_state[i].operand2_rgb = GL_SRC_ALPHA;
        fp_texenv_state[i].color[0] = fp_texenv_state[i].color[1] = 1.0f;
        fp_texenv_state[i].color[2] = fp_texenv_state[i].color[3] = 1.0f;
    }
    fp_light_tint = false;
    fp_lighting_enabled = false;
    memset(fp_light_enabled, 0, sizeof(fp_light_enabled));
    memset(fp_light_position_valid, 0, sizeof(fp_light_position_valid));
    memset(fp_light_diffuse_valid, 0, sizeof(fp_light_diffuse_valid));
    memset(fp_light_ambient_valid, 0, sizeof(fp_light_ambient_valid));
    memset(fp_light_specular_valid, 0, sizeof(fp_light_specular_valid));
    for(int i = 0; i < FP_MAX_LIGHTS; i++) {
        fp_light_pos_eye[i][0] = 0.0f;
        fp_light_pos_eye[i][1] = 0.0f;
        fp_light_pos_eye[i][2] = 1.0f;
        fp_light_pos_eye[i][3] = 0.0f;
        fp_light_position[i][0] = 0.0f;
        fp_light_position[i][1] = 0.0f;
        fp_light_position[i][2] = 1.0f;
        fp_light_diffuse[i][0] = fp_light_diffuse[i][1] = fp_light_diffuse[i][2] =
            (i == 0) ? 1.0f : 0.0f;
        fp_light_diffuse[i][3] = 1.0f;
        fp_light_specular[i][0] = fp_light_specular[i][1] = fp_light_specular[i][2] =
            (i == 0) ? 1.0f : 0.0f;
        fp_light_specular[i][3] = 1.0f;
        fp_light_ambient[i][0] = fp_light_ambient[i][1] = fp_light_ambient[i][2] = 0.0f;
        fp_light_ambient[i][3] = 1.0f;
        fp_light_atten[i][0] = 1.0f;
        fp_light_atten[i][1] = 0.0f;
        fp_light_atten[i][2] = 0.0f;
        fp_light_atten[i][3] = -1.0f;
        fp_light_spot[i][0] = 0.0f;
        fp_light_spot[i][1] = 0.0f;
        fp_light_spot[i][2] = -1.0f;
        fp_light_spot[i][3] = 0.0f;
    }
    fp_light_model_ambient[0] = fp_light_model_ambient[1] = fp_light_model_ambient[2] = 0.2f;
    fp_light_model_ambient[3] = 1.0f;
    fp_light_model_ambient_valid = false;
    fp_light_model_local_viewer = false;
    fp_light_model_two_side = false;
    fp_mat_ambient[0] = fp_mat_ambient[1] = fp_mat_ambient[2] = 0.2f;
    fp_mat_ambient[3] = 1.0f;
    fp_mat_diffuse[0] = fp_mat_diffuse[1] = fp_mat_diffuse[2] = 0.8f;
    fp_mat_diffuse[3] = 1.0f;
    fp_mat_specular[0] = fp_mat_specular[1] = fp_mat_specular[2] = 0.0f;
    fp_mat_specular[3] = 1.0f;
    fp_mat_emission[0] = fp_mat_emission[1] = fp_mat_emission[2] = 0.0f;
    fp_mat_emission[3] = 1.0f;
    fp_mat_shininess = 0.0f;
    fp_current_normal[0] = 0.0f;
    fp_current_normal[1] = 0.0f;
    fp_current_normal[2] = 1.0f;
    fp_lighting_revision++;
    if(fp_lighting_revision == 0) fp_lighting_revision = 1;
    fp_color_material_enabled = false;
    fp_color_material_configured = false;
    fp_color_material_mode = GL_AMBIENT_AND_DIFFUSE;
    fp_gui_item_shading_active = false;
#if LTW_ENABLE_PROBES
    fp_gui_item_trace_count = 0;
#endif
    fp_blend_enabled = false;
    fp_blend_sfactor_rgb = GL_ONE;
    fp_blend_dfactor_rgb = GL_ZERO;
    fp_blend_sfactor_alpha = GL_ONE;
    fp_blend_dfactor_alpha = GL_ZERO;
    fp_depth_mask = true;
    fp_normalize_enabled = false;
    fp_rescale_normal_enabled = false;

    // 显示列表 CPU 快照保留，但 GL 对象句柄随旧 context 失效，清零后惰性重建
    fp_dl_reset_caches();
    // 纹理格式缓存同样随 context 失效
    fp_texfmt_epoch++;
    if(fp_texfmt_epoch == 0) fp_texfmt_epoch = 1;
    dl_replay_active = false;
    dl_replay_dirty = true;
    dl_current_vao = 0;
}

void fp_matrix_mode(GLenum mode) {
    switch(mode) {
        case GL_MODELVIEW:  fp_current_matrix = FP_MATRIX_MODELVIEW;  break;
        case GL_PROJECTION: fp_current_matrix = FP_MATRIX_PROJECTION; break;
        case GL_TEXTURE:    fp_current_matrix = FP_MATRIX_TEXTURE;    break;
        default: break;
    }
}

void fp_load_identity(void) {
    fp_mat_identity(fp_current_matrix_ptr());
}

void fp_load_matrixf(const GLfloat* m) {
    if(m) memcpy(fp_current_matrix_ptr(), m, FP_MATRIX_SIZE * sizeof(GLfloat));
}

void fp_load_matrixd(const GLdouble* m) {
    if(!m) return;
    GLfloat* dst = fp_current_matrix_ptr();
    for(int i = 0; i < FP_MATRIX_SIZE; i++) dst[i] = (GLfloat)m[i];
}

void fp_mult_matrixf(const GLfloat* m) {
    if(!m) return;
    GLfloat cur[FP_MATRIX_SIZE];
    memcpy(cur, fp_current_matrix_ptr(), sizeof(cur));
    fp_mat_mul(fp_current_matrix_ptr(), cur, m);
}

void fp_mult_matrixd(const GLdouble* m) {
    if(!m) return;
    GLfloat mm[FP_MATRIX_SIZE];
    for(int i = 0; i < FP_MATRIX_SIZE; i++) mm[i] = (GLfloat)m[i];
    fp_mult_matrixf(mm);
}

void fp_push_matrix(void) {
    GLint* top = &fp_matrix_top[fp_current_matrix];
    if(*top >= FP_MAX_STACK_DEPTH - 1) return;
    memcpy(fp_matrix_stack[fp_current_matrix][*top + 1], fp_matrix_stack[fp_current_matrix][*top],
           FP_MATRIX_SIZE * sizeof(GLfloat));
    (*top)++;
}

void fp_pop_matrix(void) {
    GLint* top = &fp_matrix_top[fp_current_matrix];
    if(*top <= 0) return;
    (*top)--;
}

void fp_ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    fp_mat_ortho(fp_current_matrix_ptr(), l, r, b, t, n, f);
}

void fp_frustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    fp_mat_frustum(fp_current_matrix_ptr(), l, r, b, t, n, f);
}

void fp_translatef(GLfloat x, GLfloat y, GLfloat z) { fp_apply_translate(x, y, z); }
void fp_translated(GLdouble x, GLdouble y, GLdouble z) { fp_apply_translate((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void fp_scalef(GLfloat x, GLfloat y, GLfloat z) { fp_apply_scale(x, y, z); }
void fp_scaled(GLdouble x, GLdouble y, GLdouble z) { fp_apply_scale((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void fp_rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) { fp_apply_rotate(angle, x, y, z); }
void fp_rotated(GLdouble angle, GLdouble x, GLdouble y, GLdouble z) { fp_apply_rotate((GLfloat)angle, (GLfloat)x, (GLfloat)y, (GLfloat)z); }

// ---- 即时模式 ----
// 允许合并进同一个批次的图元类型。TRIANGLE_STRIP/LINE_STRIP 提交时用
// GL_PRIMITIVE_RESTART_FIXED_INDEX 断开；TRIANGLE_FAN/POLYGON 等不合并
// （各自独立批次，绘制顺序不变）。
static bool fp_batch_can_append(GLenum mode) {
    return mode == GL_POINTS || mode == GL_LINES || mode == GL_TRIANGLES ||
           mode == GL_QUADS || mode == GL_TRIANGLE_STRIP || mode == GL_LINE_STRIP;
}

void fp_begin(GLenum mode) {
    // 显示列表编译期间不批处理：顶点按原逻辑逐段录制进列表
    if(dl_is_compiling()) {
        fp_immediate_mode = mode;
        fp_immediate_active = true;
        fp_immediate_count = 0;
        return;
    }
    // 绑定缓存失效时先补一次查询，避免用旧记忆值开批次
    if(!fp_bound_texture_valid) fp_refresh_bound_texture();
    // 状态变了就先把上一批提交，再以当前状态开新批
    if(fp_batch_active && (!fp_batch_state_matches(mode) || !fp_batch_can_append(mode))) {
        fp_flush_immediate_batch();
    }
    fp_immediate_mode = mode;
    fp_immediate_active = true;
    if(!fp_batch_active) {
        fp_immediate_count = 0;
        fp_batch_begin();
    }
    // 记录本段图元的起始顶点：strip 批处理用重启索引断开，需要知道段边界
    if(fp_batch_prim_count >= fp_batch_prim_cap) {
        GLsizei newcap = fp_batch_prim_cap == 0 ? 64 : fp_batch_prim_cap * 2;
        GLsizei* nb = (GLsizei*)realloc(fp_batch_prim_starts,
                                        (size_t)newcap * sizeof(GLsizei));
        if(nb) {
            fp_batch_prim_starts = nb;
            fp_batch_prim_cap = newcap;
        }
    }
    if(fp_batch_prim_count < fp_batch_prim_cap) {
        fp_batch_prim_starts[fp_batch_prim_count++] = fp_immediate_count;
    }
}

void fp_end(void) {
    if(!fp_immediate_active) return;
    if(dl_is_compiling() && fp_immediate_count > 0) {
        // 显示列表编译期间：把顶点快照录进列表，编译期不真正绘制
        if((GLsizei)fp_immediate_count <= FP_MAX_VERTICES) {
            size_t pl_size = sizeof(dl_immediate_payload_t);
            size_t vbytes = (size_t)fp_immediate_count * FP_VERTEX_BYTES;
            size_t total = pl_size + vbytes;
            if(total <= DL_OP_CAP) {
                uint8_t* buf = (uint8_t*)malloc(total);
                if(buf) {
                    dl_immediate_payload_t* pl = (dl_immediate_payload_t*)buf;
                    pl->mode = fp_immediate_mode;
                    pl->count = (uint32_t)fp_immediate_count;
                    pl->verts_off = (uint32_t)((pl_size + 7) & ~(size_t)7);
                    memcpy(buf + pl->verts_off, fp_immediate_vertices, vbytes);
                    dl_capture_op(DL_OP_IMMEDIATE, buf, (uint32_t)total);
                    free(buf);
                }
            }
        }
    }
    // 非编译路径：顶点已经留在 fp_immediate_vertices 里，批次由
    // fp_flush_immediate_batch() 在状态变化/应用绘制/帧切换时提交。
    fp_immediate_active = false;
}

void fp_vertex3fv(const GLfloat* v) { if(v) fp_immediate_push(v[0], v[1], v[2]); }
void fp_vertex3f(GLfloat x, GLfloat y, GLfloat z) { fp_immediate_push(x, y, z); }
void fp_vertex3d(GLdouble x, GLdouble y, GLdouble z) { fp_immediate_push((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void fp_vertex2f(GLfloat x, GLfloat y) { fp_immediate_push(x, y, 0.0f); }
void fp_vertex2d(GLdouble x, GLdouble y) { fp_immediate_push((GLfloat)x, (GLfloat)y, 0.0f); }
void fp_vertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    if(w != 0.0f) fp_immediate_push(x / w, y / w, z / w);
}
void fp_vertex3iv(const GLint* v) { if(v) fp_immediate_push((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void fp_vertex3sv(const GLshort* v) { if(v) fp_immediate_push((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void fp_vertex4fv(const GLfloat* v) { if(v) fp_vertex4f(v[0], v[1], v[2], v[3]); }
void fp_vertex2fv(const GLfloat* v) { if(v) fp_immediate_push(v[0], v[1], 0.0f); }

void fp_color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    fp_current_color[0] = r; fp_current_color[1] = g; fp_current_color[2] = b; fp_current_color[3] = a;
}
void fp_color3f(GLfloat r, GLfloat g, GLfloat b) { fp_color4f(r, g, b, 1.0f); }
void fp_color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    fp_color4f(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}
void fp_color3ub(GLubyte r, GLubyte g, GLubyte b) { fp_color4ub(r, g, b, 255); }
void fp_color4fv(const GLfloat* v) { if(v) fp_color4f(v[0], v[1], v[2], v[3]); }
void fp_color3fv(const GLfloat* v) { if(v) fp_color3f(v[0], v[1], v[2]); }
void fp_color4ubv(const GLubyte* v) { if(v) fp_color4ub(v[0], v[1], v[2], v[3]); }

void fp_texcoord2f_raw(GLfloat s, GLfloat t) {
    fp_current_texcoord[0] = s; fp_current_texcoord[1] = t;
}
void fp_texcoord3f_raw(GLfloat s, GLfloat t, GLfloat r) {
    fp_current_texcoord[0] = s; fp_current_texcoord[1] = t; fp_current_texcoord[2] = r;
}
void fp_texcoord4f_raw(GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    fp_current_texcoord[0] = s; fp_current_texcoord[1] = t;
    fp_current_texcoord[2] = r; fp_current_texcoord[3] = q;
}
void fp_texcoord2f(GLfloat s, GLfloat t) {
    // unit1 的即时模式纹理坐标（MC 1.12 光照贴图）不覆盖 unit0 的记录。
    if(fp_active_texture != GL_TEXTURE0) return;
    fp_texcoord2f_raw(s, t);
}
void fp_texcoord2fv(const GLfloat* v) { if(v) fp_texcoord2f(v[0], v[1]); }
void fp_texcoord1f(GLfloat s) { fp_texcoord2f(s, 0.0f); }
void fp_texcoord3f(GLfloat s, GLfloat t, GLfloat r) {
    if(fp_active_texture != GL_TEXTURE0) return;
    fp_texcoord3f_raw(s, t, r);
}
void fp_texcoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    if(fp_active_texture != GL_TEXTURE0) return;
    fp_texcoord4f_raw(s, t, r, q);
}
void fp_texcoord2d(GLdouble s, GLdouble t) { fp_texcoord2f((GLfloat)s, (GLfloat)t); }

void fp_normal3f(GLfloat x, GLfloat y, GLfloat z) {
    fp_current_normal[0] = x;
    fp_current_normal[1] = y;
    fp_current_normal[2] = z;
}
void fp_normal3fv(const GLfloat* v) { if(v) fp_normal3f(v[0], v[1], v[2]); }

// ---- 客户端数组 ----
static GLint fp_current_abo(void) {
    // 所有 ARRAY_BUFFER 绑定都经 glBindBuffer 包装器维护在
    // current_context->bound_buffers[0]，无需每次 glVertexPointer 都做
    // 一次同步 glGetIntegerv（F3 每行 drawRect 都会设置顶点指针）。
    return current_context ? (GLint)current_context->bound_buffers[0] : 0;
}

void fp_vertex_pointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    fp_client_vertex_size = size; fp_client_vertex_type = type;
    fp_client_vertex_stride = stride; fp_client_vertex_ptr = pointer;
    fp_client_vertex_abo = fp_current_abo();
}

void fp_note_vbo_upload(GLuint abo, GLintptr offset, GLsizeiptr size, const void* data) {
    if(abo == 0) return;
    if(!data || size <= 0) {
        fp_invalidate_vbo_upload(abo);
        return;
    }
    fp_vbo_upload_cache.abo = abo;
    fp_vbo_upload_cache.offset = offset;
    fp_vbo_upload_cache.data = data;
    fp_vbo_upload_cache.size = size;
}

void fp_invalidate_vbo_upload(GLuint abo) {
    if(abo == 0 || fp_vbo_upload_cache.abo != abo) return;
    fp_vbo_upload_cache.abo = 0;
    fp_vbo_upload_cache.offset = 0;
    fp_vbo_upload_cache.data = NULL;
    fp_vbo_upload_cache.size = 0;
}

// MathCode: 生物黑闪根因修复——常量 lightmap 快照只从 VBO 路径（方块段 abo!=0）取值。CPU 拷贝路径的绘制
// （云/闪电/天气层等自发光 quad）会把快照污染成 (0,0)，
// 之后所有实体 DL 回放采样 lightmap 最暗角=全身黑。
static void fp_snapshot_lightmap_uv_vbo(void) {
    if(fp_client_texcoord1_type != GL_SHORT || fp_client_texcoord1_size < 2 ||
       fp_client_texcoord1_abo == 0) {
#if LTW_ENABLE_PROBES
        if(ltw_lightmap_trace)
            LTW_ERROR_PRINTF("[LMT] t1skip type=0x%x size=%d abo=%d",
                             fp_client_texcoord1_type, fp_client_texcoord1_size,
                             fp_client_texcoord1_abo);
#endif
        return;
    }
    if(fp_vbo_upload_cache.abo != (GLuint)fp_client_texcoord1_abo || !fp_vbo_upload_cache.data) {
#if LTW_ENABLE_PROBES
        if(ltw_lightmap_trace)
            LTW_ERROR_PRINTF("[LMT] t1nomatch upabo=%u updata=%p want=%d",
                             fp_vbo_upload_cache.abo, fp_vbo_upload_cache.data,
                             fp_client_texcoord1_abo);
#endif
        return;
    }
#if LTW_ENABLE_PROBES
    if(ltw_lightmap_trace)
        LTW_ERROR_PRINTF("[LMT] t1match upabo=%u", fp_vbo_upload_cache.abo);
#endif
    // unit1 指针是 VBO 绝对偏移；上传偏移 + 指针偏移定位 UV1 在 CPU 缓冲中的位置
    ptrdiff_t abs_off = (ptrdiff_t)((uintptr_t)fp_client_texcoord1_ptr +
                                    (uintptr_t)fp_vbo_upload_cache.offset);
    if(abs_off < 0 || (GLsizeiptr)abs_off + 4 > fp_vbo_upload_cache.size) return;
    const uint8_t* p = (const uint8_t*)fp_vbo_upload_cache.data + abs_off;
    int16_t u0 = *(const int16_t*)p;
    int16_t v0 = *(const int16_t*)(p + 2);
#if LTW_ENABLE_PROBES
    if(ltw_lightmap_trace) {
        LTW_ERROR_PRINTF("[LMT] t1uv u0=%d v0=%d", u0, v0);
    }
#endif
    if(u0 >= 0 && u0 <= 255 && v0 >= 0 && v0 <= 255) {
        fp_last_lightmap_uv_snap[0] = (GLfloat)u0 / 16.0f;
        fp_last_lightmap_uv_snap[1] = (GLfloat)v0 / 16.0f;
        fp_last_lightmap_uv_valid = true;
    }
}

void fp_texcoord_pointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    if(fp_client_active_texture == GL_TEXTURE0) {
        fp_client_texcoord_size = size; fp_client_texcoord_type = type;
        fp_client_texcoord_stride = stride; fp_client_texcoord_ptr = pointer;
        fp_client_texcoord_abo = fp_current_abo();
    } else if(fp_client_active_texture == GL_TEXTURE1) {
        // unit1 = 光照贴图坐标（MC 1.12 方块渲染的昼夜亮度），单独记录，
        // 不覆盖 unit0 的图集 UV。
        fp_client_texcoord1_size = size; fp_client_texcoord1_type = type;
        fp_client_texcoord1_stride = stride; fp_client_texcoord1_ptr = pointer;
        fp_client_texcoord1_abo = fp_current_abo();
        // CPU 路径 pointer==NULL 表示没有数据；VBO 路径 NULL 是合法偏移 0。
        fp_client_texcoord1_touched = (pointer != NULL || fp_client_texcoord1_abo != 0);
        // MathCode: VBO 路径快照——从 Tessellator 上传缓存取首顶点亮度
        if(fp_client_texcoord1_touched) fp_snapshot_lightmap_uv_vbo();
        // MathCode: 云黑闪诊断——谁在世界段后设 unit1 指针（量极小，仅 UNIT1 指针设置点）
#if LTW_ENABLE_PROBES
        if(ltw_lightmap_trace) {
            LTW_ERROR_PRINTF("[LMT] t1ptr size=%d type=0x%x stride=%d ptr=%p abo=%d",
                             size, type, stride, pointer, fp_client_texcoord1_abo);
        }
#endif
    }
}
void fp_set_client_active_texture(GLenum unit) {
    fp_client_active_texture = unit;
}
void fp_color_pointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    fp_client_color_size = size; fp_client_color_type = type;
    fp_client_color_stride = stride; fp_client_color_ptr = pointer;
    fp_client_color_abo = fp_current_abo();
}
void fp_normal_pointer(GLenum type, GLsizei stride, const void* pointer) {
    fp_client_normal_type = type; fp_client_normal_stride = stride; fp_client_normal_ptr = pointer;
    fp_client_normal_abo = fp_current_abo();
    // MathCode 2026-09-28：本次绘制真实调用过 glNormalPointer（ITEM 格式
    // 有 NORMAL_3B 元素会调用；BLOCK/GUI 矩形不会）。与 texcoord1_touched
    // 同理，绘制时消费并清零，避免残留指针误判格式。
    fp_client_normal_touched = true;
}

void fp_end_gui_item_shading(void) {
    fp_gui_item_shading_active = false;
    fp_last_guilighting = -1;
}
void fp_enable_client_state(GLenum cap) {
    switch(cap) {
        case GL_VERTEX_ARRAY:  fp_client_vertex_enabled = true;   break;
        case GL_TEXTURE_COORD_ARRAY:
            if(fp_client_active_texture == GL_TEXTURE0) fp_client_texcoord_enabled = true;
            else if(fp_client_active_texture == GL_TEXTURE1) fp_client_texcoord1_enabled = true;
            break;
        case GL_COLOR_ARRAY:   fp_client_color_enabled = true;    break;
        case GL_NORMAL_ARRAY:  fp_client_normal_enabled = true;   break;
        default: break;
    }
}
void fp_disable_client_state(GLenum cap) {
    switch(cap) {
        case GL_VERTEX_ARRAY:  fp_client_vertex_enabled = false;  break;
        case GL_TEXTURE_COORD_ARRAY:
            if(fp_client_active_texture == GL_TEXTURE0) fp_client_texcoord_enabled = false;
            else if(fp_client_active_texture == GL_TEXTURE1) fp_client_texcoord1_enabled = false;
            break;
        case GL_COLOR_ARRAY:   fp_client_color_enabled = false;   break;
        case GL_NORMAL_ARRAY:  fp_client_normal_enabled = false;   break;
        default: break;
    }
}
// 从客户端数组读取一个元素的原始数值（支持 CPU 指针与 VBO 偏移）。
// 返回 false 表示数组不可用/越界/类型不支持。
static bool fp_read_client_array(const void* ptr, GLint abo, GLenum type,
                                 GLint size, GLsizei stride, GLint index,
                                 GLdouble out[4], GLint* out_count) {
    if(index < 0 || size <= 0 || size > 4) return false;
    size_t comp = fp_type_bytes(type);
    if(comp == 0) return false;
    size_t elem = comp * (size_t)size;
    if(elem > 32) return false;
    if(stride < 0) return false;
    size_t step = stride > 0 ? (size_t)stride : elem;
    size_t off = (size_t)index * step;
    uint8_t buf[32];
    if(abo == 0) {
        if(!ptr) return false;
        memcpy(buf, (const uint8_t*)ptr + off, elem);
    } else {
        if(!es3_functions.glMapBufferRange || !es3_functions.glUnmapBuffer) return false;
        GLint old_abo = current_context ? (GLint)current_context->bound_buffers[0] : 0;
        GLintptr buf_off = (GLintptr)((uintptr_t)ptr + off);
        es3_functions.glBindBuffer(GL_ARRAY_BUFFER, (GLuint)abo);
        void* mapped = es3_functions.glMapBufferRange(GL_ARRAY_BUFFER, buf_off,
                                                      (GLsizeiptr)elem, GL_MAP_READ_BIT);
        if(!mapped) {
            es3_functions.glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
            return false;
        }
        memcpy(buf, mapped, elem);
        es3_functions.glUnmapBuffer(GL_ARRAY_BUFFER);
        es3_functions.glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
    }
    for(int i = 0; i < size; i++) {
        const uint8_t* p = buf + (size_t)i * comp;
        GLdouble value = 0.0;
        switch(type) {
            case GL_FLOAT: {
                float f; memcpy(&f, p, sizeof(f)); value = (GLdouble)f; break;
            }
            case GL_DOUBLE: {
                double d; memcpy(&d, p, sizeof(d)); value = d; break;
            }
            case GL_BYTE: {
                int8_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            case GL_UNSIGNED_BYTE: {
                uint8_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            case GL_SHORT: {
                int16_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            case GL_UNSIGNED_SHORT: {
                uint16_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            case GL_INT: {
                int32_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            case GL_UNSIGNED_INT: {
                uint32_t x; memcpy(&x, p, sizeof(x)); value = (GLdouble)x; break;
            }
            default:
                return false;
        }
        out[i] = value;
    }
    if(out_count) *out_count = size;
    return true;
}

static GLfloat fp_color_array_component(GLdouble v, GLenum type) {
    GLfloat f;
    switch(type) {
        case GL_BYTE: f = (GLfloat)(v / 127.0); return f < -1.0f ? -1.0f : f;
        case GL_SHORT: f = (GLfloat)(v / 32767.0); return f < -1.0f ? -1.0f : f;
        case GL_INT: f = (GLfloat)(v / 2147483647.0); return f < -1.0f ? -1.0f : f;
        case GL_UNSIGNED_BYTE: f = (GLfloat)(v / 255.0); return f > 1.0f ? 1.0f : f;
        case GL_UNSIGNED_SHORT: f = (GLfloat)(v / 65535.0); return f > 1.0f ? 1.0f : f;
        case GL_UNSIGNED_INT: f = (GLfloat)(v / 4294967295.0); return f > 1.0f ? 1.0f : f;
        default: return (GLfloat)v;
    }
}

static GLfloat fp_normal_array_component(GLdouble v, GLenum type) {
    switch(type) {
        case GL_FLOAT:
        case GL_DOUBLE:
            return (GLfloat)v;
        default: {
            GLfloat f = fp_color_array_component(v, type);
            return f < -1.0f ? -1.0f : (f > 1.0f ? 1.0f : f);
        }
    }
}

static bool fp_array_read_vertex(GLint index, GLfloat out[4]) {
    if(!fp_client_vertex_enabled || fp_client_vertex_size <= 0) return false;
    GLdouble v[4] = {0.0, 0.0, 0.0, 1.0};
    GLint n = 0;
    if(!fp_read_client_array(fp_client_vertex_ptr, fp_client_vertex_abo,
                             fp_client_vertex_type, fp_client_vertex_size,
                             fp_client_vertex_stride, index, v, &n)) return false;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for(int i = 0; i < n && i < 4; i++) out[i] = (GLfloat)v[i];
    return true;
}

static void fp_array_read_color(GLint index) {
    if(!fp_client_color_enabled || fp_client_color_size <= 0) return;
    GLdouble v[4] = {0.0, 0.0, 0.0, 1.0};
    GLint n = 0;
    if(!fp_read_client_array(fp_client_color_ptr, fp_client_color_abo,
                             fp_client_color_type, fp_client_color_size,
                             fp_client_color_stride, index, v, &n)) return;
    GLfloat c[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    for(int i = 0; i < n && i < 4; i++)
        c[i] = fp_color_array_component(v[i], fp_client_color_type);
    memcpy(fp_current_color, c, sizeof(c));
}

static void fp_array_read_normal(GLint index) {
    if(!fp_client_normal_enabled) return;
    GLdouble v[4] = {0.0, 0.0, 1.0, 1.0};
    GLint n = 0;
    if(!fp_read_client_array(fp_client_normal_ptr, fp_client_normal_abo,
                             fp_client_normal_type, 3,
                             fp_client_normal_stride, index, v, &n)) return;
    for(int i = 0; i < 3; i++)
        fp_current_normal[i] = fp_normal_array_component(v[i], fp_client_normal_type);
}

static void fp_array_read_texcoord(GLint index) {
    if(!fp_client_texcoord_enabled || fp_client_texcoord_size <= 0) return;
    GLdouble v[4] = {0.0, 0.0, 0.0, 1.0};
    GLint n = 0;
    if(!fp_read_client_array(fp_client_texcoord_ptr, fp_client_texcoord_abo,
                             fp_client_texcoord_type, fp_client_texcoord_size,
                             fp_client_texcoord_stride, index, v, &n)) return;
    fp_current_texcoord[0] = n > 0 ? (GLfloat)v[0] : 0.0f;
    fp_current_texcoord[1] = n > 1 ? (GLfloat)v[1] : 0.0f;
    fp_current_texcoord[2] = n > 2 ? (GLfloat)v[2] : 0.0f;
    fp_current_texcoord[3] = n > 3 ? (GLfloat)v[3] : 1.0f;
}

void fp_array_element(GLint i) {
    if(!fp_immediate_active || i < 0) return;
    GLfloat pos[4];
    if(!fp_array_read_vertex(i, pos)) return;
    fp_array_read_color(i);
    fp_array_read_normal(i);
    fp_array_read_texcoord(i);
    if(pos[3] != 0.0f) fp_immediate_push(pos[0] / pos[3], pos[1] / pos[3], pos[2] / pos[3]);
    else fp_immediate_push(pos[0], pos[1], pos[2]);
}

// ---- 纹理状态 ----
static int fp_texenv_unit_index(GLenum unit) {
    switch(unit) {
        case GL_TEXTURE0: return 0;
        case GL_TEXTURE1: return 1;
        case GL_TEXTURE2: return 2;
        default: return -1;
    }
}

// MathCode: 按当前活动纹理单元记录 GL_TEXTURE_2D 启用状态
// （GL_TEXTURE_2D 是 per-unit 的桌面状态，unit1 的 disable 不能影响 unit0）。
void fp_set_texture_enabled_unit(GLenum unit, bool enabled) {
    int idx = fp_texenv_unit_index(unit);
    if(idx >= 0 && idx < FP_TEXENV_UNITS) {
#if LTW_ENABLE_PROBES
        if(ltw_tex_trace && fp_texture_enabled[idx] != enabled) {
            LTW_ERROR_PRINTF("[GTR] tee unit=0x%x idx=%d %d->%d en0=%d f%d",
                             (unsigned)unit, idx,
                             fp_texture_enabled[idx] ? 1 : 0, enabled ? 1 : 0,
                             fp_texture_enabled[0] ? 1 : 0,
                             (int)ltw_tex_trace_frame);
        }
#endif
        fp_texture_enabled[idx] = enabled;
    }
}
void fp_set_texture_enabled(bool enabled) {
    fp_set_texture_enabled_unit(fp_active_texture, enabled);
}
// MathCode: 实体真实光照窗口锚——lightmap 单元（unit1）的启用状态。
// MC enableLightmap~disableLightmap 之间设置的 multiTexCoord2f(GL_TEXTURE1)
// 才是实体光照；disable 后的重置值 (0,0) 不许污染。
bool fp_lightmap_enabled(void) {
    return fp_texture_enabled[1];
}

// 显示列表回放专用：TEXTURE_ENABLE op 录制时来自 unit0 的
// glEnable/glDisable(GL_TEXTURE_2D)，回放时固定写 unit0 槽位。
void fp_set_unit0_texture_enabled(bool enabled) {
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace && fp_texture_enabled[0] != enabled) {
        LTW_ERROR_PRINTF("[GTR] tee0dl %d->%d f%d",
                         fp_texture_enabled[0] ? 1 : 0, enabled ? 1 : 0,
                         (int)ltw_tex_trace_frame);
    }
#endif
    fp_texture_enabled[0] = enabled;
}
void fp_set_active_texture(GLuint unit) {
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace && unit != fp_active_texture) {
        LTW_ERROR_PRINTF("[GTR] act 0x%x->0x%x prog=%u f%d",
                         (unsigned)fp_active_texture, (unsigned)unit,
                         current_context ? (unsigned)current_context->program : 0u,
                         (int)ltw_tex_trace_frame);
    }
#endif
    fp_active_texture = unit;
    // unit0 绑定由 glBindTexture 包装器按活动单元 CPU 跟踪（fp_notify_texture_bind_tex），
    // 切回 unit0 不需要向驱动查询（省每次 glActiveTexture(GL_TEXTURE0) 的 2 次同步查询）。
}

// MathCode: 只有 unit1（光照贴图）的“GL_INTERPOLATE + 常量色 + SRC_ALPHA 因子”组合
// 才是受伤红闪/亮度色，推导成 shader 能用的开关。
static void fp_texenv_recompute(void) {
    const fp_texenv_unit_t* u = &fp_texenv_state[1];
    fp_light_tint = (u->env_mode == GL_COMBINE &&
                     u->combine_rgb == GL_INTERPOLATE &&
                     u->src0_rgb == GL_CONSTANT &&
                     u->src2_rgb == GL_CONSTANT &&
                     u->operand2_rgb == GL_SRC_ALPHA);
}

// MathCode: 桌面 glTexEnv* 状态入口（GLES 无对应物，固定管线内部模拟）
void fp_texenv(GLenum target, GLenum pname, const GLfloat* fparams, const GLint* iparams, bool is_int) {
    if(!current_context || target != GL_TEXTURE_ENV) return;
    int idx = fp_texenv_unit_index(fp_active_texture);
    if(idx < 0 || idx >= FP_TEXENV_UNITS) return;
    fp_texenv_unit_t* u = &fp_texenv_state[idx];
    switch(pname) {
        case GL_TEXTURE_ENV_MODE:
            u->env_mode = is_int ? *iparams : (GLint)*fparams;
            break;
        case GL_TEXTURE_ENV_COLOR:
            if(is_int) {
                for(int i = 0; i < 4; i++) u->color[i] = (GLfloat)iparams[i];
            } else {
                for(int i = 0; i < 4; i++) u->color[i] = fparams[i];
            }
            break;
        case GL_COMBINE_RGB:
            u->combine_rgb = is_int ? *iparams : (GLint)*fparams;
            break;
        case GL_SOURCE0_RGB:
            u->src0_rgb = is_int ? *iparams : (GLint)*fparams;
            break;
        case GL_SOURCE2_RGB:
            u->src2_rgb = is_int ? *iparams : (GLint)*fparams;
            break;
        case GL_OPERAND2_RGB:
            u->operand2_rgb = is_int ? *iparams : (GLint)*fparams;
            break;
        default:
            break;
    }
    if(idx == 1) fp_texenv_recompute();
}

void fp_notify_texture_bind(void) {
    if(fp_active_texture == GL_TEXTURE0) fp_refresh_bound_texture();
}

// ---- alpha test ----
void fp_set_alpha_test(bool enabled) { fp_alpha_test = enabled; }
void fp_alpha_func(GLenum func, GLfloat ref) { fp_alpha_test_func = func; fp_alpha_ref = ref; }

void fp_set_blend_enabled(bool enabled) { fp_blend_enabled = enabled; }
void fp_set_blend_func(GLenum sfactor, GLenum dfactor) {
    fp_blend_sfactor_rgb = fp_blend_sfactor_alpha = sfactor;
    fp_blend_dfactor_rgb = fp_blend_dfactor_alpha = dfactor;
}
void fp_set_blend_func_separate(GLenum sfactorRGB, GLenum dfactorRGB,
                                GLenum sfactorAlpha, GLenum dfactorAlpha) {
    fp_blend_sfactor_rgb = sfactorRGB;
    fp_blend_dfactor_rgb = dfactorRGB;
    fp_blend_sfactor_alpha = sfactorAlpha;
    fp_blend_dfactor_alpha = dfactorAlpha;
}

// ---- glPushAttrib/glPopAttrib 状态栈 ----
// 覆盖桌面固定管线最常用的 ENABLE/LIGHTING/FOG/CURRENT/TRANSFORM 组：
// GlStateManager.pushAttrib() 固定使用 GL_ENABLE_BIT | GL_LIGHTING_BIT，
// 旧版 Forge mod 也可能用 GL_ALL_ATTRIB_BITS。未实现的状态组保持现状
// （与之前的空实现相同），已实现的组按桌面语义保存/恢复。
#define FP_ATTRIB_STACK_DEPTH 16
#define FP_ATTRIB_DRIVER_CAP_COUNT 8
static const GLenum fp_attrib_driver_caps[FP_ATTRIB_DRIVER_CAP_COUNT] = {
    GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_STENCIL_TEST,
    GL_POLYGON_OFFSET_FILL, GL_DITHER, GL_SAMPLE_ALPHA_TO_COVERAGE,
    GL_SAMPLE_COVERAGE
};
typedef struct {
    GLbitfield mask;
    bool texture_enabled[FP_TEXENV_UNITS];
    bool alpha_test;
    bool lighting_enabled;
    bool light_enabled[FP_MAX_LIGHTS];
    bool color_material_enabled;
    bool normalize_enabled;
    bool rescale_normal_enabled;
    bool blend_enabled;
    GLboolean driver_enabled[FP_ATTRIB_DRIVER_CAP_COUNT];
    bool color_material_configured;
    GLenum color_material_mode;
    GLfloat light_position[FP_MAX_LIGHTS][3];
    bool light_position_valid[FP_MAX_LIGHTS];
    GLfloat light_pos_eye[FP_MAX_LIGHTS][4];
    GLfloat light_diffuse[FP_MAX_LIGHTS][4];
    bool light_diffuse_valid[FP_MAX_LIGHTS];
    GLfloat light_ambient[FP_MAX_LIGHTS][4];
    bool light_ambient_valid[FP_MAX_LIGHTS];
    GLfloat light_specular[FP_MAX_LIGHTS][4];
    bool light_specular_valid[FP_MAX_LIGHTS];
    GLfloat light_atten[FP_MAX_LIGHTS][4];
    GLfloat light_spot[FP_MAX_LIGHTS][4];
    GLfloat light_model_ambient[4];
    bool light_model_ambient_valid;
    bool light_model_local_viewer;
    bool light_model_two_side;
    GLfloat mat_ambient[4];
    GLfloat mat_diffuse[4];
    GLfloat mat_specular[4];
    GLfloat mat_emission[4];
    GLfloat mat_shininess;
    GLenum shade_model;
    GLfloat fog_color[4];
    GLfloat fog_density;
    GLfloat fog_start;
    GLfloat fog_end;
    GLfloat fog_scale;
    GLint fog_mode;
    GLfloat current_color[4];
    GLfloat current_normal[3];
    GLfloat current_texcoord[4];
    fp_matrix_mode_t current_matrix;
} fp_attrib_snapshot_t;
static fp_attrib_snapshot_t fp_attrib_stack[FP_ATTRIB_STACK_DEPTH];
static int fp_attrib_depth = 0;

static void fp_attrib_reset(void) {
    fp_attrib_depth = 0;
    fp_shade_model_state = 0x1D01; // GL_SMOOTH
}

void fp_shade_model(GLenum mode) {
    if(mode == GL_FLAT || mode == GL_SMOOTH) fp_shade_model_state = mode;
}

void fp_push_attrib(GLbitfield mask) {
    if(!current_context) return;
    if(fp_attrib_depth >= FP_ATTRIB_STACK_DEPTH) {
        LTW_ERROR_PRINTF("fp: glPushAttrib stack overflow");
        return;
    }
    fp_attrib_snapshot_t* s = &fp_attrib_stack[fp_attrib_depth];
    memset(s, 0, sizeof(*s));
    s->mask = mask;
    if(mask & GL_ENABLE_BIT) {
        memcpy(s->texture_enabled, fp_texture_enabled, sizeof(s->texture_enabled));
        s->alpha_test = fp_alpha_test;
        s->lighting_enabled = fp_lighting_enabled;
        memcpy(s->light_enabled, fp_light_enabled, sizeof(s->light_enabled));
        s->color_material_enabled = fp_color_material_enabled;
        s->normalize_enabled = fp_normalize_enabled;
        s->rescale_normal_enabled = fp_rescale_normal_enabled;
        s->blend_enabled = fp_blend_enabled;
        for(int i = 0; i < FP_ATTRIB_DRIVER_CAP_COUNT; i++) {
            s->driver_enabled[i] = es3_functions.glIsEnabled(fp_attrib_driver_caps[i]);
        }
    }
    if(mask & GL_LIGHTING_BIT) {
        s->color_material_configured = fp_color_material_configured;
        s->color_material_mode = fp_color_material_mode;
        memcpy(s->light_position, fp_light_position, sizeof(s->light_position));
        memcpy(s->light_position_valid, fp_light_position_valid, sizeof(s->light_position_valid));
        memcpy(s->light_pos_eye, fp_light_pos_eye, sizeof(s->light_pos_eye));
        memcpy(s->light_diffuse, fp_light_diffuse, sizeof(s->light_diffuse));
        memcpy(s->light_diffuse_valid, fp_light_diffuse_valid, sizeof(s->light_diffuse_valid));
        memcpy(s->light_ambient, fp_light_ambient, sizeof(s->light_ambient));
        memcpy(s->light_ambient_valid, fp_light_ambient_valid, sizeof(s->light_ambient_valid));
        memcpy(s->light_specular, fp_light_specular, sizeof(s->light_specular));
        memcpy(s->light_specular_valid, fp_light_specular_valid, sizeof(s->light_specular_valid));
        memcpy(s->light_atten, fp_light_atten, sizeof(s->light_atten));
        memcpy(s->light_spot, fp_light_spot, sizeof(s->light_spot));
        memcpy(s->light_model_ambient, fp_light_model_ambient, sizeof(s->light_model_ambient));
        s->light_model_ambient_valid = fp_light_model_ambient_valid;
        s->light_model_local_viewer = fp_light_model_local_viewer;
        s->light_model_two_side = fp_light_model_two_side;
        memcpy(s->mat_ambient, fp_mat_ambient, sizeof(s->mat_ambient));
        memcpy(s->mat_diffuse, fp_mat_diffuse, sizeof(s->mat_diffuse));
        memcpy(s->mat_specular, fp_mat_specular, sizeof(s->mat_specular));
        memcpy(s->mat_emission, fp_mat_emission, sizeof(s->mat_emission));
        s->mat_shininess = fp_mat_shininess;
        s->shade_model = fp_shade_model_state;
    }
    if(mask & GL_FOG_BIT) {
        memcpy(s->fog_color, fp_fog_color, sizeof(s->fog_color));
        s->fog_density = fp_fog_density;
        s->fog_start = fp_fog_start;
        s->fog_end = fp_fog_end;
        s->fog_scale = fp_fog_scale;
        s->fog_mode = fp_fog_mode;
    }
    if(mask & GL_CURRENT_BIT) {
        memcpy(s->current_color, fp_current_color, sizeof(s->current_color));
        memcpy(s->current_normal, fp_current_normal, sizeof(s->current_normal));
        memcpy(s->current_texcoord, fp_current_texcoord, sizeof(s->current_texcoord));
    }
    if(mask & GL_TRANSFORM_BIT) {
        s->current_matrix = fp_current_matrix;
    }
    fp_attrib_depth++;
}

void fp_pop_attrib(void) {
    if(!current_context || fp_attrib_depth <= 0) return;
    fp_attrib_snapshot_t* s = &fp_attrib_stack[--fp_attrib_depth];
    if(s->mask & GL_ENABLE_BIT) {
        memcpy(fp_texture_enabled, s->texture_enabled, sizeof(fp_texture_enabled));
        fp_alpha_test = s->alpha_test;
        fp_lighting_enabled = s->lighting_enabled;
        memcpy(fp_light_enabled, s->light_enabled, sizeof(fp_light_enabled));
        fp_color_material_enabled = s->color_material_enabled;
        fp_normalize_enabled = s->normalize_enabled;
        fp_rescale_normal_enabled = s->rescale_normal_enabled;
        fp_blend_enabled = s->blend_enabled;
        if(fp_blend_enabled) es3_functions.glEnable(GL_BLEND);
        else es3_functions.glDisable(GL_BLEND);
        for(int i = 0; i < FP_ATTRIB_DRIVER_CAP_COUNT; i++) {
            if(s->driver_enabled[i]) es3_functions.glEnable(fp_attrib_driver_caps[i]);
            else es3_functions.glDisable(fp_attrib_driver_caps[i]);
        }
    }
    if(s->mask & GL_LIGHTING_BIT) {
        fp_color_material_configured = s->color_material_configured;
        fp_color_material_mode = s->color_material_mode;
        memcpy(fp_light_position, s->light_position, sizeof(fp_light_position));
        memcpy(fp_light_position_valid, s->light_position_valid, sizeof(fp_light_position_valid));
        memcpy(fp_light_pos_eye, s->light_pos_eye, sizeof(fp_light_pos_eye));
        memcpy(fp_light_diffuse, s->light_diffuse, sizeof(fp_light_diffuse));
        memcpy(fp_light_diffuse_valid, s->light_diffuse_valid, sizeof(fp_light_diffuse_valid));
        memcpy(fp_light_ambient, s->light_ambient, sizeof(fp_light_ambient));
        memcpy(fp_light_ambient_valid, s->light_ambient_valid, sizeof(fp_light_ambient_valid));
        memcpy(fp_light_specular, s->light_specular, sizeof(fp_light_specular));
        memcpy(fp_light_specular_valid, s->light_specular_valid, sizeof(fp_light_specular_valid));
        memcpy(fp_light_atten, s->light_atten, sizeof(fp_light_atten));
        memcpy(fp_light_spot, s->light_spot, sizeof(fp_light_spot));
        memcpy(fp_light_model_ambient, s->light_model_ambient, sizeof(fp_light_model_ambient));
        fp_light_model_ambient_valid = s->light_model_ambient_valid;
        fp_light_model_local_viewer = s->light_model_local_viewer;
        fp_light_model_two_side = s->light_model_two_side;
        memcpy(fp_mat_ambient, s->mat_ambient, sizeof(fp_mat_ambient));
        memcpy(fp_mat_diffuse, s->mat_diffuse, sizeof(fp_mat_diffuse));
        memcpy(fp_mat_specular, s->mat_specular, sizeof(fp_mat_specular));
        memcpy(fp_mat_emission, s->mat_emission, sizeof(fp_mat_emission));
        fp_mat_shininess = s->mat_shininess;
        fp_shade_model_state = s->shade_model;
    }
    if(s->mask & GL_FOG_BIT) {
        memcpy(fp_fog_color, s->fog_color, sizeof(fp_fog_color));
        fp_fog_density = s->fog_density;
        fp_fog_start = s->fog_start;
        fp_fog_end = s->fog_end;
        fp_fog_scale = s->fog_scale;
        fp_fog_mode = s->fog_mode;
    }
    if(s->mask & GL_CURRENT_BIT) {
        memcpy(fp_current_color, s->current_color, sizeof(fp_current_color));
        memcpy(fp_current_normal, s->current_normal, sizeof(fp_current_normal));
        memcpy(fp_current_texcoord, s->current_texcoord, sizeof(fp_current_texcoord));
    }
    if(s->mask & GL_TRANSFORM_BIT) {
        fp_current_matrix = s->current_matrix;
    }
    if(s->mask & (GL_ENABLE_BIT | GL_LIGHTING_BIT)) fp_lighting_dirty();
}

// ---- 绘制挂钩 ----
// 画之前直接查“当前绑定在活动纹理单元上的 2D 纹理”，而不是依赖
// glBindTexture 包装器里的记忆值。MC 的 GlStateManager 会缓存纹理绑定，
// 连续绘制同一字形时可能根本不调用 glBindTexture，记忆值一旦被其他
// 单元/路径覆盖，字就会以“无纹理”的纯色方块画出来。
// 现在 unit0 的绑定由 glBindTexture 包装器用 CPU 维护（fp_notify_texture_bind_tex），
// 这里的查询只作为兜底：活动单元切回 unit0、显示列表批量回放等防御性入口。

// 纹理格式/尺寸缓存查询：命中返回 true 并写出是否单通道与尺寸
static bool fp_texfmt_lookup(GLuint tex, bool* single, GLint* width, GLint* height) {
    if(!current_context) return false;
    unsigned idx = (unsigned)(tex * 2654435761u) & (FP_TEXFMT_CACHE_SIZE - 1);
    fp_texfmt_entry_t* e = &fp_texfmt_cache[idx];
    if(e->texture == tex && e->epoch == fp_texfmt_epoch &&
       e->ctx == (const void*)current_context) {
        *single = e->single_channel;
        if(width) *width = e->width;
        if(height) *height = e->height;
        return true;
    }
    return false;
}

// 纹理格式缓存写入（直接映射槽，冲突时覆盖，最坏只是多一次驱动查询）
static void fp_texfmt_store(GLuint tex, bool single, GLint width, GLint height) {
    if(!current_context) return;
    unsigned idx = (unsigned)(tex * 2654435761u) & (FP_TEXFMT_CACHE_SIZE - 1);
    fp_texfmt_entry_t* e = &fp_texfmt_cache[idx];
    e->texture = tex;
    e->single_channel = single;
    e->width = width;
    e->height = height;
    e->epoch = fp_texfmt_epoch;
    e->ctx = (const void*)current_context;
}

// 解析纹理是否单通道及尺寸（当前活动单元绑定的纹理）：缓存未命中才查询驱动
static void fp_texfmt_resolve_full(GLuint tex, bool* single, GLint* width, GLint* height) {
    bool s = false;
    GLint w = 0, h = 0;
    if(fp_texfmt_lookup(tex, &s, &w, &h)) {
        if(single) *single = s;
        if(width) *width = w;
        if(height) *height = h;
        return;
    }
    GLint fmt = 0;
    es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                           GL_TEXTURE_INTERNAL_FORMAT, &fmt);
    es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                           GL_TEXTURE_WIDTH, &w);
    es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                           GL_TEXTURE_HEIGHT, &h);
    s = (fmt == GL_R8 || fmt == GL_RED || fmt == GL_R16F || fmt == GL_R32F);
    fp_texfmt_store(tex, s, w, h);
    if(single) *single = s;
    if(width) *width = w;
    if(height) *height = h;
}

static bool fp_texfmt_resolve(GLuint tex) {
    bool single = false;
    fp_texfmt_resolve_full(tex, &single, NULL, NULL);
    return single;
}

static void fp_refresh_bound_texture(void) {
    if(!current_context) return;
    // GL_TEXTURE_BINDING_2D 查询的是“当前活动单元”的绑定；固定管线始终用
    // unit0 绘制，这里临时切到 unit0 再查询，避免活动单元是 unit1 时
    // 把光照贴图当成方块纹理。
    GLint old_active = 0;
    es3_functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
    if(old_active != GL_TEXTURE0) es3_functions.glActiveTexture(GL_TEXTURE0);
    GLint tex = 0;
    es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    fp_bound_texture = (GLuint)tex;
    fp_bound_single_channel = (tex != 0) && fp_texfmt_resolve((GLuint)tex);
    fp_bound_texture_valid = true;
    if(old_active != GL_TEXTURE0) es3_functions.glActiveTexture((GLenum)old_active);
    // 同步内部活动单元跟踪（refresh 结束后活动单元即 old_active）
    fp_active_texture = (GLenum)old_active;
}

// 只读探针：查询 unit0 真实绑定，不修改 fp_bound_texture 跟踪值。
// 用于对照“CPU 跟踪 vs 驱动真值”，定位纹理绑定/启停失同步。
static GLuint fp_peek_unit0_binding(void) {
    GLint old_active = 0;
    GLint tex = 0;
    es3_functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
    if(old_active != GL_TEXTURE0) es3_functions.glActiveTexture(GL_TEXTURE0);
    es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    if(old_active != GL_TEXTURE0) es3_functions.glActiveTexture((GLenum)old_active);
    return (GLuint)tex;
}

// glBindTexture(GL_TEXTURE_2D) 且活动单元为 unit0 时由包装器直接通知：
// 各单元的绑定用 CPU 维护，免去每次绑定的驱动查询（单通道判断走本地缓存）
void fp_notify_texture_bind_tex(GLuint texture) {
    if(!current_context) return;
    if(fp_active_texture == GL_TEXTURE0) {
        fp_bound_texture = texture;
        fp_bound_single_channel = (texture != 0) && fp_texfmt_resolve(texture);
        fp_bound_texture_valid = true;
    } else if(fp_active_texture == GL_TEXTURE1) {
        // 光照贴图单元（MC 每帧 updateLightmap 绑定 lightmap 纹理）；
        // Forge CloudRenderer 也会临时把 1x1 COLOR_TEX 绑到这里做云色调制。
        fp_bound_texture1 = texture;
        fp_bound_texture1_color_tex = false;
        if(texture != 0) {
            GLint w = 0, h = 0;
            fp_texfmt_resolve_full(texture, NULL, &w, &h);
            fp_bound_texture1_color_tex = (w == 1 && h == 1);
        }
    }
}

// 纹理被删除：若恰好是固定管线缓存的 unit0/unit1 绑定，同步清除并让
// 下次绘制前向驱动刷新一次（删除当前绑定纹理会隐式解绑）。
void fp_notify_texture_delete(GLuint texture) {
    if(!texture) return;
    if(texture == fp_bound_texture) {
        fp_bound_texture = 0;
        fp_bound_single_channel = false;
        fp_bound_texture_valid = false;
    }
    if(texture == fp_bound_texture1) {
        fp_bound_texture1 = 0;
        fp_bound_texture1_color_tex = false;
    }
}

// 纹理格式可能变化：使格式缓存整体失效（纹理上传不频繁，64 项惰性重建）
void fp_texture_upload_invalidate(void) {
    fp_texfmt_epoch++;
    if(fp_texfmt_epoch == 0) fp_texfmt_epoch = 1;
}

// 设置默认 program 的 uniforms（MVP + 纹理开关）。uUseTex 同时受“绑定纹理”
// 与 GL_TEXTURE_2D 启用状态控制：桌面固定管线里 glDisable(GL_TEXTURE_2D)
// 后即使有绑定纹理也不采样（MC 1.12 物品提示黑框、文字下划线走无纹理
// POSITION_COLOR 矩形，之前忽略启用状态导致采样到上一个绑定的纹理）。
// MathCode: 黑框修复——纹理采样必须同时满足“绑定了纹理”和
// “GL_TEXTURE_2D 已启用”（桌面固定管线语义）。
static GLint fp_color_material_mode_code(void) {
    switch(fp_color_material_mode) {
        case GL_AMBIENT: return 0;
        case GL_DIFFUSE: return 1;
        case GL_SPECULAR: return 2;
        case GL_EMISSION: return 3;
        case GL_AMBIENT_AND_DIFFUSE: return 4;
        default: return 4;
    }
}

static void fp_upload_lighting_uniforms(void) {
    if(fp_lightmodelambient_loc >= 0)
        es3_functions.glUniform4fv(fp_lightmodelambient_loc, 1, fp_light_model_ambient);
    if(fp_colormaterial_loc >= 0)
        es3_functions.glUniform1i(fp_colormaterial_loc, fp_color_material_enabled ? 1 : 0);
    if(fp_colormaterialmode_loc >= 0)
        es3_functions.glUniform1i(fp_colormaterialmode_loc, fp_color_material_mode_code());
    if(fp_localviewer_loc >= 0)
        es3_functions.glUniform1i(fp_localviewer_loc, fp_light_model_local_viewer ? 1 : 0);
    if(fp_matambient_loc >= 0)
        es3_functions.glUniform4fv(fp_matambient_loc, 1, fp_mat_ambient);
    if(fp_matdiffuse_loc >= 0)
        es3_functions.glUniform4fv(fp_matdiffuse_loc, 1, fp_mat_diffuse);
    if(fp_matspecular_loc >= 0)
        es3_functions.glUniform4fv(fp_matspecular_loc, 1, fp_mat_specular);
    if(fp_matemsision_loc >= 0)
        es3_functions.glUniform4fv(fp_matemsision_loc, 1, fp_mat_emission);
    if(fp_matshininess_loc >= 0)
        es3_functions.glUniform1f(fp_matshininess_loc, fp_mat_shininess);
    GLint mask = 0;
    for(int i = 0; i < FP_MAX_LIGHTS; i++) {
        if(fp_light_enabled[i]) mask |= (1 << i);
    }
    if(fp_lightmask_loc >= 0) es3_functions.glUniform1i(fp_lightmask_loc, mask);
    if(fp_lightpos_loc >= 0)
        es3_functions.glUniform4fv(fp_lightpos_loc, FP_MAX_LIGHTS, &fp_light_pos_eye[0][0]);
    if(fp_lightambient_loc >= 0)
        es3_functions.glUniform4fv(fp_lightambient_loc, FP_MAX_LIGHTS, &fp_light_ambient[0][0]);
    if(fp_lightdiffuse_loc >= 0)
        es3_functions.glUniform4fv(fp_lightdiffuse_loc, FP_MAX_LIGHTS, &fp_light_diffuse[0][0]);
    if(fp_lightspecular_loc >= 0)
        es3_functions.glUniform4fv(fp_lightspecular_loc, FP_MAX_LIGHTS, &fp_light_specular[0][0]);
    if(fp_lightatten_loc >= 0)
        es3_functions.glUniform4fv(fp_lightatten_loc, FP_MAX_LIGHTS, &fp_light_atten[0][0]);
    if(fp_lightspot_loc >= 0)
        es3_functions.glUniform4fv(fp_lightspot_loc, FP_MAX_LIGHTS, &fp_light_spot[0][0]);
}

static void fp_set_default_uniforms(void) {
    GLfloat mvp[FP_MATRIX_SIZE];
    fp_mat_mul(mvp, fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
               fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]]);
    // uniform 值没变就不重传：F3 一整屏文字共享同一组状态，30 次批次提交
    // 里只有第一次真正需要设 uniform。
    if(!fp_uniforms_initialized ||
       memcmp(fp_last_mvp, mvp, sizeof(fp_last_mvp)) != 0) {
        if(fp_mvp_loc >= 0) es3_functions.glUniformMatrix4fv(fp_mvp_loc, 1, GL_FALSE, mvp);
        memcpy(fp_last_mvp, mvp, sizeof(fp_last_mvp));
    }
    GLint lighting = (fp_lighting_enabled && !fp_gui_item_shading_active) ? 1 : 0;
    if(fp_gui_item_shading_active || lighting) {
        GLfloat normal_matrix[9];
        fp_normal_matrix(normal_matrix);
        if(!fp_uniforms_initialized ||
           memcmp(fp_last_gui_normal, normal_matrix, sizeof(fp_last_gui_normal)) != 0) {
            if(fp_normalmatrix_loc >= 0)
                es3_functions.glUniformMatrix3fv(fp_normalmatrix_loc, 1, GL_FALSE, normal_matrix);
            memcpy(fp_last_gui_normal, normal_matrix, sizeof(fp_last_gui_normal));
        }
    }
    if(fp_gui_item_shading_active) {
        if(!fp_uniforms_initialized ||
           memcmp(fp_last_gui_light0, fp_light_position[0], sizeof(fp_last_gui_light0)) != 0) {
            if(fp_guilight0_loc >= 0)
                es3_functions.glUniform3f(fp_guilight0_loc,
                                          fp_light_position[0][0],
                                          fp_light_position[0][1],
                                          fp_light_position[0][2]);
            memcpy(fp_last_gui_light0, fp_light_position[0], sizeof(fp_last_gui_light0));
        }
        if(!fp_uniforms_initialized ||
           memcmp(fp_last_gui_light1, fp_light_position[1], sizeof(fp_last_gui_light1)) != 0) {
            if(fp_guilight1_loc >= 0)
                es3_functions.glUniform3f(fp_guilight1_loc,
                                          fp_light_position[1][0],
                                          fp_light_position[1][1],
                                          fp_light_position[1][2]);
            memcpy(fp_last_gui_light1, fp_light_position[1], sizeof(fp_last_gui_light1));
        }
    }
    if(!fp_uniforms_initialized || fp_last_lighting != lighting) {
        if(fp_lighting_loc >= 0) es3_functions.glUniform1i(fp_lighting_loc, lighting);
        fp_last_lighting = lighting;
    }
    if(lighting) {
        const GLfloat* modelview =
            fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]];
        if(!fp_uniforms_initialized || !fp_last_modelview_valid ||
           memcmp(fp_last_modelview, modelview, sizeof(fp_last_modelview)) != 0) {
            if(fp_modelview_loc >= 0)
                es3_functions.glUniformMatrix4fv(fp_modelview_loc, 1, GL_FALSE, modelview);
            memcpy(fp_last_modelview, modelview, sizeof(fp_last_modelview));
            fp_last_modelview_valid = true;
        }
        if(!fp_uniforms_initialized || !fp_last_curcolor_valid ||
           memcmp(fp_last_curcolor, fp_current_color, sizeof(fp_last_curcolor)) != 0) {
            if(fp_curcolor_loc >= 0)
                es3_functions.glUniform4fv(fp_curcolor_loc, 1, fp_current_color);
            memcpy(fp_last_curcolor, fp_current_color, sizeof(fp_last_curcolor));
            fp_last_curcolor_valid = true;
        }
        if(!fp_uniforms_initialized ||
           fp_lighting_uploaded_revision != fp_lighting_revision) {
            fp_upload_lighting_uniforms();
            fp_lighting_uploaded_revision = fp_lighting_revision;
        }
    }
    GLint gui_lighting = fp_gui_item_shading_active ? 1 : 0;
    if(!fp_uniforms_initialized || fp_last_guilighting != gui_lighting) {
        if(fp_guilighting_loc >= 0)
            es3_functions.glUniform1i(fp_guilighting_loc, gui_lighting);
        fp_last_guilighting = gui_lighting;
    }
    GLint nofarclip = fp_draw_nofarclip ? 1 : 0;
    if(!fp_uniforms_initialized || fp_last_nofarclip != nofarclip) {
        if(fp_nofarclip_loc >= 0)
            es3_functions.glUniform1i(fp_nofarclip_loc, nofarclip);
        fp_last_nofarclip = nofarclip;
    }
    GLint usetex = (fp_bound_texture != 0 && fp_texture_enabled[0]) ? 1 : 0;
    if(!fp_uniforms_initialized) {
        if(fp_tex_loc >= 0) es3_functions.glUniform1i(fp_tex_loc, 0);
        fp_last_tex = 0;
    }
    // 有顶点色用顶点色，否则用当前色（glColor4f 状态）——固定管线语义
    GLint usecolor = fp_immediate_active ? 1 : (fp_client_color_active ? 1 : 0);
    if(!fp_uniforms_initialized || fp_last_usetex != usetex) {
        if(fp_usetex_loc >= 0) es3_functions.glUniform1i(fp_usetex_loc, usetex);
        fp_last_usetex = usetex;
    }
    if(!fp_uniforms_initialized || fp_last_usecolor != usecolor) {
        if(fp_usecolor_loc >= 0) es3_functions.glUniform1i(fp_usecolor_loc, usecolor);
        fp_last_usecolor = usecolor;
    }
    if(!fp_uniforms_initialized ||
       memcmp(fp_last_color, fp_current_color, sizeof(fp_last_color)) != 0) {
        if(fp_color_loc >= 0) es3_functions.glUniform4fv(fp_color_loc, 1, fp_current_color);
        memcpy(fp_last_color, fp_current_color, sizeof(fp_last_color));
    }
    GLint single = fp_bound_single_channel ? 1 : 0;
    if(!fp_uniforms_initialized || fp_last_single != single) {
        if(fp_single_loc >= 0) es3_functions.glUniform1i(fp_single_loc, single);
        fp_last_single = single;
    }
    GLint lighttint = fp_light_tint ? 1 : 0;
    if(!fp_uniforms_initialized || fp_last_lighttint != lighttint) {
        if(fp_lighttint_loc >= 0) es3_functions.glUniform1i(fp_lighttint_loc, lighttint);
        fp_last_lighttint = lighttint;
    }
    if(!fp_uniforms_initialized ||
       memcmp(fp_last_lightcolor, fp_texenv_state[1].color, sizeof(fp_last_lightcolor)) != 0) {
        if(fp_lightcolor_loc >= 0) es3_functions.glUniform4fv(fp_lightcolor_loc, 1, fp_texenv_state[1].color);
        memcpy(fp_last_lightcolor, fp_texenv_state[1].color, sizeof(fp_last_lightcolor));
    }
    // shader 里用 0..7 表示 GL_NEVER..GL_ALWAYS，不能直接传原始 GLenum
    // （例如 GL_GREATER=516），否则所有分支都匹配不上、alpha test 失效。
    GLint alpha_mode = 7;
    if(fp_alpha_test) {
        switch(fp_alpha_test_func) {
            case GL_NEVER:    alpha_mode = 0; break;
            case GL_LESS:     alpha_mode = 1; break;
            case GL_EQUAL:    alpha_mode = 2; break;
            case GL_LEQUAL:   alpha_mode = 3; break;
            case GL_GREATER:  alpha_mode = 4; break;
            case GL_NOTEQUAL: alpha_mode = 5; break;
            case GL_GEQUAL:   alpha_mode = 6; break;
            case GL_ALWAYS:   alpha_mode = 7; break;
            default:          alpha_mode = 7; break;
        }
    }
    if(!fp_uniforms_initialized || fp_last_alphafunc != alpha_mode) {
        if(fp_alphafunc_loc >= 0) es3_functions.glUniform1i(fp_alphafunc_loc, alpha_mode);
        fp_last_alphafunc = alpha_mode;
    }
    GLfloat alpha_ref = fp_alpha_test ? fp_alpha_ref : 0.0f;
    if(!fp_uniforms_initialized || fp_last_alpharef != alpha_ref) {
        if(fp_alpharef_loc >= 0) es3_functions.glUniform1f(fp_alpharef_loc, alpha_ref);
        fp_last_alpharef = alpha_ref;
    }
    // 昼夜亮度开关：0=关，1=顶点 UV1（方块），2=常量 UV（实体/掉落物），
    // 3=unit1 颜色调制纹理（Forge CloudRenderer 的 1x1 COLOR_TEX）。
    // fp_client_uv1_active 由 fp_prepare_client_arrays 按顶点数据实际布局
    // 设置；fp_lightmap_const_active 由 DL 回放（实体段）按最近方块亮度设置。
    // MathCode: 2026-08-11 掉落物闪烁根因修复——不再依赖 fp_texture_enabled[1]：
    // MC 桌面语义下 unit1（lightmap）的 GL_TEXTURE_2D 启用是持久状态，从不被
    // MC 主动管理（enable 只在 updateLightmap 一次；后续 disable 都发生在
    // unit0）。LTW 按活动单元记录 enable，GUI 段在 unit1 活动时误清
    // fp_texture_enabled[1]，导致掉落物/实体丢失 lightmap（夜晚全亮闪烁）。
    // 现在只要求 unit1 绑定有效纹理（lightmap 绑定后恒不换），
    // 是否启用由数据有效性（uv1act/const_active）决定。
    GLint uselightmap = 0;
    if(fp_client_uv1_active && fp_bound_texture1 != 0) {
        uselightmap = 1;
    } else if(fp_lightmap_const_active && fp_bound_texture1 != 0) {
        uselightmap = 2;
    } else if(fp_texture_enabled[1] && fp_bound_texture1 != 0 &&
              fp_bound_texture1_color_tex) {
        uselightmap = 3;
    }
    if(!fp_uniforms_initialized || fp_last_uselightmap != uselightmap) {
        if(fp_uselightmap_loc >= 0) es3_functions.glUniform1i(fp_uselightmap_loc, uselightmap);
        fp_last_uselightmap = uselightmap;
    }
    // 实体常量 lightmap UV（归一化 0-1）
    // MathCode 2026-10-04：恢复 uLightMapUV4 上传（DL 生物笔 usecolor=0 读它）；
    // 此前"vec2 驱动 bug"假说作废——图标黑真凶是 mc2f 污染（已由 GUI 镜像修复，
    // glGetUniform 读回证明上传链一直正常）。
    if(fp_lightmapuv_loc >= 0) {
        if(fp_lightmap_const_active) {
            if(!fp_uniforms_initialized || fp_last_lightmapuv_set != 1 ||
               memcmp(fp_last_lightmap_uv, fp_last_lightmap_uv_snap,
                      sizeof(fp_last_lightmap_uv)) != 0) {
                es3_functions.glUniform4f(fp_lightmapuv_loc,
                                          fp_last_lightmap_uv_snap[0],
                                          fp_last_lightmap_uv_snap[1], 0.0f, 0.0f);
                memcpy(fp_last_lightmap_uv, fp_last_lightmap_uv_snap,
                       sizeof(fp_last_lightmap_uv));
            }
            fp_last_lightmapuv_set = 1;
        } else {
            fp_last_lightmapuv_set = 0;
        }
    }
    // uLightMap 采样器固定绑定 unit1（lightmap 纹理所在单元），只需设一次。
    // MathCode 2026-10-04【uColor 携带通道】收紧：仅 usecolor=1 的 ITEM 图标笔
    // （有顶点色数组，fp_const_from_draw 标记）塞 lmuv 进 uColor.xy，uColor 空闲。
    // 无顶点色数组的笔（DL 生物、箭矢 POSITION_TEX）usecolor=0，uColor 就是片元色，
    // 绝不能塞，否则输出 (lmuv.x, lmuv.y, 0) 纯绿。它们统一走 uLightMapUV4 通道
    // （shader 按 uUseColor 分流选择来源）。
    if(uselightmap == 2 && fp_const_from_draw && usecolor == 1 && fp_color_loc >= 0) {
        GLfloat lm_color[4] = {
            fp_last_lightmap_uv_snap[0], fp_last_lightmap_uv_snap[1], 0.0f, 1.0f
        };
        if(!fp_uniforms_initialized ||
           memcmp(fp_last_color, lm_color, sizeof(fp_last_color)) != 0) {
            es3_functions.glUniform4f(fp_color_loc, lm_color[0], lm_color[1],
                                      lm_color[2], lm_color[3]);
            memcpy(fp_last_color, lm_color, sizeof(fp_last_color));
        }
    }
    // uLightMap 采样器固定绑定 unit1（lightmap 纹理所在单元），只需设一次。
    // 直接走 es3_functions 切换活动单元，避免 glActiveTexture 包装器
    // 触发批次冲刷；fp_active_texture 同步保持 CPU 跟踪一致。
    if(fp_lightmap_loc >= 0 && !fp_uniforms_initialized) {
        GLenum old_active = fp_active_texture;
        if(old_active != GL_TEXTURE1) {
            es3_functions.glActiveTexture(GL_TEXTURE1);
            fp_active_texture = GL_TEXTURE1;
        }
        es3_functions.glUniform1i(fp_lightmap_loc, 1);
        if(old_active != GL_TEXTURE1) {
            es3_functions.glActiveTexture(old_active);
            fp_active_texture = old_active;
        }
    }
    fp_uniforms_initialized = true;
#if LTW_ENABLE_PROBES
    // [TEX] v2：ITEM 绘制的最终 uniform 状态 + 未知纹理身份查询（见上文注释）
    if(fp_tex_probe_pending) {
        fp_tex_probe_pending = false;
        static int fin_cnt = 0;
        static int fin_state = -1;
        int fs = (fp_last_uselightmap << 16)
               ^ ((int)(fp_last_lightmap_uv[0] * 16.0f) << 8)
               ^ (int)(fp_last_lightmap_uv[1] * 16.0f)
               ^ (fp_last_usetex ? 0x100000 : 0)
               ^ ((fp_bound_texture & 0xff) << 22);
        if(fin_cnt < 300 || fs != fin_state) {
            fin_state = fs;
            fin_cnt++;
            LTW_ERROR_PRINTF("[TEX] fin usetex=%d usecolor=%d uselm=%d lmuv=[%.3f %.3f] "
                             "tex0=%u single=%d colact=%d tint=%d lcol=[%.2f %.2f %.2f %.2f] "
                             "uven=%d uvsize=%d uvtype=0x%x uvstride=%d",
                             fp_last_usetex, fp_last_usecolor, fp_last_uselightmap,
                             fp_last_lightmap_uv[0], fp_last_lightmap_uv[1],
                             fp_bound_texture, fp_bound_single_channel ? 1 : 0,
                             fp_client_color_active ? 1 : 0,
                             fp_light_tint ? 1 : 0,
                             fp_texenv_state[1].color[0], fp_texenv_state[1].color[1],
                             fp_texenv_state[1].color[2], fp_texenv_state[1].color[3],
                             fp_client_texcoord_enabled ? 1 : 0,
                             fp_client_texcoord_size, fp_client_texcoord_type,
                             fp_client_texcoord_stride);
            // 未知纹理 id（非已知 atlas/lightmap）一次性查身份：
            // 尺寸 + 内部格式。查询作用于当前活动单元的绑定，先确认。
            static uint32_t probed_ids[16];
            static int probed_n = 0;
            GLuint tid = fp_bound_texture;
            if(tid != 0 && tid != fp_bound_texture1) {
                bool known = false;
                for(int i = 0; i < probed_n; i++) known = known || (probed_ids[i] == tid);
                if(!known && probed_n < 16) {
                    probed_ids[probed_n++] = tid;
                    GLenum old_act = fp_active_texture;
                    if(old_act != GL_TEXTURE0) {
                        es3_functions.glActiveTexture(GL_TEXTURE0);
                        fp_active_texture = GL_TEXTURE0;
                    }
                    GLint bound_now = 0;
                    es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound_now);
                    if((GLuint)bound_now == tid) {
                        GLint w = 0, h = 0, ifmt = 0;
                        es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                                               GL_TEXTURE_WIDTH, &w);
                        es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                                               GL_TEXTURE_HEIGHT, &h);
                        es3_functions.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0,
                                                               GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
                        LTW_ERROR_PRINTF("[TEXID] id=%u %dx%d ifmt=0x%x",
                                         tid, w, h, ifmt);
                    }
                    if(old_act != GL_TEXTURE0) {
                        es3_functions.glActiveTexture(old_act);
                        fp_active_texture = old_act;
                    }
                }
            }
        }
        // MathCode 2026-10-03 [GLS] 驱动真值探针：CPU 跟踪全正常但视觉黑，
        // 查本笔 ITEM 绘制将真实使用的 blend/depth/纹理绑定状态。
        // flush 恢复 CPU 值 + MC GlStateManager 去重 → 任何 desync 永久化。
        // 重点：unit1 真实绑定 vs fp_bound_texture1（第 0 位缺口实锤点）。
        static int gls_cnt = 0;
        static int gls_state = -1;
        {
            GLint blend_en = 0, srgb = 0, drgb = 0, sa = 0, da = 0;
            GLint dfun = 0, dmask = 0, u0r = 0, u1r = 0, actr = 0;
            es3_functions.glGetIntegerv(GL_BLEND, &blend_en);
            es3_functions.glGetIntegerv(GL_BLEND_SRC_RGB, &srgb);
            es3_functions.glGetIntegerv(GL_BLEND_DST_RGB, &drgb);
            es3_functions.glGetIntegerv(GL_BLEND_SRC_ALPHA, &sa);
            es3_functions.glGetIntegerv(GL_BLEND_DST_ALPHA, &da);
            es3_functions.glGetIntegerv(GL_DEPTH_FUNC, &dfun);
            es3_functions.glGetBooleanv(GL_DEPTH_WRITEMASK, (GLboolean*)&dmask);
            es3_functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &actr);
            es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &u0r);
            GLenum old_act = (GLenum)actr;
            if(old_act != GL_TEXTURE1) {
                es3_functions.glActiveTexture(GL_TEXTURE1);
                fp_active_texture = GL_TEXTURE1;
            }
            es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &u1r);
            if(old_act != GL_TEXTURE1) {
                es3_functions.glActiveTexture(old_act);
                fp_active_texture = old_act;
            }
            int gs = (blend_en ? 1 : 0) | (srgb << 4) | (drgb << 12)
                   | ((dfun & 0xf) << 20) | ((dmask ? 1 : 0) << 24)
                   | ((u0r == (GLint)fp_bound_texture ? 0 : 1) << 25)
                   | ((u1r == (GLint)fp_bound_texture1 ? 0 : 1) << 26);
            if(gls_cnt < 400 || gs != gls_state) {
                gls_state = gs;
                gls_cnt++;
                LTW_ERROR_PRINTF("[GLS] blend=%d src=(0x%x 0x%x 0x%x 0x%x) dfun=0x%x "
                                 "dmask=%d act=0x%x u0real=%u(track %u%s) "
                                 "u1real=%u(track %u%s)",
                                 blend_en, srgb, drgb, sa, da, dfun, dmask, actr,
                                 (GLuint)u0r, fp_bound_texture,
                                 (u0r == (GLint)fp_bound_texture) ? "" : " MISMATCH",
                                 (GLuint)u1r, fp_bound_texture1,
                                 (u1r == (GLint)fp_bound_texture1) ? "" : " MISMATCH");
            }
        }
        // MathCode 2026-10-03 [UNI] 探针：截图证明图标是"极暗化"（形状保留、
        // widgets/玩家正常、仅 atlas 图标暗）= lightmap 暗系数乘法特征。
        // CPU 侧 fin 显示 lmuv=[15,15] 满亮已设，但 GL 端 uniform 实际值可能
        // 不是（location 失效/上传失败/缓存错）→ shader 采暗 texel(0,0)=0x0e。
        // 直接问 GL 本尊要 uniform 真值。
        {
            static int uni_cnt = 0;
            static int uni_state = -1;
            if(fp_program && fp_uselightmap_loc >= 0 && fp_lightmapuv_loc >= 0) {
                GLint r_uselm = 0, r_usetex = 0, r_usecolor = 0;
                GLfloat r_lmuv[4] = {0, 0, 0, 0}, r_col[4] = {0, 0, 0, 0};
                es3_functions.glGetUniformiv(fp_program, fp_uselightmap_loc, &r_uselm);
                es3_functions.glGetUniformfv(fp_program, fp_lightmapuv_loc, r_lmuv);
                if(fp_usetex_loc >= 0)
                    es3_functions.glGetUniformiv(fp_program, fp_usetex_loc, &r_usetex);
                if(fp_usecolor_loc >= 0)
                    es3_functions.glGetUniformiv(fp_program, fp_usecolor_loc, &r_usecolor);
                if(fp_color_loc >= 0)
                    es3_functions.glGetUniformfv(fp_program, fp_color_loc, r_col);
                int us = (r_uselm << 8)
                       ^ ((int)(r_lmuv[0] * 16.0f) << 16)
                       ^ ((int)(r_lmuv[1] * 16.0f) << 20)
                       ^ ((r_usetex ? 1 : 0) << 24)
                       ^ ((r_usecolor ? 1 : 0) << 25)
                       ^ ((int)(r_col[0] * 255.0f) << 26);
                if(uni_cnt < 200 || us != uni_state) {
                    uni_state = us;
                    uni_cnt++;
                    LTW_ERROR_PRINTF("[UNI] GL真值 uselm=%d(CPU %d) lmuv=[%.3f %.3f]"
                                     "(CPU [%.3f %.3f]) usetex=%d usecolor=%d "
                                     "uColor=[%.2f %.2f %.2f %.2f]",
                                     r_uselm, fp_last_uselightmap,
                                     r_lmuv[0], r_lmuv[1],
                                     fp_last_lightmap_uv[0], fp_last_lightmap_uv[1],
                                     r_usetex, r_usecolor,
                                     r_col[0], r_col[1], r_col[2], r_col[3]);
                }
            }
        }
    }
#endif
}

// ---- F3 背景矩形批处理（阶段 B）----
// F3 背景矩形固定颜色 -1873784752 = 0x90505050（ARGB）
static bool fp_rect_color_is_f3(const GLfloat* c) {
    if(!c) return false;
    const GLfloat rgb = 80.0f / 255.0f;
    const GLfloat alpha = 144.0f / 255.0f;
    return fabsf(c[0] - rgb) < 1.0e-4f &&
           fabsf(c[1] - rgb) < 1.0e-4f &&
           fabsf(c[2] - rgb) < 1.0e-4f &&
           fabsf(c[3] - alpha) < 1.0e-4f;
}

static void fp_rect_capture_state(const GLfloat* mvp) {
    memcpy(fp_rect_mvp, mvp, sizeof(fp_rect_mvp));
    fp_rect_alpha_test = fp_alpha_test;
    fp_rect_alpha_func = fp_alpha_test_func;
    fp_rect_alpha_ref = fp_alpha_ref;
    fp_rect_light_tint = fp_light_tint;
    memcpy(fp_rect_light_color, fp_texenv_state[1].color, sizeof(fp_rect_light_color));
    fp_rect_blend_enabled = fp_blend_enabled;
    fp_rect_blend_sfactor_rgb = fp_blend_sfactor_rgb;
    fp_rect_blend_dfactor_rgb = fp_blend_dfactor_rgb;
    fp_rect_blend_sfactor_alpha = fp_blend_sfactor_alpha;
    fp_rect_blend_dfactor_alpha = fp_blend_dfactor_alpha;
}

static bool fp_rect_state_matches(const GLfloat* mvp) {
    return memcmp(fp_rect_mvp, mvp, sizeof(fp_rect_mvp)) == 0 &&
           fp_rect_alpha_test == fp_alpha_test &&
           fp_rect_alpha_func == fp_alpha_test_func &&
           fp_rect_alpha_ref == fp_alpha_ref &&
           fp_rect_light_tint == fp_light_tint &&
           memcmp(fp_rect_light_color, fp_texenv_state[1].color,
                  sizeof(fp_rect_light_color)) == 0 &&
           fp_rect_blend_enabled == fp_blend_enabled &&
           fp_rect_blend_sfactor_rgb == fp_blend_sfactor_rgb &&
           fp_rect_blend_dfactor_rgb == fp_blend_dfactor_rgb &&
           fp_rect_blend_sfactor_alpha == fp_blend_sfactor_alpha &&
           fp_rect_blend_dfactor_alpha == fp_blend_dfactor_alpha;
}

static void fp_rect_write_vertex(GLfloat* dst, const uint8_t* pos, const GLfloat* color) {
    GLfloat x = 0.0f, y = 0.0f, z = 0.0f;
    memcpy(&x, pos, sizeof(x));
    memcpy(&y, pos + sizeof(x), sizeof(y));
    memcpy(&z, pos + 2 * sizeof(x), sizeof(z));
    dst[0] = x;
    dst[1] = y;
    dst[2] = z;
    dst[3] = color[0];
    dst[4] = color[1];
    dst[5] = color[2];
    dst[6] = color[3];
    dst[7] = 0.0f;
    dst[8] = 0.0f;
    dst[9] = 0.0f;
    dst[10] = 0.0f;
    dst[11] = 1.0f;
}

// 提交排队的 F3 矩形。使用独立 CPU 缓冲，不触碰正在积攒的即时模式文字顶点；
// 绘制时套用录制时快照（MVP/alpha/blend/light tint），结束后完整恢复调用前状态。
static void fp_flush_rect_batch(void) {
    if(fp_rect_vertex_count <= 0) return;
    if(!current_context) { fp_rect_vertex_count = 0; return; }
    fp_ensure_program();
    if(!fp_program) { fp_rect_vertex_count = 0; return; }

    // 保存固定管线 CPU 状态
    bool saved_tex_enabled = fp_texture_enabled[0];
    bool saved_light_tint = fp_light_tint;
    GLfloat saved_light_color[4];
    memcpy(saved_light_color, fp_texenv_state[1].color, sizeof(saved_light_color));
    bool saved_alpha_test = fp_alpha_test;
    GLenum saved_alpha_func = fp_alpha_test_func;
    GLfloat saved_alpha_ref = fp_alpha_ref;
    GLfloat saved_color[4];
    memcpy(saved_color, fp_current_color, sizeof(saved_color));
    bool saved_immediate_active = fp_immediate_active;
    bool saved_client_uv1 = fp_client_uv1_active;
    bool saved_lm_const = fp_lightmap_const_active;
    bool saved_gui_shading = fp_gui_item_shading_active;
    bool saved_lighting_enabled = fp_lighting_enabled;
    bool saved_nofarclip = fp_draw_nofarclip;
    bool saved_client_color_active = fp_client_color_active;
    GLfloat saved_proj[FP_MATRIX_SIZE];
    GLfloat saved_model[FP_MATRIX_SIZE];
    memcpy(saved_proj,
           fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
           sizeof(saved_proj));
    memcpy(saved_model,
           fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           sizeof(saved_model));

    // 保存 GL 侧状态（VAO/ABO/program/blend）
    GLint old_vao = (GLint)fp_bound_vao;
    GLint old_array_buffer = (GLint)current_context->bound_buffers[0];
    GLint old_program = (GLint)current_context->program;
    bool saved_blend_enabled = fp_blend_enabled;
    GLenum saved_bs_rgb = fp_blend_sfactor_rgb;
    GLenum saved_bd_rgb = fp_blend_dfactor_rgb;
    GLenum saved_bs_alpha = fp_blend_sfactor_alpha;
    GLenum saved_bd_alpha = fp_blend_dfactor_alpha;

    glBindBuffer(GL_ARRAY_BUFFER, fp_vbo);
    es3_functions.glBufferData(GL_ARRAY_BUFFER,
                               (GLsizeiptr)fp_rect_vertex_count * FP_VERTEX_BYTES,
                               fp_rect_vertices, GL_STREAM_DRAW);

    // 套用矩形批次快照
    fp_texture_enabled[0] = false;
    fp_light_tint = fp_rect_light_tint;
    memcpy(fp_texenv_state[1].color, fp_rect_light_color, sizeof(fp_rect_light_color));
    fp_alpha_test = fp_rect_alpha_test;
    fp_alpha_test_func = fp_rect_alpha_func;
    fp_alpha_ref = fp_rect_alpha_ref;
    fp_immediate_active = true; // 强制 uUseColor=1，使用逐顶点颜色
    fp_client_uv1_active = false;
    fp_lightmap_const_active = false;
    fp_gui_item_shading_active = false;
    fp_lighting_enabled = false; // F3 背景矩形保持固定管线无光照行为
    fp_draw_nofarclip = false;
    fp_client_color_active = false;
    fp_mat_identity(fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]]);
    memcpy(fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           fp_rect_mvp, sizeof(fp_rect_mvp));

    fp_gl_bind_vao(fp_vao);
    fp_raw_use_program(fp_program);
    if(current_context) current_context->program = fp_program;
    fp_set_default_uniforms();
    es3_functions.glEnableVertexAttribArray(FP_ATTR_POS);
    es3_functions.glEnableVertexAttribArray(FP_ATTR_COLOR);
    es3_functions.glEnableVertexAttribArray(FP_ATTR_UV);
    es3_functions.glDisableVertexAttribArray(FP_ATTR_UV1);
    es3_functions.glEnableVertexAttribArray(FP_ATTR_NORMAL);
    es3_functions.glVertexAttribPointer(FP_ATTR_POS, 3, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES, NULL);
    es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, 4, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                        (const void*)(3 * sizeof(GLfloat)));
    es3_functions.glVertexAttribPointer(FP_ATTR_UV, 2, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                        (const void*)(7 * sizeof(GLfloat)));
    es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3, GL_FLOAT, GL_FALSE, FP_VERTEX_BYTES,
                                        (const void*)(9 * sizeof(GLfloat)));
    fp_invalidate_attr_cache();

    if(fp_rect_blend_enabled) es3_functions.glEnable(GL_BLEND);
    else es3_functions.glDisable(GL_BLEND);
    es3_functions.glBlendFuncSeparate(fp_rect_blend_sfactor_rgb,
                                      fp_rect_blend_dfactor_rgb,
                                      fp_rect_blend_sfactor_alpha,
                                      fp_rect_blend_dfactor_alpha);
    es3_functions.glDrawArrays(GL_TRIANGLES, 0, fp_rect_vertex_count);

    // 恢复 GL 状态
    if(saved_blend_enabled) es3_functions.glEnable(GL_BLEND);
    else es3_functions.glDisable(GL_BLEND);
    es3_functions.glBlendFuncSeparate(saved_bs_rgb, saved_bd_rgb,
                                      saved_bs_alpha, saved_bd_alpha);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_array_buffer);
    fp_gl_bind_vao((GLuint)old_vao);
    dl_current_vao = (GLuint)old_vao;
    if(old_program == 0) {
        if(current_context) current_context->program = 0;
    } else if(old_program != (GLint)fp_program) {
        fp_raw_use_program((GLuint)old_program);
        if(current_context) current_context->program = (GLuint)old_program;
    }

    // 恢复固定管线 CPU 状态
    fp_texture_enabled[0] = saved_tex_enabled;
    fp_light_tint = saved_light_tint;
    memcpy(fp_texenv_state[1].color, saved_light_color, sizeof(saved_light_color));
    fp_alpha_test = saved_alpha_test;
    fp_alpha_test_func = saved_alpha_func;
    fp_alpha_ref = saved_alpha_ref;
    memcpy(fp_current_color, saved_color, sizeof(saved_color));
    fp_immediate_active = saved_immediate_active;
    fp_client_uv1_active = saved_client_uv1;
    fp_lightmap_const_active = saved_lm_const;
    fp_gui_item_shading_active = saved_gui_shading;
    fp_lighting_enabled = saved_lighting_enabled;
    fp_lighting_dirty();
    fp_draw_nofarclip = saved_nofarclip;
    fp_client_color_active = saved_client_color_active;
    memcpy(fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
           saved_proj, sizeof(saved_proj));
    memcpy(fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]],
           saved_model, sizeof(saved_model));
    if(dl_replay_active) dl_replay_dirty = true;
    fp_rect_vertex_count = 0;
}

// 尝试把一次 F3 背景矩形绘制加入 CPU 批次。返回 true 表示已接管本次绘制；
// 返回 false 表示调用方应走原绘制路径（若已有排队矩形会先冲刷，保持顺序）。
bool fp_try_queue_gui_rect(GLenum mode, GLint first, GLsizei count) {
    if(!current_context) return false;

    bool eligible = false;
    const uint8_t* src = NULL;
    size_t stride = 0;
    int src_kind = 0; // 1=CPU client array, 2=VBO upload cache
    if(mode == GL_QUADS && first == 0 && count == 4 &&
       current_context->program == 0 &&
       !dl_replay_active && !dl_is_compiling() &&
       fp_is_orthographic_projection() &&
       !fp_texture_enabled[0] &&
       fp_client_vertex_enabled && fp_client_vertex_size == 3 &&
       fp_client_vertex_type == GL_FLOAT &&
       !fp_client_color_enabled &&
       !fp_client_texcoord1_touched &&
       fp_blend_enabled &&
       fp_blend_sfactor_rgb == GL_SRC_ALPHA &&
       fp_blend_dfactor_rgb == GL_ONE_MINUS_SRC_ALPHA &&
       fp_blend_sfactor_alpha == GL_ONE &&
       fp_blend_dfactor_alpha == GL_ZERO &&
       fp_rect_color_is_f3(fp_current_color)) {
        size_t vsize = fp_client_vertex_stride ? (size_t)fp_client_vertex_stride : 12;
        if(vsize == 12) {
            if(fp_client_vertex_abo == 0) {
                if(fp_client_vertex_ptr) {
                    src = (const uint8_t*)fp_client_vertex_ptr + (size_t)first * vsize;
                    stride = vsize;
                    src_kind = 1;
                }
            } else if(fp_vbo_upload_cache.abo == (GLuint)fp_client_vertex_abo &&
                      fp_vbo_upload_cache.data) {
                intptr_t buf_off = (intptr_t)fp_client_vertex_ptr +
                                   (intptr_t)((size_t)first * vsize);
                if(buf_off >= fp_vbo_upload_cache.offset) {
                    size_t rel = (size_t)(buf_off - fp_vbo_upload_cache.offset);
                    size_t need = (size_t)(count - 1) * vsize + 12;
                    if(rel <= (size_t)fp_vbo_upload_cache.size &&
                       need <= (size_t)fp_vbo_upload_cache.size - rel) {
                        src = (const uint8_t*)fp_vbo_upload_cache.data + rel;
                        stride = vsize;
                        src_kind = 2;
                    }
                }
            }
        }
        if(src) eligible = true;
    }

    if(!eligible) {
#if LTW_ENABLE_PROBES
        // 诊断：F3 底色矩形若没命中（例如格式/状态变化），打一次日志便于排查。
        static bool diag_reject = false;
        if(!diag_reject && mode == GL_QUADS && first == 0 && count == 4 &&
           fp_rect_color_is_f3(fp_current_color)) {
            diag_reject = true;
            LTW_ERROR_PRINTF("[RECT] reject prog=%u replay=%d comp=%d ortho=%d tex=%d "
                             "ven=%d vsize=%d vtype=0x%x vstride=%d colen=%d uv1t=%d "
                             "blend=%d bf=0x%x/0x%x/0x%x/0x%x abo=%d src=%p",
                             current_context->program, dl_replay_active ? 1 : 0,
                             dl_is_compiling() ? 1 : 0,
                             fp_is_orthographic_projection() ? 1 : 0,
                             fp_texture_enabled[0] ? 1 : 0,
                             fp_client_vertex_enabled ? 1 : 0, fp_client_vertex_size,
                             (unsigned)fp_client_vertex_type, fp_client_vertex_stride,
                             fp_client_color_enabled ? 1 : 0,
                             fp_client_texcoord1_touched ? 1 : 0,
                             fp_blend_enabled ? 1 : 0,
                             (unsigned)fp_blend_sfactor_rgb,
                             (unsigned)fp_blend_dfactor_rgb,
                             (unsigned)fp_blend_sfactor_alpha,
                             (unsigned)fp_blend_dfactor_alpha,
                             fp_client_vertex_abo, fp_client_vertex_ptr);
        }
#endif
        if(fp_rect_vertex_count > 0) fp_flush_immediate_batch();
        return false;
    }

    GLfloat mvp[FP_MATRIX_SIZE];
    fp_mat_mul(mvp,
               fp_matrix_stack[FP_MATRIX_PROJECTION][fp_matrix_top[FP_MATRIX_PROJECTION]],
               fp_matrix_stack[FP_MATRIX_MODELVIEW][fp_matrix_top[FP_MATRIX_MODELVIEW]]);

    if(fp_rect_vertex_count > 0 && !fp_rect_state_matches(mvp))
        fp_flush_rect_batch();
    if(fp_rect_vertex_count > 0 && fp_rect_vertex_count + 6 > FP_MAX_VERTICES)
        fp_flush_rect_batch();
    if(fp_rect_vertex_count == 0)
        fp_rect_capture_state(mvp);

    if(fp_rect_vertex_count + 6 > fp_rect_vertex_cap) {
        GLsizei newcap = fp_rect_vertex_cap ? fp_rect_vertex_cap * 2 : 256;
        if(newcap < fp_rect_vertex_count + 6) newcap = fp_rect_vertex_count + 6;
        if(newcap > FP_MAX_VERTICES) newcap = FP_MAX_VERTICES;
        GLfloat* nb = (GLfloat*)realloc(fp_rect_vertices,
                                        (size_t)newcap * FP_VERTEX_BYTES);
        if(!nb) {
            if(fp_rect_vertex_count > 0) fp_flush_rect_batch();
            return false;
        }
        fp_rect_vertices = nb;
        fp_rect_vertex_cap = newcap;
    }

#if LTW_ENABLE_PROBES
    static bool diag_hit = false;
    if(!diag_hit) {
        diag_hit = true;
        LTW_ERROR_PRINTF("[RECT] queue src=%s stride=%d abo=%d",
                         src_kind == 1 ? "cpu" : "vbo", (int)stride,
                         fp_client_vertex_abo);
    }
#endif

    const uint8_t* v0 = src;
    const uint8_t* v1 = src + stride;
    const uint8_t* v2 = src + 2 * stride;
    const uint8_t* v3 = src + 3 * stride;
    GLfloat* out = fp_rect_vertices + (size_t)fp_rect_vertex_count * FP_STRIDE;
    fp_rect_write_vertex(out + 0 * FP_STRIDE, v0, fp_current_color);
    fp_rect_write_vertex(out + 1 * FP_STRIDE, v1, fp_current_color);
    fp_rect_write_vertex(out + 2 * FP_STRIDE, v2, fp_current_color);
    fp_rect_write_vertex(out + 3 * FP_STRIDE, v0, fp_current_color);
    fp_rect_write_vertex(out + 4 * FP_STRIDE, v2, fp_current_color);
    fp_rect_write_vertex(out + 5 * FP_STRIDE, v3, fp_current_color);
    fp_rect_vertex_count += 6;
    return true;
}

// 绑定默认 program。返回 true 表示成功（调用方须配对调用 fp_unbind_default_program）。
// 若应用通过固定管线 API（glVertexPointer 等）提供了客户端数组/VBO 偏移，
// 这里把它们设置成 attribute；否则用即时模式缓冲/默认值。
bool fp_bind_default_program(void) {
    fp_ensure_program();
    if(!fp_program) return false;
    // unit0 绑定由 glBindTexture 包装器 CPU 维护；只有缓存失效（上下文重建、
    // 防御性入口）才向驱动查询，避免每个 draw 2 次同步 glGetIntegerv。
    if(!fp_bound_texture_valid) fp_refresh_bound_texture();
    fp_raw_use_program(fp_program);
    if(current_context) current_context->program = fp_program;
    // uniforms 由紧随其后的 fp_prepare_client_arrays() 在 attribute 状态确定后
    // 统一设置（uUseColor 依赖颜色数组启用情况），这里不再重复设置一遍。

    // 使用私有 VAO，避免污染应用绑定的 VAO 的 attribute 状态
    fp_saved_vao = fp_bound_vao;
    if(fp_vao) fp_gl_bind_vao(fp_vao);
    fp_vao_active = (fp_vao != 0);
    return true;
}

// GLES 类型字节数
static size_t fp_type_bytes(GLenum type) {
    switch(type) {
        case GL_FLOAT: return 4;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        case GL_BYTE:
        case GL_UNSIGNED_BYTE: return 1;
        case GL_INT:
        case GL_UNSIGNED_INT: return 4;
        case GL_DOUBLE: return 8;
        default: return 4;
    }
}

// 客户端法线数组类型 -> GLES vertexAttribPointer 类型/normalized。
static bool fp_normal_gl_type(GLenum type, GLboolean* normalized, size_t* bytes) {
    switch(type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:
            *normalized = GL_TRUE;
            *bytes = 1;
            return true;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT:
            *normalized = GL_TRUE;
            *bytes = 2;
            return true;
        case GL_INT:
        case GL_UNSIGNED_INT:
            *normalized = GL_TRUE;
            *bytes = 4;
            return true;
        case GL_FLOAT:
            *normalized = GL_FALSE;
            *bytes = 4;
            return true;
        default:
            return false;
    }
}

// 把客户端交错数组上传到单个 VBO，并按各数组指针相对顶点指针的偏移
// 设置 attribute（MC 1.12 的 Tessellator 用交错布局：stride 内依次是
// 位置+纹理+颜色，glColorPointer/glTexCoordPointer 的指针指向块内偏移）。
static bool fp_upload_client_arrays(GLsizei count, bool uv1_touched) {
    if(!fp_client_vertex_enabled || fp_client_vertex_size <= 0 || !fp_client_vertex_ptr) return false;
    // ABO 绑定由 glBindBuffer 包装器（含内部绑定）统一维护，无需驱动查询
    GLint old_abo = current_context ? (GLint)current_context->bound_buffers[0] : 0;

    size_t tsize = fp_type_bytes(fp_client_vertex_type);
    size_t vsize = fp_client_vertex_stride ? (size_t)fp_client_vertex_stride
                                           : (size_t)fp_client_vertex_size * tsize;
    if(vsize == 0 || (size_t)count > (size_t)FP_MAX_VERTICES) return false;

    // 一次上传整个交错数组
    glBindBuffer(GL_ARRAY_BUFFER, fp_vbo);
    es3_functions.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vsize * count,
                               fp_client_vertex_ptr, GL_STREAM_DRAW);

#if LTW_ENABLE_PROBES
    // MathCode: 云黑闪终极诊断——小quad(count<=4)全量dump首顶点原始布局
    // 安全前提：本函数仅 vertex_abo==0（CPU 指针）时被调用；color/uv1 指针
    // 可能是 VBO 偏移残留（F5 崩溃教训），只解引用确认是 CPU 地址的字段。
    if(ltw_lightmap_trace && count <= 4) {
        const uint8_t* vp = (const uint8_t*)fp_client_vertex_ptr;
        ptrdiff_t coloff = (fp_client_color_active && fp_client_color_ptr &&
                            fp_client_color_abo == 0)
                               ? (intptr_t)fp_client_color_ptr - (intptr_t)vp : -1;
        // MathCode 2026-10-04：补 UV dump——箱 tab 图标"上黑下亮"已排除
        // lightmap（fin 满亮），嫌疑收敛到纹理 UV/覆盖层；上顶点 vs 下顶点
        // 的 UV 值对比可定位（首顶点 = 上左，第 3 顶点含下右）。
        float u0d = 0.f, v0d = 0.f, u2d = 0.f, v2d = 0.f;
        ptrdiff_t texoff = (fp_client_texcoord_ptr && fp_client_texcoord_abo == 0)
                               ? (intptr_t)fp_client_texcoord_ptr - (intptr_t)vp : -1;
        if(texoff >= 0 && fp_client_texcoord_type == GL_FLOAT) {
            u0d = *(const float*)(vp + texoff);
            v0d = *(const float*)(vp + texoff + 4);
            u2d = *(const float*)(vp + texoff + 2 * fp_client_vertex_stride);
            v2d = *(const float*)(vp + texoff + 2 * fp_client_vertex_stride + 4);
        }
        LTW_ERROR_PRINTF("[LMT] vdump vsize=%d pos=[%.1f %.1f %.1f] color=[%02x%02x%02x%02x] "
                         "colen=%d coloff=%ld uv0=[%.4f %.4f] uv2=[%.4f %.4f]",
                         (int)vsize,
                         *(const float*)(vp), *(const float*)(vp+4), *(const float*)(vp+8),
                         coloff >= 0 ? ((const uint8_t*)fp_client_color_ptr)[0] : 0xAA,
                         coloff >= 0 ? ((const uint8_t*)fp_client_color_ptr)[1] : 0xBB,
                         coloff >= 0 ? ((const uint8_t*)fp_client_color_ptr)[2] : 0xCC,
                         coloff >= 0 ? ((const uint8_t*)fp_client_color_ptr)[3] : 0xDD,
                         fp_client_color_active ? 1 : 0,
                         (long)coloff,
                         u0d, v0d, u2d, v2d);
    }
#endif

    // 位置 attribute：offset 0
    {
        fp_attr_enable(FP_ATTR_POS);
        es3_functions.glVertexAttribPointer(FP_ATTR_POS, fp_client_vertex_size, fp_client_vertex_type,
                                            GL_FALSE, fp_client_vertex_stride, NULL);

        // 纹理 attribute：偏移 = texcoord 指针 - 顶点指针（交错布局内）
        if(fp_client_texcoord_enabled && fp_client_texcoord_size > 0 && fp_client_texcoord_ptr) {
            ptrdiff_t off = (intptr_t)fp_client_texcoord_ptr - (intptr_t)fp_client_vertex_ptr;
            if(off >= 0 && (size_t)off < vsize) {
                fp_attr_enable(FP_ATTR_UV);
                es3_functions.glVertexAttribPointer(FP_ATTR_UV, fp_client_texcoord_size, fp_client_texcoord_type,
                                                    GL_FALSE, fp_client_vertex_stride, (const void*)off);
            } else {
                fp_attr_disable(FP_ATTR_UV);
            }
        } else {
            fp_attr_disable(FP_ATTR_UV);
        }
        // 颜色 attribute：偏移 = color 指针 - 顶点指针
        fp_client_color_active = (fp_client_color_enabled && fp_client_color_size > 0 && fp_client_color_ptr);
        if(fp_client_color_active) {
            ptrdiff_t off = (intptr_t)fp_client_color_ptr - (intptr_t)fp_client_vertex_ptr;
            if(off >= 0 && (size_t)off < vsize) {
                fp_attr_enable(FP_ATTR_COLOR);
                es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, fp_client_color_size, fp_client_color_type,
                                                    GL_TRUE, fp_client_vertex_stride, (const void*)off);
            } else {
                fp_client_color_active = false;
                fp_attr_disable(FP_ATTR_COLOR);
            }
        } else {
            fp_attr_disable(FP_ATTR_COLOR);
        }
        fp_attr_disable(FP_ATTR_NORMAL);
        // 法线布局：GUI 物品光照沿用 ITEM 28B / OLDMODEL 24B（GL_BYTE 交错）；
        // 通用固定管线光照支持任意常见法线类型，与顶点同 stride 交错时直接
        // 复用顶点 VBO，独立法线数组上传到 fp_vbo_normal。
        bool normal_bound = false;
        if((fp_gui_item_shading_active || fp_lighting_enabled) &&
           fp_client_normal_enabled &&
           (fp_client_normal_ptr || fp_client_normal_abo != 0)) {
            GLboolean normal_norm = GL_FALSE;
            size_t normal_bytes = 0;
            if(fp_normal_gl_type(fp_client_normal_type, &normal_norm, &normal_bytes)) {
                if(fp_gui_item_shading_active) {
                    if(fp_client_normal_abo == 0 && fp_client_vertex_ptr &&
                       fp_client_normal_type == GL_BYTE &&
                       fp_client_normal_stride == fp_client_vertex_stride) {
                        ptrdiff_t normal_off = (intptr_t)fp_client_normal_ptr -
                                               (intptr_t)fp_client_vertex_ptr;
                        size_t normal_stride = fp_client_normal_stride
                                                   ? (size_t)fp_client_normal_stride : vsize;
                        if(normal_off >= 0 && normal_stride <= vsize &&
                           (size_t)normal_off + 3 <= normal_stride) {
                            fp_attr_enable(FP_ATTR_NORMAL);
                            es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3, GL_BYTE, GL_TRUE,
                                                                fp_client_normal_stride,
                                                                (const void*)(intptr_t)normal_off);
                            normal_bound = true;
                        }
                    }
                } else if(fp_client_normal_abo == 0) {
                    size_t eff_nstride = fp_client_normal_stride
                                             ? (size_t)fp_client_normal_stride
                                             : 3 * normal_bytes;
                    size_t eff_vstride = fp_client_vertex_stride
                                             ? (size_t)fp_client_vertex_stride : vsize;
                    ptrdiff_t normal_off = (intptr_t)fp_client_normal_ptr -
                                           (intptr_t)fp_client_vertex_ptr;
                    bool interleaved = (eff_nstride == eff_vstride) &&
                                       normal_off >= 0 &&
                                       (size_t)normal_off + 3 * normal_bytes <= vsize;
                    if(interleaved) {
                        fp_attr_enable(FP_ATTR_NORMAL);
                        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3,
                                                            fp_client_normal_type, normal_norm,
                                                            fp_client_normal_stride,
                                                            (const void*)(intptr_t)normal_off);
                        normal_bound = true;
                    } else if(fp_vbo_normal != 0 && count > 0 && eff_nstride >= 3 * normal_bytes) {
                        size_t normal_total = eff_nstride * (size_t)count;
                        if(normal_total / (size_t)count == eff_nstride) {
                            glBindBuffer(GL_ARRAY_BUFFER, fp_vbo_normal);
                            es3_functions.glBufferData(GL_ARRAY_BUFFER,
                                                       (GLsizeiptr)normal_total,
                                                       fp_client_normal_ptr, GL_STREAM_DRAW);
                            fp_attr_enable(FP_ATTR_NORMAL);
                            es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3,
                                                                fp_client_normal_type, normal_norm,
                                                                fp_client_normal_stride, NULL);
                            normal_bound = true;
                            glBindBuffer(GL_ARRAY_BUFFER, fp_vbo);
                        }
                    }
                } else {
                    // 顶点数据来自 CPU 指针、法线数组来自独立 VBO：GLES 允许
                    // 不同 attribute 绑定不同 buffer，直接按法线 ABO 绑定。
                    size_t eff_nstride = fp_client_normal_stride
                                             ? (size_t)fp_client_normal_stride
                                             : 3 * normal_bytes;
                    ptrdiff_t normal_off = (intptr_t)fp_client_normal_ptr;
                    if(eff_nstride >= 3 * normal_bytes && normal_off >= 0 &&
                       (fp_client_normal_stride == 0 ||
                        (size_t)normal_off + 3 * normal_bytes <= eff_nstride)) {
                        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)fp_client_normal_abo);
                        fp_attr_enable(FP_ATTR_NORMAL);
                        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3,
                                                            fp_client_normal_type, normal_norm,
                                                            fp_client_normal_stride,
                                                            fp_client_normal_ptr);
                        normal_bound = true;
                        glBindBuffer(GL_ARRAY_BUFFER, fp_vbo);
                    }
                }
            }
        }
        if(!normal_bound && (fp_gui_item_shading_active || fp_lighting_enabled)) {
            es3_functions.glVertexAttrib3f(FP_ATTR_NORMAL,
                                           fp_current_normal[0],
                                           fp_current_normal[1],
                                           fp_current_normal[2]);
        }
        // unit1（光照贴图）坐标 attribute：偏移 = 指针差（交错缓冲内）。
        // 只有本次绘制 MC 真实调用过 glTexCoordPointer(unit1)（uv1_touched）
        // 且指针为 CPU 地址、落在上传的交错数据内才启用。旧代码因云/天气
        // quad 的残留指针污染而把 CPU 路径 unit1 一律禁用，导致同样走 CPU
        // 路径的粒子（PARTICLE_POSITION_TEX_COLOR_LMAP，stride 28，UV1@24）
        // 丢失顶点 lightmap → 夜间破坏方块粒子全亮像曝光。touched 门控已经
        // 能拦住无 lightmap 格式的残留指针（云 tch=0），真实 BLOCK/粒子
        // 格式则拿到逐顶点光照。
        // 快照逻辑保留（mc2f 优先，chunk 首顶点快照兜底）。
        // MathCode: CPU 路径的 UV1 快照只信 unit1 指针同为 CPU 地址
        // （abo==0）的情况，VBO 偏移残留不解引用（F5 崩溃防御）。
        // MathCode 2026-09-28 手持/掉落物亮度根因修复——快照必须同时满足
        // uv1_touched（本次绘制 MC 真实调用过 glTexCoordPointer(unit1)）。
        // 1.12.2 中 ITEM 格式（DefaultVertexFormats.ITEM =
        //    POS,COL,TEX_2F,NORMAL_3B,PADDING_1B）没有 index-1 UV，MC 的
        //    WorldVertexBufferUploader 绝不会为它设 unit1 指针；但 LTW 的
        //    fp_client_texcoord1_ptr 会残留上一次 BLOCK 绘制的 CPU 地址，
        //    旧代码无视 touched 直接解引用 offset24（= ITEM 的法线字节）
        //    写进快照 → 手持/掉落物常量 lightmap 被污染成亮值（实锤 lg32：
        //    tch=0 的 count=92 绘制产 v0=129/224/240 污染快照）。
        //    touched 为假时跳过，杜绝残留指针污染。
        {
            const uint8_t* p = (const uint8_t*)fp_client_texcoord1_ptr;
            ptrdiff_t uv1snapoff = (p && fp_client_vertex_ptr)
                                      ? ((const uint8_t*)p - (const uint8_t*)fp_client_vertex_ptr)
                                      : -1;
            if(uv1_touched && p && fp_client_vertex_ptr &&
               fp_client_texcoord1_type == GL_SHORT && fp_client_texcoord1_size >= 2 &&
               fp_client_texcoord1_abo == 0 && fp_client_vertex_abo == 0 &&
               uv1snapoff >= 0 && (size_t)uv1snapoff + 4 <= vsize) {
                int16_t u0 = *(const int16_t*)p;
                int16_t v0 = *(const int16_t*)(p + 2);
#if LTW_ENABLE_PROBES
                if(ltw_lightmap_trace) {
                    LTW_ERROR_PRINTF("[LMT] t1uv u0=%d v0=%d", u0, v0);
                }
#endif
                if(u0 >= 0 && u0 <= 255 && v0 >= 0 && v0 <= 255) {
                    fp_last_lightmap_uv_snap[0] = (GLfloat)u0 / 16.0f;
                    fp_last_lightmap_uv_snap[1] = (GLfloat)v0 / 16.0f;
                    fp_last_lightmap_uv_valid = true;
                }
#if LTW_ENABLE_PROBES
            } else if(ltw_lightmap_trace && !uv1_touched && fp_client_texcoord1_abo == 0) {
                // 残留 CPU 指针（非本次设置）——诊断：确认污染被拦截
                static int t1stale_cnt = 0;
                if(t1stale_cnt++ < 20)
                    LTW_ERROR_PRINTF("[LMT] t1stale (uv1_touched=0, snapshot skipped)");
#endif
            }
        }
        fp_attr_disable(FP_ATTR_UV1);
        fp_client_uv1_active = false;
        if(uv1_touched && fp_client_texcoord1_ptr &&
           (fp_client_texcoord1_type == GL_SHORT ||
            fp_client_texcoord1_type == GL_UNSIGNED_SHORT) &&
           fp_client_texcoord1_size >= 2 &&
           fp_client_texcoord1_abo == 0 &&
           (fp_client_texcoord1_stride == 0 ||
            fp_client_texcoord1_stride == fp_client_vertex_stride)) {
            ptrdiff_t uv1off = (intptr_t)fp_client_texcoord1_ptr -
                               (intptr_t)fp_client_vertex_ptr;
            size_t uv1bytes = (size_t)fp_client_texcoord1_size * sizeof(uint16_t);
            if(uv1off >= 0 && (size_t)uv1off + uv1bytes <= vsize) {
                GLsizei uv1stride = fp_client_vertex_stride
                                        ? fp_client_vertex_stride : (GLsizei)vsize;
                fp_attr_enable(FP_ATTR_UV1);
                es3_functions.glVertexAttribPointer(FP_ATTR_UV1,
                                                    fp_client_texcoord1_size,
                                                    fp_client_texcoord1_type, GL_FALSE,
                                                    uv1stride, (const void*)(intptr_t)uv1off);
                fp_client_uv1_active = true;
            }
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
    return true;
}

// 供 quads 路径判断：当前是否有可用固定管线客户端数组（兼容 shader 需要上传）
bool fp_client_arrays_compat_ready(void) {
    return fp_client_vertex_enabled && fp_client_vertex_size > 0 &&
           fp_client_vertex_ptr && fp_client_vertex_abo == 0;
}

// 识别末地天空盒面：MC 1.12.2 renderSkyEnd 用 6 个 POSITION_TEX_COLOR quad
// （4 顶点、顶点 ±100、颜色 40/40/40/255、stride 24）绘制天空盒。低渲染距离
// 时（4 区块 → 天空投影远平面 = 4*16*2 = 128）立方体角点距离 173 会被远平面
// 裁掉，露出黑色清屏色，即原版 MC-41822 的"末地天空黑三角"。识别后仅对该笔
// 绘制关闭远平面裁剪（顶点着色器把 z 夹进远平面，x/y/w 不变），画面几何不变。
static bool fp_is_end_sky_quad(GLsizei count) {
    if(count != 4) return false;
    if(!fp_client_vertex_enabled || fp_client_vertex_size != 3 ||
       fp_client_vertex_type != GL_FLOAT || fp_client_vertex_stride != 24 ||
       fp_client_vertex_abo != 0 || !fp_client_vertex_ptr) return false;
    if(!fp_client_color_enabled || fp_client_color_size != 4 ||
       fp_client_color_type != GL_UNSIGNED_BYTE || fp_client_color_abo != 0 ||
       !fp_client_color_ptr) return false;
    if(!fp_client_texcoord_enabled || fp_client_texcoord_size != 2 ||
       fp_client_texcoord_type != GL_FLOAT || fp_client_texcoord_abo != 0 ||
       !fp_client_texcoord_ptr) return false;
    ptrdiff_t coloff = (intptr_t)fp_client_color_ptr - (intptr_t)fp_client_vertex_ptr;
    ptrdiff_t uvoff = (intptr_t)fp_client_texcoord_ptr - (intptr_t)fp_client_vertex_ptr;
    if(coloff != 20 || uvoff != 12) return false;
    const uint8_t* vp = (const uint8_t*)fp_client_vertex_ptr;
    for(int i = 0; i < 4; i++) {
        float p[3];
        memcpy(p, vp + (size_t)i * 24, sizeof(p));
        if(fabsf(fabsf(p[0]) - 100.0f) > 0.01f ||
           fabsf(fabsf(p[1]) - 100.0f) > 0.01f ||
           fabsf(fabsf(p[2]) - 100.0f) > 0.01f) return false;
        const uint8_t* c = vp + (size_t)i * 24 + 20;
        if(c[0] != 40 || c[1] != 40 || c[2] != 40 || c[3] != 255) return false;
    }
#if LTW_ENABLE_PROBES
    static bool logged = false;
    if(!logged) {
        logged = true;
        LTW_ERROR_PRINTF("[SKY] end skybox far-plane clipping disabled");
    }
#endif
    return true;
}

// 识别方块选中框：MC 1.12.2 RenderGlobal.drawBoundingBox 用 18 个顶点的
// GL_LINE_STRIP（POSITION_COLOR，stride 16，pos@0/color@12）画 12 条边，
// 靠 alpha=0 顶点"抬笔"。但第 12→13 与 14→15 段（0 基）是连接两条竖边的
// 斜线，起点 alpha=alpha、终点 alpha=0，混合后仍可见并渐隐（原版一直存在，
// OptiFine 等用 12 条独立 GL_LINES 规避）。这里识别该 strip 后按 GL_LINES
// 绘制并跳过这两条对角线段，其余线段与 alpha 渐变保持原样。
static bool fp_is_selection_box_strip(GLsizei count) {
    if(count != 18) return false;
    if(!fp_client_vertex_enabled || fp_client_vertex_size != 3 ||
       fp_client_vertex_type != GL_FLOAT || fp_client_vertex_stride != 16 ||
       fp_client_vertex_abo != 0 || !fp_client_vertex_ptr) return false;
    if(!fp_client_color_enabled || fp_client_color_size != 4 ||
       fp_client_color_type != GL_UNSIGNED_BYTE || fp_client_color_abo != 0 ||
       !fp_client_color_ptr) return false;
    ptrdiff_t coloff = (intptr_t)fp_client_color_ptr - (intptr_t)fp_client_vertex_ptr;
    if(coloff != 12) return false;
    const uint8_t* vp = (const uint8_t*)fp_client_vertex_ptr;
    float p[18][3];
    uint8_t a[18];
    for(int i = 0; i < 18; i++) {
        memcpy(p[i], vp + (size_t)i * 16, sizeof(p[i]));
        a[i] = vp[(size_t)i * 16 + 12 + 3];
    }
    static const uint8_t zero_alpha[18] = {1,0,0,0,0,0,0,0,0,0,0,1,0,1,0,1,0,1};
    for(int i = 0; i < 18; i++) {
        if(zero_alpha[i]) {
            if(a[i] != 0) return false;
        } else if(a[i] == 0 || a[i] != a[1]) {
            return false;
        }
    }
    float minx = p[1][0], miny = p[1][1], minz = p[1][2];
    float maxx = p[8][0], maxy = p[8][1], maxz = p[8][2];
    if(!(minx < maxx && miny < maxy && minz < maxz)) return false;
    for(int i = 0; i < 18; i++) {
        if(!((fabsf(p[i][0] - minx) < 1e-3f || fabsf(p[i][0] - maxx) < 1e-3f) &&
             (fabsf(p[i][1] - miny) < 1e-3f || fabsf(p[i][1] - maxy) < 1e-3f) &&
             (fabsf(p[i][2] - minz) < 1e-3f || fabsf(p[i][2] - maxz) < 1e-3f))) return false;
    }
    if(memcmp(p[0], p[1], sizeof(p[0])) != 0 ||
       memcmp(p[16], p[17], sizeof(p[0])) != 0) return false;
    // 关键顶点顺序：确认 12→13、14→15 确实是跨面对角线
    if(!(fabsf(p[12][0] - minx) < 1e-3f && fabsf(p[12][1] - miny) < 1e-3f &&
         fabsf(p[12][2] - maxz) < 1e-3f)) return false;
    if(!(fabsf(p[13][0] - maxx) < 1e-3f && fabsf(p[13][1] - maxy) < 1e-3f &&
         fabsf(p[13][2] - maxz) < 1e-3f)) return false;
    if(!(fabsf(p[14][0] - maxx) < 1e-3f && fabsf(p[14][1] - miny) < 1e-3f &&
         fabsf(p[14][2] - maxz) < 1e-3f)) return false;
    if(!(fabsf(p[15][0] - maxx) < 1e-3f && fabsf(p[15][1] - maxy) < 1e-3f &&
         fabsf(p[15][2] - minz) < 1e-3f)) return false;
#if LTW_ENABLE_PROBES
    static bool logged = false;
    if(!logged) {
        logged = true;
        LTW_ERROR_PRINTF("[BOX] selection outline diagonal segments skipped");
    }
#endif
    return true;
}

bool fp_prepare_client_arrays(GLsizei count) {
    fp_draw_nofarclip = false;
    if(!fp_program) fp_ensure_program();
    if(!fp_program) return false;

#if LTW_ENABLE_PROBES
    // [LMT] 诊断探针：掉落物/手持物品模型顶点少（<512），每次都打印；
    // 区块等大绘制只在状态变化时打印。定位掉落物亮度不稳定的状态竞态。
    if(ltw_lightmap_trace) {
        int st = (fp_client_texcoord1_enabled ? 1 : 0)
               | ((fp_client_texcoord1_size > 0 ? 1 : 0) << 1)
               | ((fp_client_texcoord1_ptr ? 1 : 0) << 2)
               | ((fp_client_texcoord1_abo != 0 ? 1 : 0) << 3)
               | ((fp_bound_texture1 != 0 ? 1 : 0) << 4)
               | ((fp_texture_enabled[1] ? 1 : 0) << 5)
               | ((fp_client_uv1_active ? 1 : 0) << 6)
               | ((fp_lightmap_const_active ? 1 : 0) << 7)
               | ((fp_client_texcoord1_touched ? 1 : 0) << 8);
        bool small_draw = (count < 512);
        if(small_draw || st != ltw_lm_trace_state) {
            ltw_lm_trace_state = st;
            LTW_ERROR_PRINTF("[LMT] draw count=%d uv1_en=%d size=%d ptr=%p abo=%d "
                             "tex1=%u texen1=%d uv1act=%d const=%d tch=%d",
                             count, fp_client_texcoord1_enabled, fp_client_texcoord1_size,
                             fp_client_texcoord1_ptr, fp_client_texcoord1_abo,
                             fp_bound_texture1, fp_texture_enabled[1],
                             fp_client_uv1_active ? 1 : 0,
                             fp_lightmap_const_active ? 1 : 0,
                             fp_client_texcoord1_touched ? 1 : 0);
        }
    }
#endif
    // MathCode: 2026-08-11 GUI 变色修复——消费 unit1 touched 标记：
    // 只有本次绘制前 MC 设置过 unit1 指针（lightmap 数据真实存在）才有效，
    // 残留指针（Tessellator 缓冲复用）不再能触发 lightmap。
    bool uv1_touched = fp_client_texcoord1_touched;
    fp_client_texcoord1_touched = false;
    // MathCode 2026-09-28：消费法线 touched（ITEM 格式判别），同上。
    bool normal_touched = fp_client_normal_touched;
    fp_client_normal_touched = false;
    ptrdiff_t coloff = (fp_client_color_ptr && fp_client_vertex_ptr)
                           ? (intptr_t)fp_client_color_ptr - (intptr_t)fp_client_vertex_ptr : -1;
    ptrdiff_t u0off = (fp_client_texcoord_ptr && fp_client_vertex_ptr)
                          ? (intptr_t)fp_client_texcoord_ptr - (intptr_t)fp_client_vertex_ptr : -1;
    ptrdiff_t normaloff = (fp_client_normal_ptr && fp_client_vertex_ptr)
                              ? (intptr_t)fp_client_normal_ptr -
                                    (intptr_t)fp_client_vertex_ptr : -1;
    bool looks_item = (normal_touched && fp_client_vertex_stride == 28 &&
                       fp_client_vertex_enabled && fp_client_color_enabled &&
                       fp_client_texcoord_enabled &&
                       fp_client_vertex_size == 3 && fp_client_vertex_type == GL_FLOAT &&
                       fp_client_color_size == 4 &&
                       fp_client_color_type == GL_UNSIGNED_BYTE && coloff == 12 &&
                       fp_client_texcoord_size == 2 &&
                       fp_client_texcoord_type == GL_FLOAT && u0off == 16 &&
                       normaloff == 24 && fp_client_normal_enabled &&
                       fp_client_normal_type == GL_BYTE &&
                       fp_client_normal_stride == 28 &&
                       fp_client_vertex_abo == fp_client_color_abo &&
                       fp_client_vertex_abo == fp_client_texcoord_abo &&
                       fp_client_vertex_abo == fp_client_normal_abo);
    // MathCode 2026-12-17 GUI 箱子亮度根因修复——OLDMODEL 实体模型
    // （POSITION_TEX_NORMAL：pos 12B + uv@12 + normal@20，stride 24，
    // 无顶点色）同样吃 enableGUIStandardItemLighting 的逐面光照。箱子等
    // builtin/entity 物品由 TEISR 在 GUI 直接提交这种格式，旧代码只认
    // ITEM 28B，normals 从未绑定 → 箱体/锁扣不受光（比原版亮 1.6 倍）。
    bool looks_model = (normal_touched && fp_client_vertex_stride == 24 &&
                        fp_client_vertex_enabled && fp_client_texcoord_enabled &&
                        fp_client_vertex_size == 3 && fp_client_vertex_type == GL_FLOAT &&
                        fp_client_texcoord_size == 2 &&
                        fp_client_texcoord_type == GL_FLOAT && u0off == 12 &&
                        normaloff == 20 && fp_client_normal_enabled &&
                        fp_client_normal_type == GL_BYTE &&
                        fp_client_normal_stride == 24 &&
                        fp_client_vertex_abo == fp_client_texcoord_abo &&
                        fp_client_vertex_abo == fp_client_normal_abo);
    bool standard_lighting = false;
#if LTW_ENABLE_PROBES
    bool orthographic = false;
#endif
    if(looks_item || looks_model) {
#if LTW_ENABLE_PROBES
        orthographic = fp_is_orthographic_projection();
#endif
        standard_lighting = fp_gui_standard_lighting();
    }
    fp_gui_item_shading_active = (looks_item || looks_model) && standard_lighting;
#if LTW_ENABLE_PROBES
    if(looks_item || looks_model) fp_trace_gui_item(count, orthographic, standard_lighting);
#endif
    fp_attr_disable(FP_ATTR_NORMAL);

#if LTW_ENABLE_PROBES
    // MathCode: [FMT] 验证探针——格式签名 + unit1 快照决策。
    // 关注小绘制（实体/物品/方块类，<512 顶点，排除 count=4 的 GUI 矩形）：
    // ITEM 无 index-1 UV（norm=1 且 u1set=0），BLOCK 有（norm=0 且 u1set=1）。
    // 修复后应看到：ITEM/实体绘制 u1set=0 → snap=0（不再污染快照）；
    // 真实方块绘制 u1set=1 → snap=1（快照正常更新）。
    if(ltw_lightmap_trace && normal_touched &&
       (fp_client_vertex_stride == 28 ||
        (fp_client_vertex_stride == 24 && normaloff == 20 && u0off == 12))) {
        // 打 28B/24B+法线的绘制（ITEM/云/GUI 实体模型），打印全部字段。
        // 关键判别：ITEM = pos(12) col@12 uv@16 normal@24；
        //        云 POSITION_TEX_COLOR_NORMAL = pos(12) uv@12 col@20 normal@24；
        //        OLDMODEL（箱子等 GUI 实体）= pos(12) uv@12 normal@20，无顶点色。
        static int fmt_cnt = 0;
        if(fmt_cnt++ < 2000) {
            ptrdiff_t coloff = (intptr_t)fp_client_color_ptr - (intptr_t)fp_client_vertex_ptr;
            ptrdiff_t u0off  = (intptr_t)fp_client_texcoord_ptr - (intptr_t)fp_client_vertex_ptr;
            const uint8_t* vp = (const uint8_t*)fp_client_vertex_ptr;
            unsigned vcol = 0;
            if(fp_client_vertex_abo == 0 && coloff >= 0)
                memcpy(&vcol, vp + coloff, 4);
            LTW_ERROR_PRINTF("[FMT] cnt=%d vstride=%d csize=%d coloff=%ld u0off=%ld "
                             "u1set=%d u1stride=%d vabo=%d vcol=0x%08x",
                             count, fp_client_vertex_stride, fp_client_color_size,
                             (long)coloff, (long)u0off,
                             fp_client_texcoord1_touched ? 1 : 0,
                             fp_client_texcoord1_stride, fp_client_vertex_abo,
                             vcol);
        }
    }
#endif

    // GLES 3.x 禁止客户端数组指针。用数组"设置时"的 ARRAY_BUFFER 绑定判断：
    // 设置时未绑定（pointer 是 CPU 地址）→ 拷贝到 fp_vbo；设置时已绑定
    // （pointer 是 VBO 偏移）→ 直通。不能用绘制时的当前绑定判断（应用
    // 可能在 glVertexPointer 之后绑定/解绑了 ARRAY_BUFFER 做别的事）。
    bool attrs_prepared = false;
    if(fp_client_vertex_abo == 0) {
        fp_draw_nofarclip = fp_is_end_sky_quad(count);
        attrs_prepared = fp_upload_client_arrays(count, uv1_touched);
    } else {
        // VBO 路径：pointer 是偏移，直通（必须先绑定对应的 VBO，偏移才有效）。
        // 应用在 glVertexPointer 时绑定了 VBO（fp_client_*_abo），绘制时当前
        // ARRAY_BUFFER 可能已换成别的 buffer，这里按各自 abo 重新绑定。
        GLint old_abo = current_context ? (GLint)current_context->bound_buffers[0] : 0;
        GLint vbo = fp_client_vertex_abo ? fp_client_vertex_abo : old_abo;
        if(vbo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)vbo);
        if(fp_client_vertex_enabled && fp_client_vertex_size > 0) {
            fp_attr_enable(FP_ATTR_POS);
            es3_functions.glVertexAttribPointer(FP_ATTR_POS, fp_client_vertex_size, fp_client_vertex_type,
                                                GL_FALSE, fp_client_vertex_stride, fp_client_vertex_ptr);
        }
        if(vbo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
        GLint cbo = fp_client_color_abo ? fp_client_color_abo : old_abo;
        if(cbo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)cbo);
        if(fp_client_color_enabled && fp_client_color_size > 0) {
            fp_client_color_active = true;
            fp_attr_enable(FP_ATTR_COLOR);
            es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, fp_client_color_size, fp_client_color_type,
                                                GL_TRUE, fp_client_color_stride, fp_client_color_ptr);
        } else {
            fp_client_color_active = false;
            fp_attr_disable(FP_ATTR_COLOR);
        }
        GLint nbo = fp_client_normal_abo ? fp_client_normal_abo : old_abo;
        if(nbo != cbo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)nbo);
        bool normal_bound = false;
        if((fp_gui_item_shading_active || fp_lighting_enabled) &&
           fp_client_normal_enabled) {
            GLboolean normal_norm = GL_FALSE;
            size_t normal_bytes = 0;
            if(fp_normal_gl_type(fp_client_normal_type, &normal_norm, &normal_bytes)) {
                if(fp_gui_item_shading_active) {
                    if(fp_client_normal_abo == fp_client_vertex_abo &&
                       fp_client_normal_ptr && fp_client_normal_type == GL_BYTE &&
                       fp_client_normal_stride == fp_client_vertex_stride &&
                       (intptr_t)fp_client_normal_ptr >= 0 &&
                       (size_t)(intptr_t)fp_client_normal_ptr + 3 <=
                           (size_t)fp_client_normal_stride) {
                        fp_attr_enable(FP_ATTR_NORMAL);
                        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3, GL_BYTE, GL_TRUE,
                                                            fp_client_normal_stride,
                                                            fp_client_normal_ptr);
                        normal_bound = true;
                    }
                } else if(fp_client_normal_abo != 0) {
                    size_t eff_nstride = fp_client_normal_stride
                                             ? (size_t)fp_client_normal_stride
                                             : 3 * normal_bytes;
                    ptrdiff_t normal_off = (intptr_t)fp_client_normal_ptr;
                    if(eff_nstride >= 3 * normal_bytes && normal_off >= 0 &&
                       (fp_client_normal_stride == 0 ||
                        (size_t)normal_off + 3 * normal_bytes <= eff_nstride)) {
                        fp_attr_enable(FP_ATTR_NORMAL);
                        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3,
                                                            fp_client_normal_type, normal_norm,
                                                            fp_client_normal_stride,
                                                            fp_client_normal_ptr);
                        normal_bound = true;
                    }
                }
            }
        }
        if(!normal_bound) {
            fp_attr_disable(FP_ATTR_NORMAL);
            if(fp_gui_item_shading_active || fp_lighting_enabled) {
                es3_functions.glVertexAttrib3f(FP_ATTR_NORMAL,
                                               fp_current_normal[0],
                                               fp_current_normal[1],
                                               fp_current_normal[2]);
            }
        }
        if(nbo != cbo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)cbo);
        if(cbo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
        GLint ubo = fp_client_texcoord_abo ? fp_client_texcoord_abo : old_abo;
        if(ubo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)ubo);
        if(fp_client_texcoord_enabled && fp_client_texcoord_size > 0) {
            fp_attr_enable(FP_ATTR_UV);
            es3_functions.glVertexAttribPointer(FP_ATTR_UV, fp_client_texcoord_size, fp_client_texcoord_type,
                                                GL_FALSE, fp_client_texcoord_stride, fp_client_texcoord_ptr);
        } else {
            fp_attr_disable(FP_ATTR_UV);
        }
        if(ubo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
        // unit1（光照贴图）坐标：与 unit0 UV 同缓冲（交错布局），各自绑定
        GLint v1bo = fp_client_texcoord1_abo ? fp_client_texcoord1_abo : old_abo;
        if(v1bo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)v1bo);
        // 防御：unit1 指针是 VBO 偏移，绘制前必须落在本次顶点数据范围内
        // （GUI 矩形等无 unit1 的格式会残留旧偏移，越界则禁用 lightmap）
        // MathCode: 2026-08-11 掉落物闪烁/GUI 变色根因修复——条件 = 本次
        // 绘制前 MC 设置过 unit1 指针（touched）+ 数据有效性 + 越界防御；
        // 不依赖 enabled（桌面语义 unit1 数组启用状态持久，MC 从不管理）。
        GLintptr v1off = (GLintptr)(intptr_t)fp_client_texcoord1_ptr;
        bool v1_has_ptr = (fp_client_texcoord1_ptr != NULL) ||
                          (fp_client_texcoord1_abo != 0);
        size_t v1stride = fp_client_texcoord1_stride
                              ? (size_t)fp_client_texcoord1_stride
                              : (size_t)fp_client_texcoord1_size * fp_type_bytes(fp_client_texcoord1_type);
        if(uv1_touched && fp_client_texcoord1_size > 0 &&
           v1_has_ptr &&
           // MathCode: 同云黑闪修复——unit1 只接受 lightmap 的 short 类型
           (fp_client_texcoord1_type == GL_SHORT ||
            fp_client_texcoord1_type == GL_UNSIGNED_SHORT) &&
           // VBO 路径 offset 0 是合法偏移（pointer 为 NULL）；CPU 路径无数据时
           // pointer 为 NULL 且 abo==0，touched 已为 false，不会进入这里。
           (v1off > 0 || (v1off == 0 && fp_client_texcoord1_abo != 0)) &&
           v1stride > 0 &&
           (size_t)v1off + v1stride <= (size_t)count * v1stride) {
            fp_attr_enable(FP_ATTR_UV1);
            es3_functions.glVertexAttribPointer(FP_ATTR_UV1, fp_client_texcoord1_size,
                                                fp_client_texcoord1_type, GL_FALSE,
                                                fp_client_texcoord1_stride, fp_client_texcoord1_ptr);
            fp_client_uv1_active = true;
        } else {
            fp_attr_disable(FP_ATTR_UV1);
            fp_client_uv1_active = false;
        }
        if(v1bo != old_abo) glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
        attrs_prepared = (fp_client_vertex_enabled && fp_client_vertex_size > 0);
    }
    // MathCode 2026-09-28 手持/掉落物亮度根因修复(#2)——Tessellator 物品路径
    // 无顶点 UV1（ITEM 格式）也不在 DL 回放段，靠 mc2f（ItemRenderer.setLightmap
    // 或邻近实体的 setLightmap）给出的"当前 lightmap 坐标"做常量采样
    // （桌面固定管线即：unit1 当前坐标是持久状态，ITEM 绘制沿用它）。
    // 判别 ITEM 格式：有法线指针 + 28 字节交错步长；GUI 矩形（POSITION_COLOR）
    // 无纹理/无法线不会命中 → 不会被误调制。mc2f 值不作为一次性消费，
    // 供同一帧内多个掉落物/手持绘制复用，直到被下一次 mc2f 覆盖。
    // ITEM 格式判别必须用「本次绘制真实设置过法线指针」（normal_touched），
    // 不能用残留的 fp_client_normal_ptr（BLOCK/GUI 不调用 glNormalPointer，
    // 残留指针会误判 → 把区块/GUI 也套上常量 lightmap 变黑，game4 实锤）。
    // 仅靠 stride=28 + normal 还不够：云用 POSITION_TEX_COLOR_NORMAL 也是
    // 28B + normal（POS,TEX,COL,NORMAL,PADDING），会把白云当物品套常量
    // lightmap → 白天云闪（game5 实锤）。用元素顺序区分：
    //   ITEM       = POS(12) COL@12 TEX@16 NORMAL@24  → coloff(12) < u0off(16)
    //   云/其他    = POS(12) TEX@12 COL@20 NORMAL@24  → u0off(12) < coloff(20)
    // ITEM 特征：颜色元素在纹理元素之前（coloff < u0off）。
    bool ortho_proj = fp_is_orthographic_projection();
    bool use_gui_lightmap = ortho_proj && fp_gui_lm_valid;
    if(!fp_client_uv1_active && (looks_item || looks_model) && fp_bound_texture1 != 0 &&
       (use_gui_lightmap || (!ortho_proj && fp_cur_lm_valid))) {
        // GUI 图标（ITEM）和世界中的手持/掉落物都使用 ITEM 顶点格式；
        // GUI 箱子等 TEISR 模型用 24B OLDMODEL。用投影类型区分：
        // 正交投影的 GUI（包括没有单独发满亮坐标的 hotbar）使用独立满亮镜像；
        // 透视投影的世界物品使用有效的当前世界 lightmap，保持夜间变暗。
        if(use_gui_lightmap) {
            fp_last_lightmap_uv_snap[0] = fp_gui_lm_uv[0] / 16.0f;
            fp_last_lightmap_uv_snap[1] = fp_gui_lm_uv[1] / 16.0f;
        } else {
            fp_last_lightmap_uv_snap[0] = fp_cur_lm_uv[0] / 16.0f;
            fp_last_lightmap_uv_snap[1] = fp_cur_lm_uv[1] / 16.0f;
        }
        fp_last_lightmap_uv_valid = true;
        fp_lightmap_const_active = true;
        fp_const_from_draw = true;
#if LTW_ENABLE_PROBES
        if(ltw_lightmap_trace) {
            LTW_ERROR_PRINTF("[LMT] draw_const uv=[%.3f %.3f] gui=%d",
                             fp_last_lightmap_uv_snap[0], fp_last_lightmap_uv_snap[1],
                             use_gui_lightmap ? 1 : 0);
        }
        // MathCode 2026-10-04 [PIX2] 读回探针：GUI 满亮图标绘制时
        // A) 读回 unit1(lightmap) 纹理 texel(15,15) 的 GPU 实际内容；
        // B) 读回首顶点顶点色——CPU 路径直接 memcpy，VBO 路径 MapBufferRange。
        // game14 教训：GUI 图标本轮走 CPU 路径（abo=0），旧 [PIX] 被 abo!=0
        // 条件连坐零输出；lightmap 读回与路径无关，拆开各自触发。
        if(ltw_lightmap_trace &&
           fp_last_lightmap_uv_snap[0] == 15.0f && fp_last_lightmap_uv_snap[1] == 15.0f) {
            static int pix_cnt = 0;
            if(pix_cnt < 10) {
                pix_cnt++;
                // B) 首顶点顶点色（CPU/VBO 双路径）
                ptrdiff_t coff = (intptr_t)fp_client_color_ptr -
                                 (intptr_t)fp_client_vertex_ptr;
                unsigned vc = 0;
                const char* vsrc = "cpu";
                if(fp_client_vertex_abo == 0) {
                    if(coff >= 0 && fp_client_vertex_ptr)
                        memcpy(&vc, (const uint8_t*)fp_client_vertex_ptr + coff, 4);
                } else {
                    vsrc = "vbo";
                    GLint old_abo = 0;
                    es3_functions.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_abo);
                    es3_functions.glBindBuffer(GL_ARRAY_BUFFER, fp_client_vertex_abo);
                    if(coff >= 0) {
                        void* m = es3_functions.glMapBufferRange(GL_ARRAY_BUFFER,
                                    (GLintptr)coff, 4, GL_MAP_READ_BIT);
                        if(m) { memcpy(&vc, m, 4); es3_functions.glUnmapBuffer(GL_ARRAY_BUFFER); }
                    }
                    if(old_abo != (GLint)fp_client_vertex_abo)
                        es3_functions.glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);
                }
                // A) lightmap 纹理 texel(15,15) GPU 内容（与路径无关）
                GLint old_fbo = 0;
                es3_functions.glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
                static GLuint pix_fbo = 0;
                if(pix_fbo == 0) es3_functions.glGenFramebuffers(1, &pix_fbo);
                es3_functions.glBindFramebuffer(GL_FRAMEBUFFER, pix_fbo);
                es3_functions.glFramebufferTexture2D(GL_FRAMEBUFFER,
                        GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fp_bound_texture1, 0);
                unsigned char px[4] = {0, 0, 0, 0};
                es3_functions.glReadPixels(15, 15, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                es3_functions.glFramebufferTexture2D(GL_FRAMEBUFFER,
                        GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                es3_functions.glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)old_fbo);
                LTW_ERROR_PRINTF("[PIX2] vcol=0x%08x(%s abo=%u) count=%d "
                                 "lightmap(15,15)_gpu=[%02x %02x %02x %02x] tex=%u",
                                 vc, vsrc, (unsigned)fp_client_vertex_abo,
                                 (int)count, px[0], px[1], px[2], px[3],
                                 (unsigned)fp_bound_texture1);
            }
        }
#endif
    }
    if(!fp_client_uv1_active && !fp_lightmap_const_active && !uv1_touched &&
       fp_bound_texture1 != 0 && !ortho_proj && fp_cur_lm_valid &&
       fp_is_arrow_pos_tex_draw(ortho_proj)) {
        // RenderArrow 没有顶点 unit1 坐标：桌面固定管线用 RenderManager 在
        // renderEntityStatic 里 glMultiTexCoord2f(GL_TEXTURE1) 留下的粘性坐标
        // 采样 lightmap。这里消费同一镜像（fp_cur_lm_uv），默认随实体变暗；
        // arrowFullBright 开启时强制满亮，作为夜间找箭的可选增强。
        if(fp_arrow_full_bright) {
            fp_last_lightmap_uv_snap[0] = 240.0f / 16.0f;
            fp_last_lightmap_uv_snap[1] = 240.0f / 16.0f;
        } else {
            fp_last_lightmap_uv_snap[0] = fp_cur_lm_uv[0] / 16.0f;
            fp_last_lightmap_uv_snap[1] = fp_cur_lm_uv[1] / 16.0f;
        }
        fp_last_lightmap_uv_valid = true;
        fp_lightmap_const_active = true;
        fp_const_from_draw = true;
#if LTW_ENABLE_PROBES
        if(ltw_lightmap_trace) {
            static int arrow_lm_log = 0;
            if(arrow_lm_log++ < 20)
                LTW_ERROR_PRINTF("[LMT] draw_const_arrow uv=[%.3f %.3f] fullbright=%d",
                                 fp_last_lightmap_uv_snap[0], fp_last_lightmap_uv_snap[1],
                                 fp_arrow_full_bright ? 1 : 0);
        }
#endif
    }
    // MathCode 2026-10-03 [TEX] 探针 v2：夜间创造物品栏图标黑——game9 日志
    // 铁证：白天 GUI 段 unit0 只绑 atlas(tex0=8)，夜间 GUI 段大量 tex0=94
    // （1973 次）且 8↔94 抖动。v2 两步：ITEM 路径置 pending，在
    // fp_set_default_uniforms 末尾打印本次最终 uniform（v1 的 uselm/lmuv 是
    // 上次值，时机错）；未知纹理 id 一次性查尺寸/内部格式锁定 94 身份。
    // game10 判读：94/112=glint 纹理（60/689 帧，正常 overlay），非黑源。
    // 所有 CPU 跟踪状态夜间全正常但视觉黑 → 剩余嫌疑在驱动真值：
    // blend 因子 / depth / unit1(lightmap) 真实绑定（flush 恢复 CPU 值 +
    // MC GlStateManager 去重 = 错误状态永久盖章）。[GLS] 打驱动真值。
#if LTW_ENABLE_PROBES
    if(ltw_lightmap_trace && looks_item) {
        fp_tex_probe_pending = true;
    }
#endif
    // attribute 启用情况影响 uUseColor，这里重设 uniforms（bind 先于 prepare）
    fp_set_default_uniforms();
    // 只在本次绘制生效：后续绘制重新判定，避免 uNoFarClip 泄漏
    fp_draw_nofarclip = false;
#if LTW_ENABLE_PROBES
    // MathCode 2026-12-18 [LMT] 纹理绑定真值探针：大绘制（区块/水/实体段）
    // 记录 CPU 跟踪 vs 驱动真值，定位 uUseTex 被误判为 0 的白水问题。
    if(ltw_lightmap_trace && count >= 512) {
        GLuint real0 = fp_peek_unit0_binding();
        LTW_ERROR_PRINTF("[LMT] d cnt=%d en0=%d tex0=%u real0=%u act=0x%x use=%d single=%d dl=%d",
                         (int)count, fp_texture_enabled[0] ? 1 : 0,
                         fp_bound_texture, real0, (unsigned)fp_active_texture,
                         fp_last_usetex, fp_bound_single_channel ? 1 : 0,
                         dl_replay_active ? 1 : 0);
    }
    // 只在可疑状态（有纹理但 GL_TEXTURE_2D 关闭，或自定义 program 被默认管线
    // 接管）时记录，避免正常帧每个绘制刷一 行导致日志数 GB。
    if(ltw_tex_trace && count >= 256 &&
       ((fp_bound_texture != 0 && !fp_texture_enabled[0]) ||
        (current_context && current_context->program != 0 &&
         current_context->program != fp_program))) {
        LTW_ERROR_PRINTF("[GTR] draw cnt=%d en0=%d tex0=%u act=0x%x use=%d dl=%d prog=%u f%d",
                         (int)count, fp_texture_enabled[0] ? 1 : 0,
                         (unsigned)fp_bound_texture, (unsigned)fp_active_texture,
                         fp_last_usetex, dl_replay_active ? 1 : 0,
                         current_context ? (unsigned)current_context->program : 0u,
                         (int)ltw_tex_trace_frame);
    }
#endif
    if(fp_vao_active) {
        if(attrs_prepared) fp_attr_mask_valid = true;
        else fp_invalidate_attr_cache();
    }
    return true;
}

void fp_unbind_default_program(void) {
    if(!fp_program) return;
    // unit0 绑定在绑定阶段从未被改写（fp_bound_texture 即 unit0 当前绑定，
    // 由 glBindTexture 包装器 CPU 维护），无需恢复纹理状态
    // 应用 VAO 非 0 时恢复它；为 0 时保持私有 fp_vao 绑定（固定管线
    // 连续绘制零 VAO 切换），应用调用 glBindVertexArray 时会同步覆盖。
    if(fp_saved_vao != 0) fp_gl_bind_vao(fp_saved_vao);
    // 同步实际绑定值，避免显示列表合并路径基于过期值跳过自己的 VAO 绑定。
    dl_current_vao = fp_bound_vao;
    fp_vao_active = false;
    // 默认 program 粘性保持：应用视角的 program 回到 0，实际仍绑 fp_program，
    // 下一次固定管线绘制无需再 glUseProgram；应用调用 glUseProgram 时
    // main.c 包装器会真实切换并同步 fp_actual_program。
    if(current_context) current_context->program = 0;
}

// GLSL 1.20 兼容着色器（DS 等 mod）绘制：应用仍用固定管线客户端数组提交
// 顶点（glVertexPointer/glTexCoordPointer/glColorPointer），但目标是自定义
// program。这里把 LTW 跟踪的客户端数组接到 program 的 ltw_* attribute
// （链接时已固定到 0..3），并上传矩阵/雾 uniform。
static bool fp_try_compat_program_draw(GLenum mode, GLint first, GLsizei count,
                                       bool indexed, GLenum type, const void* indices) {
    if(!current_context) return false;
    GLuint prog = current_context->program;
    if(prog == 0 || !ltws_program_is_compat(prog)) return false;
    if(fp_vbo == 0) return false;
    if(!fp_client_vertex_enabled || fp_client_vertex_size <= 0 || !fp_client_vertex_ptr) {
#if LTW_ENABLE_PROBES
        if(ltw_tex_trace) {
            LTW_ERROR_PRINTF("[GTR] compat noarray prog=%u cnt=%d ven=%d vsize=%d vptr=%p f%d",
                             (unsigned)prog, (int)count, fp_client_vertex_enabled ? 1 : 0,
                             fp_client_vertex_size, fp_client_vertex_ptr,
                             (int)ltw_tex_trace_frame);
        }
#endif
        return false;
    }
    // DS 的 BufferBuilder 走 CPU 交错数组；VBO 偏移路径暂不支持（保持原行为）。
    if(fp_client_vertex_abo != 0) {
#if LTW_ENABLE_PROBES
        if(ltw_tex_trace) {
            LTW_ERROR_PRINTF("[GTR] compat vbo prog=%u cnt=%d abo=%d f%d",
                             (unsigned)prog, (int)count, fp_client_vertex_abo,
                             (int)ltw_tex_trace_frame);
        }
#endif
        return false;
    }
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace) {
        LTW_ERROR_PRINTF("[GTR] compat prog=%u cnt=%d en0=%d tex0=%u act=0x%x f%d",
                         (unsigned)prog, (int)count, fp_texture_enabled[0] ? 1 : 0,
                         (unsigned)fp_bound_texture, (unsigned)fp_active_texture,
                         (int)ltw_tex_trace_frame);
    }
#endif

    GLint old_abo = current_context->bound_buffers[0];
    fp_upload_client_arrays(count, fp_client_texcoord1_touched);
    fp_client_texcoord1_touched = false;
    if((GLint)fp_vbo != old_abo)
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_abo);

    ltws_compat_upload_uniforms(prog);

    if(indexed) es3_functions.glDrawElements(mode, count, type, indices);
    else        es3_functions.glDrawArrays(mode, first, count);

    fp_attr_disable(FP_ATTR_POS);
    fp_attr_disable(FP_ATTR_UV);
    fp_attr_disable(FP_ATTR_COLOR);
    fp_attr_disable(FP_ATTR_UV1);
    fp_attr_disable(FP_ATTR_NORMAL);
    fp_invalidate_attr_cache();
    return true;
}

// 无 program 时用默认 shader 绘制。应用已设置好 VAO attribute（MC 1.12
// 的 Tessellator 用 glVertexAttribPointer + VBO），这里只切换 program。
bool fp_try_draw_arrays(GLenum mode, GLint first, GLsizei count) {
    if(!current_context) return false;
    // 当前 program 由 glUseProgram 包装器 + 固定管线自身绑定路径统一维护，
    // 无需向驱动查询（应用有 program 时说明走的现代管线，固定管线不介入）
    if(current_context->program != 0)
        return fp_try_compat_program_draw(mode, first, count, false, 0, NULL);
    if(!fp_bind_default_program()) return false;
    fp_prepare_client_arrays(count);
    if(mode == GL_LINE_STRIP && first == 0 && fp_index_ebo != 0 &&
       fp_is_selection_box_strip(count)) {
        static const uint32_t box_seg_indices[30] = {
            0,1, 1,2, 2,3, 3,4, 4,5, 5,6, 6,7, 7,8, 8,9, 9,10, 10,11, 11,12,
            /* 跳过 12→13 对角线段 */ 13,14, /* 跳过 14→15 对角线段 */ 15,16, 16,17
        };
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, fp_index_ebo);
        es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(box_seg_indices),
                                   box_seg_indices, GL_STREAM_DRAW);
        fp_index_ebo_cap = (GLsizeiptr)sizeof(box_seg_indices);
        es3_functions.glDrawElements(GL_LINES,
                                     (GLsizei)(sizeof(box_seg_indices) / sizeof(uint32_t)),
                                     GL_UNSIGNED_INT, NULL);
    } else {
        es3_functions.glDrawArrays(mode, first, count);
    }
    // MathCode: 清除 Tessellator 物品路径的一次性常量 lightmap，防止泄漏
    fp_clear_const_from_draw();
    fp_unbind_default_program();
    return true;
}

// MathCode 2026-09-28：清除「本次绘制一次性常量 lightmap」标记。
// 仅清除由 Tessellator 物品路径（fp_prepare_client_arrays）设置的状态；
// DL 回放设置的 fp_lightmap_const_active 不受影响（由 fp_end_dl_replay 管）。
void fp_clear_const_from_draw(void) {
    if(fp_const_from_draw) {
        fp_const_from_draw = false;
        fp_lightmap_const_active = false;
    }
    fp_attr_disable(FP_ATTR_NORMAL);
    fp_end_gui_item_shading();
}

bool fp_try_draw_elements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    if(!current_context) return false;
    if(current_context->program != 0)
        return fp_try_compat_program_draw(mode, 0, count, true, type, indices);
    // GL_ELEMENT_ARRAY_BUFFER 绑定属于 VAO：必须在切到私有 fp_vao 之前
    // 记录应用的 EBO（可能为 0=客户端索引），切过去后重新绑定，否则
    // indices 会被当作 fp_vao 里残留 EBO 的偏移，画出垃圾几何。
    // 应用从未绑定过 EBO 时其逻辑 EAB 恒为 0（实际可能残留 LTW 内部 EBO），
    // 跳过同步查询；绑定过的应用仍查询驱动真值。
    GLint eab = 0;
    if(fp_app_eab_bound)
        es3_functions.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &eab);
    if(!fp_bind_default_program()) return false;
    if(eab == 0) {
        // GLES 禁止客户端索引指针（桌面 GL 1.x 允许）：无 EBO 时直接把
        // CPU 索引上传到内部 scratch EBO，否则 glDrawElements 会产生
        // GL_INVALID_OPERATION（MC 帧末 “Post render 1282” 的来源之一）。
        if(indices && count > 0 &&
           (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT)) {
            GLsizeiptr isize = (GLsizeiptr)count * (GLsizeiptr)fp_type_bytes(type);
            if(fp_index_ebo != 0) {
                es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, fp_index_ebo);
                if(isize > fp_index_ebo_cap) {
                    es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER, isize, indices, GL_STREAM_DRAW);
                    fp_index_ebo_cap = isize;
                } else {
                    es3_functions.glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, isize, indices);
                }
                indices = NULL;
            }
        }
    } else {
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)eab);
    }
    fp_prepare_client_arrays(count);
    es3_functions.glDrawElements(mode, count, type, indices);
    // MathCode: 清除 Tessellator 物品路径的一次性常量 lightmap，防止泄漏
    fp_clear_const_from_draw();
    fp_unbind_default_program();
    return true;
}

bool fp_default_program_ready(void) {
    return fp_program != 0;
}

bool fp_get_matrix(GLenum pname, GLfloat* out) {
    if(!out) return false;
    fp_matrix_mode_t mode;
    switch(pname) {
        case GL_MODELVIEW_MATRIX:  mode = FP_MATRIX_MODELVIEW;  break;
        case GL_PROJECTION_MATRIX: mode = FP_MATRIX_PROJECTION; break;
        case GL_TEXTURE_MATRIX:    mode = FP_MATRIX_TEXTURE;    break;
        default: return false;
    }
    memcpy(out, fp_matrix_stack[mode][fp_matrix_top[mode]], FP_MATRIX_SIZE * sizeof(GLfloat));
    return true;
}

// ---- glFog* 状态跟踪 ----
void fp_get_fog_state(GLfloat color[4], GLfloat* density, GLfloat* start,
                      GLfloat* end, GLfloat* scale, GLint* mode) {
    if(color) memcpy(color, fp_fog_color, sizeof(fp_fog_color));
    if(density) *density = fp_fog_density;
    if(start) *start = fp_fog_start;
    if(end) *end = fp_fog_end;
    if(scale) *scale = fp_fog_scale;
    if(mode) *mode = fp_fog_mode;
}

static void fp_fog_set_param(GLenum pname, GLfloat param) {
    switch(pname) {
        case GL_FOG_MODE:    fp_fog_mode = (GLint)param; break;
        case GL_FOG_DENSITY: fp_fog_density = param; break;
        case GL_FOG_START:
            fp_fog_start = param;
            if(fp_fog_end != fp_fog_start)
                fp_fog_scale = 1.0f / (fp_fog_end - fp_fog_start);
            break;
        case GL_FOG_END:
            fp_fog_end = param;
            if(fp_fog_end != fp_fog_start)
                fp_fog_scale = 1.0f / (fp_fog_end - fp_fog_start);
            break;
        default: break;
    }
}

void fp_fogf(GLenum pname, GLfloat param) {
    fp_fog_set_param(pname, param);
}
void fp_fogfv(GLenum pname, const GLfloat* params) {
    if(!params) return;
    if(pname == GL_FOG_COLOR) {
        fp_fog_color[0] = params[0];
        fp_fog_color[1] = params[1];
        fp_fog_color[2] = params[2];
        fp_fog_color[3] = params[3];
    } else {
        fp_fog_set_param(pname, params[0]);
    }
}
void fp_fogi(GLenum pname, GLint param) {
    fp_fog_set_param(pname, (GLfloat)param);
}
void fp_fogiv(GLenum pname, const GLint* params) {
    if(!params) return;
    if(pname == GL_FOG_COLOR) {
        fp_fog_color[0] = (GLfloat)params[0];
        fp_fog_color[1] = (GLfloat)params[1];
        fp_fog_color[2] = (GLfloat)params[2];
        fp_fog_color[3] = (GLfloat)params[3];
    } else {
        fp_fog_set_param(pname, (GLfloat)params[0]);
    }
}

// ---- Display list capture / replay ----

// 计算子指针相对顶点基址的偏移；越界或无效返回 -1
static GLintptr fp_dl_ptr_off(const void* base, const void* p, size_t bytes) {
    if(!base || !p) return -1;
    ptrdiff_t off = (const uint8_t*)p - (const uint8_t*)base;
    if(off < 0 || (size_t)off >= bytes) return -1;
    return (GLintptr)off;
}

// 快照里的 unit1（lightmap）顶点坐标布局是否可绑定到 FP_ATTR_UV1。
// 与 fp_prepare_client_arrays 的 CPU 路径条件保持一致。
static bool fp_dl_snapshot_uv1_offset(const fp_dl_client_snapshot_t* s,
                                      size_t vsize, GLintptr* out_off) {
    if(!s || s->texcoord1_abo != 0 || s->texcoord1_off < 0) return false;
    if(s->texcoord1_type != GL_SHORT && s->texcoord1_type != GL_UNSIGNED_SHORT) return false;
    if(s->texcoord1_size < 2) return false;
    if(s->texcoord1_stride != 0 && s->texcoord1_stride != s->vertex_stride) return false;
    size_t uv1bytes = (size_t)s->texcoord1_size * sizeof(uint16_t);
    if((size_t)s->texcoord1_off + uv1bytes > vsize) return false;
    if(out_off) *out_off = s->texcoord1_off;
    return true;
}

// 保存当前客户端数组状态（vertex_off 等字段存原始指针值，供恢复）
static void fp_dl_save_client_state(fp_dl_client_snapshot_t* out) {
    if(!out) return;
    out->vertex_enabled = fp_client_vertex_enabled;
    out->vertex_size = fp_client_vertex_size;
    out->vertex_type = fp_client_vertex_type;
    out->vertex_stride = fp_client_vertex_stride;
    out->texcoord_enabled = fp_client_texcoord_enabled;
    out->texcoord_size = fp_client_texcoord_size;
    out->texcoord_type = fp_client_texcoord_type;
    out->texcoord_stride = fp_client_texcoord_stride;
    out->texcoord1_enabled = fp_client_texcoord1_enabled;
    out->texcoord1_size = fp_client_texcoord1_size;
    out->texcoord1_type = fp_client_texcoord1_type;
    out->texcoord1_stride = fp_client_texcoord1_stride;
    out->color_enabled = fp_client_color_enabled;
    out->color_size = fp_client_color_size;
    out->color_type = fp_client_color_type;
    out->color_stride = fp_client_color_stride;
    out->normal_enabled = fp_client_normal_enabled;
    out->normal_type = fp_client_normal_type;
    out->normal_stride = fp_client_normal_stride;
    out->vertex_abo = fp_client_vertex_abo;
    out->texcoord_abo = fp_client_texcoord_abo;
    out->texcoord1_abo = fp_client_texcoord1_abo;
    out->color_abo = fp_client_color_abo;
    out->normal_abo = fp_client_normal_abo;
    out->vertex_off = (GLintptr)(intptr_t)fp_client_vertex_ptr;
    out->texcoord_off = (GLintptr)(intptr_t)fp_client_texcoord_ptr;
    out->texcoord1_off = (GLintptr)(intptr_t)fp_client_texcoord1_ptr;
    out->color_off = (GLintptr)(intptr_t)fp_client_color_ptr;
    out->normal_off = (GLintptr)(intptr_t)fp_client_normal_ptr;
}

// 恢复客户端数组状态（指针直接取 off 字段值）
static void fp_dl_restore_client_state(const fp_dl_client_snapshot_t* s) {
    if(!s) return;
    fp_client_vertex_enabled = s->vertex_enabled;
    fp_client_vertex_size = s->vertex_size;
    fp_client_vertex_type = s->vertex_type;
    fp_client_vertex_stride = s->vertex_stride;
    fp_client_texcoord_enabled = s->texcoord_enabled;
    fp_client_texcoord_size = s->texcoord_size;
    fp_client_texcoord_type = s->texcoord_type;
    fp_client_texcoord_stride = s->texcoord_stride;
    fp_client_texcoord1_enabled = s->texcoord1_enabled;
    fp_client_texcoord1_size = s->texcoord1_size;
    fp_client_texcoord1_type = s->texcoord1_type;
    fp_client_texcoord1_stride = s->texcoord1_stride;
    fp_client_color_enabled = s->color_enabled;
    fp_client_color_size = s->color_size;
    fp_client_color_type = s->color_type;
    fp_client_color_stride = s->color_stride;
    fp_client_normal_enabled = s->normal_enabled;
    fp_client_normal_type = s->normal_type;
    fp_client_normal_stride = s->normal_stride;
    fp_client_vertex_abo = s->vertex_abo;
    fp_client_texcoord_abo = s->texcoord_abo;
    fp_client_texcoord1_abo = s->texcoord1_abo;
    fp_client_color_abo = s->color_abo;
    fp_client_normal_abo = s->normal_abo;
    fp_client_vertex_ptr = (const void*)(intptr_t)s->vertex_off;
    fp_client_texcoord_ptr = (const void*)(intptr_t)s->texcoord_off;
    fp_client_texcoord1_ptr = (const void*)(intptr_t)s->texcoord1_off;
    fp_client_color_ptr = (const void*)(intptr_t)s->color_off;
    fp_client_normal_ptr = (const void*)(intptr_t)s->normal_off;
}

// 显示列表客户端快照里的法线是否能直接从缓存的交错顶点 VBO 绑定。
// 只支持与顶点同一步长的法线（快照只拷贝了顶点缓冲区间）；独立法线数组
// 不会被快照捕获，回放时退回当前法线状态。
static bool fp_dl_snapshot_normal_bindable(const fp_dl_client_snapshot_t* s,
                                           size_t vsize,
                                           GLboolean* normalized,
                                           size_t* bytes) {
    if(!s || !s->normal_enabled || s->normal_off < 0 || vsize == 0) return false;
    GLboolean norm = GL_FALSE;
    size_t nbytes = 0;
    if(!fp_normal_gl_type(s->normal_type, &norm, &nbytes)) return false;
    size_t eff_vstride = s->vertex_stride ? (size_t)s->vertex_stride : vsize;
    size_t eff_nstride = s->normal_stride ? (size_t)s->normal_stride : 3 * nbytes;
    if(eff_nstride != eff_vstride) return false;
    if((size_t)s->normal_off + 3 * nbytes > vsize) return false;
    if(normalized) *normalized = norm;
    if(bytes) *bytes = nbytes;
    return true;
}

static void fp_dl_bind_snapshot_normal(const fp_dl_client_snapshot_t* s, size_t vsize) {
    GLboolean norm = GL_FALSE;
    size_t nbytes = 0;
    if(fp_dl_snapshot_normal_bindable(s, vsize, &norm, &nbytes)) {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_NORMAL);
        es3_functions.glVertexAttribPointer(FP_ATTR_NORMAL, 3, s->normal_type, norm,
                                            s->normal_stride,
                                            (const void*)(intptr_t)s->normal_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_NORMAL);
    }
}

bool fp_dl_capture_client_draw(GLenum mode, GLint first, GLsizei count,
                               bool indexed, GLenum itype, const void* indices) {
    if(!dl_is_compiling()) return false;
    // MathCode: 2026-08-11 GUI 变色修复——绘制被吞入 DL，消费 unit1 touched
    // 标记；快照记录本次绘制是否真实设置过 unit1 指针，避免残留指针误开 UV1。
    bool uv1_touched = fp_client_texcoord1_touched;
    fp_client_texcoord1_touched = false;
    // 编译期间一律吞掉绘制（不真正画），无论录制是否成功；桌面语义是
    // "编译即收录"，GL_COMPILE_AND_EXECUTE 由 dl_end 在结束时整体执行一次。
    if(first < 0 || count < 0) return true;

    fp_dl_client_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.vertex_enabled = fp_client_vertex_enabled;
    snap.vertex_size = fp_client_vertex_size;
    snap.vertex_type = fp_client_vertex_type;
    snap.vertex_stride = fp_client_vertex_stride;
    snap.texcoord_enabled = fp_client_texcoord_enabled;
    snap.texcoord_size = fp_client_texcoord_size;
    snap.texcoord_type = fp_client_texcoord_type;
    snap.texcoord_stride = fp_client_texcoord_stride;
    snap.texcoord1_enabled = fp_client_texcoord1_enabled;
    snap.texcoord1_size = fp_client_texcoord1_size;
    snap.texcoord1_type = fp_client_texcoord1_type;
    snap.texcoord1_stride = fp_client_texcoord1_stride;
    snap.color_enabled = fp_client_color_enabled;
    snap.color_size = fp_client_color_size;
    snap.color_type = fp_client_color_type;
    snap.color_stride = fp_client_color_stride;
    snap.normal_enabled = fp_client_normal_enabled;
    snap.normal_type = fp_client_normal_type;
    snap.normal_stride = fp_client_normal_stride;
    snap.vertex_abo = fp_client_vertex_abo;
    snap.texcoord_abo = fp_client_texcoord_abo;
    snap.texcoord1_abo = fp_client_texcoord1_abo;
    snap.color_abo = fp_client_color_abo;
    snap.normal_abo = fp_client_normal_abo;

    const void* vertex_data = NULL;
    uint32_t vertex_len = 0;
    if(fp_client_vertex_abo == 0) {
        // CPU 指针路径：拷贝交错数据（MC 1.12 关闭 VBO 时走这里）
        if(fp_client_vertex_enabled && fp_client_vertex_size > 0 && fp_client_vertex_ptr) {
            size_t vsize = fp_client_vertex_stride
                               ? (size_t)fp_client_vertex_stride
                               : (size_t)fp_client_vertex_size * fp_type_bytes(fp_client_vertex_type);
            size_t bytes = vsize * (size_t)count;
            if(vsize > 0 && count <= FP_MAX_VERTICES && bytes <= DL_OP_CAP) {
                // 交错块内偏移：相对原始基址计算（即 stride 内偏移），
                // 拷贝起点右移 first 后这些偏移仍然适用
                const uint8_t* base = (const uint8_t*)fp_client_vertex_ptr;
                snap.vertex_off = 0;
                snap.texcoord_off = fp_dl_ptr_off(base, fp_client_texcoord_ptr, bytes);
                snap.texcoord1_off = fp_dl_ptr_off(base, fp_client_texcoord1_ptr, bytes);
                snap.color_off = fp_dl_ptr_off(base, fp_client_color_ptr, bytes);
                snap.normal_off = fp_dl_ptr_off(base, fp_client_normal_ptr, bytes);
                // 桌面语义：glDrawArrays(mode, first, count) 从第 first 个
                // 顶点开始。快照从 first 处拷贝并把回放 first 归零，
                // 否则回放会越界读到缓冲区之后。
                vertex_data = (first > 0) ? (const void*)(base + (size_t)first * vsize)
                                          : (const void*)base;
                if(first > 0) first = 0;
                vertex_len = (uint32_t)bytes;
            }
        }
    } else {
        // VBO 路径：记录 buffer 与字节偏移，不拷贝 GPU 数据。
        // 注意：MC 的 glVertexAttribPointer 直通 GLES、不更新 fp_client_* 状态，
        // 因此 VBO 开启时显示列表内实际录不到几何（回放为空操作）。
        // FCL/Pojav 对 <=1.12 强制关闭 VBO（客户端数组路径），MC 1.12 不受影响。
        snap.vertex_off = (GLintptr)(intptr_t)fp_client_vertex_ptr;
        snap.texcoord_off = (GLintptr)(intptr_t)fp_client_texcoord_ptr;
        snap.texcoord1_off = (GLintptr)(intptr_t)fp_client_texcoord1_ptr;
        snap.color_off = (GLintptr)(intptr_t)fp_client_color_ptr;
        snap.normal_off = (GLintptr)(intptr_t)fp_client_normal_ptr;
    }

    const void* indices_data = NULL;
    uint32_t indices_len = 0;
    GLuint indices_ebo = 0;
    GLintptr indices_off = 0;
    if(indexed) {
        GLint eab = 0;
        es3_functions.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &eab);
        if(eab != 0) {
            indices_ebo = (GLuint)eab;
            indices_off = (GLintptr)(intptr_t)indices;
        } else if(indices && count > 0 &&
                  (itype == GL_UNSIGNED_BYTE || itype == GL_UNSIGNED_SHORT ||
                   itype == GL_UNSIGNED_INT)) {
            size_t isize = (size_t)count * fp_type_bytes(itype);
            if(isize <= DL_OP_CAP) {
                indices_data = indices;
                indices_len = (uint32_t)isize;
            }
        }
    }

    size_t pl_size = sizeof(dl_client_draw_payload_t);
    uint32_t v_off = (uint32_t)((pl_size + 7) & ~(size_t)7);
    uint32_t i_off = v_off + vertex_len;
    size_t total = pl_size + vertex_len + indices_len;
    if(total > DL_OP_CAP) return true; // 超限：丢弃该 op，但仍不执行
    uint8_t* buf = (uint8_t*)malloc(total);
    if(!buf) return true; // OOM：丢弃该 op，但仍不执行
    dl_client_draw_payload_t* pl = (dl_client_draw_payload_t*)buf;
    memset(pl, 0, pl_size);
    pl->snap = snap;
    pl->mode = mode;
    pl->first = first;
    pl->count = count;
    pl->indexed = indexed;
    pl->texcoord1_touched = uv1_touched ? 1 : 0;
    pl->itype = itype;
    pl->indices_ebo = indices_ebo;
    pl->indices_src_off = indices_off;
    pl->vertex_len = vertex_len;
    pl->indices_len = indices_len;
    pl->vertex_off = v_off;
    pl->indices_off = i_off;
    if(vertex_len && vertex_data) memcpy(buf + v_off, vertex_data, vertex_len);
    if(indices_len && indices_data) memcpy(buf + i_off, indices_data, indices_len);

    bool ok = dl_capture_op(DL_OP_CLIENT_DRAW, buf, (uint32_t)total);
    free(buf);
    (void)ok;
    return true;
}

// 回放即时模式顶点快照：按当前矩阵/纹理绘制（桌面语义：执行时变换）
static void fp_dl_play_immediate(GLenum mode, const GLfloat* verts, GLsizei count) {
    if(!current_context || !verts || count <= 0) return;
    if((size_t)count > (size_t)fp_immediate_capacity) {
        GLsizei newcap = fp_immediate_capacity ? fp_immediate_capacity : 1024;
        while(newcap < count) {
            if(newcap > FP_MAX_VERTICES / 2) { newcap = FP_MAX_VERTICES; break; }
            newcap *= 2;
        }
        if(newcap < count) return;
        GLfloat* nb = (GLfloat*)realloc(fp_immediate_vertices, (size_t)newcap * FP_VERTEX_BYTES);
        if(!nb) return;
        fp_immediate_vertices = nb;
        fp_immediate_capacity = newcap;
    }
    memcpy(fp_immediate_vertices, verts, (size_t)count * FP_VERTEX_BYTES);
    fp_immediate_mode = mode;
    fp_immediate_count = count;
    fp_immediate_active = true;
    fp_flush_immediate();
    fp_immediate_active = false;
}

// 回放客户端数组绘制：恢复录制时的数组状态，走既有绘制链
// （QUADS 展开 / 默认 shader / 纹理刷新全部复用，与编译期路径一致）
static void fp_dl_play_client_draw(const fp_dl_client_snapshot_t* snap, bool uv1_touched,
                                   GLenum mode, GLint first,
                                   GLsizei count, bool indexed, GLenum itype,
                                   GLuint indices_ebo, GLintptr indices_off,
                                   const void* indices_cpu, uint32_t indices_len,
                                   const void* data) {
    if(!current_context || !snap) return;

    fp_dl_client_snapshot_t save;
    fp_dl_save_client_state(&save);
    bool save_color_active = fp_client_color_active;
    bool save_uv1_active = fp_client_uv1_active;
    // MathCode: 2026-08-11 GUI 变色修复——回放绘制期间 touched 由快照数据
    // 决定（录制时若设置了 unit1 指针则 lightmap 有效），结束后恢复进入值。
    bool save_touched = fp_client_texcoord1_touched;
    fp_client_texcoord1_touched = uv1_touched &&
                                  snap->texcoord1_size > 0 && snap->texcoord1_off >= 0;
    // ITEM/OLDMODEL 格式判别依赖 normal_touched：回放时由快照恢复该标记，
    // 否则 GUI 箱子（无缓存时）永远得不到 uGuiLighting/法线绑定。
    bool save_normal_touched = fp_client_normal_touched;
    fp_client_normal_touched = snap->normal_enabled && snap->normal_off >= 0;

    // 应用录制快照
    if(snap->vertex_abo == 0) {
        fp_client_vertex_ptr = data;
        fp_client_vertex_abo = 0;
        fp_client_texcoord_ptr = (snap->texcoord_enabled && snap->texcoord_off >= 0 && data)
                                     ? (const uint8_t*)data + snap->texcoord_off : NULL;
        fp_client_texcoord_abo = 0;
        fp_client_texcoord1_ptr = (snap->texcoord1_size > 0 && snap->texcoord1_off >= 0 && data)
                                      ? (const uint8_t*)data + snap->texcoord1_off : NULL;
        fp_client_texcoord1_abo = 0;
        fp_client_color_ptr = (snap->color_enabled && snap->color_off >= 0 && data)
                                  ? (const uint8_t*)data + snap->color_off : NULL;
        fp_client_color_abo = 0;
        fp_client_normal_ptr = (snap->normal_enabled && snap->normal_off >= 0 && data)
                                   ? (const uint8_t*)data + snap->normal_off : NULL;
        fp_client_normal_abo = 0;
    } else {
        fp_client_vertex_ptr = (const void*)(intptr_t)snap->vertex_off;
        fp_client_vertex_abo = snap->vertex_abo;
        fp_client_texcoord_ptr = (const void*)(intptr_t)snap->texcoord_off;
        fp_client_texcoord_abo = snap->texcoord_abo;
        fp_client_texcoord1_ptr = (const void*)(intptr_t)snap->texcoord1_off;
        fp_client_texcoord1_abo = snap->texcoord1_abo;
        fp_client_color_ptr = (const void*)(intptr_t)snap->color_off;
        fp_client_color_abo = snap->color_abo;
        fp_client_normal_ptr = (const void*)(intptr_t)snap->normal_off;
        fp_client_normal_abo = snap->normal_abo;
    }
    fp_client_vertex_enabled = snap->vertex_enabled;
    fp_client_vertex_size = snap->vertex_size;
    fp_client_vertex_type = snap->vertex_type;
    fp_client_vertex_stride = snap->vertex_stride;
    fp_client_texcoord_enabled = snap->texcoord_enabled;
    fp_client_texcoord_size = snap->texcoord_size;
    fp_client_texcoord_type = snap->texcoord_type;
    fp_client_texcoord_stride = snap->texcoord_stride;
    fp_client_texcoord1_enabled = snap->texcoord1_enabled;
    fp_client_texcoord1_size = snap->texcoord1_size;
    fp_client_texcoord1_type = snap->texcoord1_type;
    fp_client_texcoord1_stride = snap->texcoord1_stride;
    fp_client_color_enabled = snap->color_enabled;
    fp_client_color_size = snap->color_size;
    fp_client_color_type = snap->color_type;
    fp_client_color_stride = snap->color_stride;
    fp_client_normal_enabled = snap->normal_enabled;
    fp_client_normal_type = snap->normal_type;
    fp_client_normal_stride = snap->normal_stride;

    GLint old_eab = 0;
    bool restore_eab = false;
    if(indexed) {
        if(indices_ebo != 0) {
            // 源 EBO 直通
            es3_functions.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &old_eab);
            es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices_ebo);
            restore_eab = true;
            glDrawElements(mode, count, itype, (const void*)(intptr_t)indices_off);
        } else if(indices_cpu && indices_len > 0) {
            // GLES 禁止客户端索引指针：上传到内部 scratch EBO
            es3_functions.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &old_eab);
            if(fp_index_ebo != 0) {
                es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, fp_index_ebo);
                if((GLsizeiptr)indices_len > fp_index_ebo_cap) {
                    es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)indices_len,
                                               indices_cpu, GL_STREAM_DRAW);
                    fp_index_ebo_cap = (GLsizeiptr)indices_len;
                } else {
                    es3_functions.glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0,
                                                  (GLsizeiptr)indices_len, indices_cpu);
                }
                restore_eab = true;
                glDrawElements(mode, count, itype, NULL);
            } else {
                glDrawElements(mode, count, itype, indices_cpu);
            }
        } else {
            glDrawElements(mode, count, itype, NULL);
        }
    } else {
        glDrawArrays(mode, first, count);
    }
    if(restore_eab) {
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)old_eab);
    }

    // 恢复调用前的客户端数组状态
    fp_dl_restore_client_state(&save);
    fp_client_color_active = save_color_active;
    fp_client_uv1_active = save_uv1_active;
    fp_client_texcoord1_touched = save_touched;
    fp_client_normal_touched = save_normal_touched;
}

// ---- 显示列表批量回放：几何缓存与状态摊分 ----

// 读取客户端索引元素（与录制端允许的类型一致）
static uint32_t fp_dl_read_idx(const void* src, GLenum type, GLsizei i) {
    if(!src) return 0;
    switch(type) {
        case GL_UNSIGNED_BYTE:  return ((const uint8_t*)src)[i];
        case GL_UNSIGNED_SHORT: return ((const uint16_t*)src)[i];
        case GL_UNSIGNED_INT:   return ((const uint32_t*)src)[i];
        default:                return 0;
    }
}

// MathCode 2026-10-04：帧首重置跨帧残留的 lightmap 快照（eglSwapBuffers 调用）。
// 帧首天空/云 DL 消费上帧手持 mc2f 残留 (0,240) → 天空灰/白云黑；清后帧首
// 快照无效，天空/云 uselm=0 满亮（vanilla 语义）。生物/掉落物渲染前 MC 都会
// 重新 setLightmap，不受影响。
#if LTW_ENABLE_PROBES
unsigned fp_tex_trace_seq(void) { return ltw_tex_trace_frame; }
#endif

void fp_frame_reset_lightmap(void) {
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace) {
        ltw_tex_trace_frame++;
        LTW_ERROR_PRINTF("[GTR] frame %u en0=%d en1=%d act=0x%x tex0=%u prog=%u",
                         ltw_tex_trace_frame, fp_texture_enabled[0] ? 1 : 0,
                         fp_texture_enabled[1] ? 1 : 0,
                         (unsigned)fp_active_texture, (unsigned)fp_bound_texture,
                         current_context ? (unsigned)current_context->program : 0u);
    }
#endif
    fp_multi_lm_valid = false;
    fp_cur_lm_valid = false;
    // 不要清 fp_gui_lm_valid：HUD/快捷栏物品在 Zalith+OptiFine 下不会发
    // setLightmap(240,240)，依赖 GUI 满亮镜像保持粘性。清掉后正交 GUI 物品
    // 会落入世界 fp_cur_lm_valid 分支，随昼夜/天气光照变暗（935386e 回归）。
    fp_last_lightmap_uv_valid = false;
    fp_last_lightmap_uv_snap[0] = 0.0f;
    fp_last_lightmap_uv_snap[1] = 0.0f;
}

// 进入显示列表批量回放：保存应用 GL 状态，绑定默认 program / 私有 VAO /
// unit0 纹理。调用方必须配对调用 fp_end_dl_replay。
static bool fp_begin_dl_replay(void) {
    fp_ensure_program();
    if(!fp_program || !fp_vao) return false;
    dl_saved_vao = (GLint)fp_bound_vao;
    dl_saved_abo = current_context ? (GLint)current_context->bound_buffers[0] : 0;
    if(fp_app_eab_bound)
        es3_functions.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &dl_saved_eab);
    else
        dl_saved_eab = 0;
    dl_saved_program = current_context ? (GLint)current_context->program : 0;

    // 固定管线只消费 unit0 的纹理；先记录应用的活动单元与 unit0 绑定
    // （CPU 跟踪，避免每个 glCallList 都向驱动做 2 次同步查询）
    if(!fp_bound_texture_valid) fp_refresh_bound_texture();
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace &&
       (!fp_texture_enabled[0] ||
        (current_context && current_context->program != 0))) {
        LTW_ERROR_PRINTF("[GTR] dlbegin en0=%d act=0x%x tex0=%u prog=%u f%d",
                         fp_texture_enabled[0] ? 1 : 0,
                         (unsigned)fp_active_texture, (unsigned)fp_bound_texture,
                         current_context ? (unsigned)current_context->program : 0u,
                         (int)ltw_tex_trace_frame);
    }
#endif
    dl_saved_active_tex = (GLint)fp_active_texture;
    dl_saved_bound_tex = (GLint)fp_bound_texture;
    dl_saved_texture_valid = (fp_bound_texture != 0);
    dl_saved_texture_enabled = fp_texture_enabled[0];
    dl_saved_single_channel = fp_bound_single_channel;
    dl_saved_bound_tex1 = (GLint)fp_bound_texture1;
    dl_saved_texture1_enabled = fp_texture_enabled[1];
    dl_saved_texture2_enabled = fp_texture_enabled[2];
    dl_saved_tex1_color = fp_bound_texture1_color_tex;
    // 实体显示列表段无 per-vertex unit1 坐标（桌面固定管线同样如此）：
    // 用最近一次方块渲染的首顶点 lightmap UV 做常量采样，实体整体亮度
    // 随场景昼夜变化（生物/玩家/掉落物模型；受伤红闪走 uLightTint 模拟，
    // 常量 lightmap 乘在其后，与原版 unit2 MODULATE 顺序一致）。
    // MathCode: 2026-08-11 掉落物闪烁根因修复——不依赖 fp_texture_enabled[1]
    // （桌面语义 unit1 纹理启用持久，MC 从不管理；见 fp_set_default_uniforms）。
    fp_client_uv1_active = false;
    // MathCode 2026-10-04【GUI 段 DL 满亮】：unit1 disabled（GUI 段，如
    // GuiInventory 玩家模型）时 DL 回放不套 lightmap——vanilla GUI 实体走
    // enableGUIStandardItemLighting 满亮，不该跟随世界昼夜（game21 实锤：
    // 玩家模型随天黑变暗）。世界段（enabled）行为不变。
    if(fp_lightmap_enabled()) {
        fp_lightmap_const_active = (fp_last_lightmap_uv_valid &&
                                    fp_bound_texture1 != 0);
    } else {
        fp_lightmap_const_active = false;
    }
    // MathCode: mc2f 一次性消费——multiTexCoord2f(GL_TEXTURE1) 是"每个实体
    // 渲染前"的真实光照，只对本实体段有效。若不消费，天空/云的回放会捡走
    // 上一个实体的光照值，白天跟着实体渲染节奏高频闪（lg29 实锤）。
    fp_lightmap_const_active = fp_lightmap_const_active || fp_multi_lm_valid;
    if(fp_multi_lm_valid) {
        fp_last_lightmap_uv_snap[0] = fp_multi_lm_uv[0] / 16.0f;
        fp_last_lightmap_uv_snap[1] = fp_multi_lm_uv[1] / 16.0f;
        fp_last_lightmap_uv_valid = true;
        fp_multi_lm_valid = false;  // 消费后失效，非实体段不得复用
    }
    // MathCode 2026-12-17 GUI 箱子盖黑根因修复——正交投影（GUI）里的 DL
    // 物品/实体恒为满亮。此处快照是上一笔世界实体留下的 (0,240)（夜间
    // lightmap 暗角 ≈0.17），箱子第一段（盖）会在 GUI 里被它压暗，而后续
    // 段（锁扣/箱体）因 unit1 disabled 又满亮 → 同一图标一半黑一半过亮。
    // 原版 GUI 物品从不采样世界光照；直接禁用常量 lightmap 并丢弃跨段值。
    if(fp_is_orthographic_projection()) {
        fp_lightmap_const_active = false;
        fp_multi_lm_valid = false;
    }
#if LTW_ENABLE_PROBES
    // MathCode: 生物黑闪诊断——实体 DL 回放的常量 lightmap 快照值
    if(ltw_lightmap_trace) {
        LTW_ERROR_PRINTF("[LMT] dlent const=%d uv=[%.3f %.3f] valid=%d tex1=%u en=%d gui=%d",
                         fp_lightmap_const_active ? 1 : 0,
                         fp_last_lightmap_uv_snap[0], fp_last_lightmap_uv_snap[1],
                         fp_last_lightmap_uv_valid ? 1 : 0,
                         fp_bound_texture1, fp_lightmap_enabled() ? 1 : 0,
                         fp_is_orthographic_projection() ? 1 : 0);
    }
#endif

    fp_raw_use_program(fp_program);
    if(current_context) current_context->program = fp_program;
    fp_gl_bind_vao(fp_vao);
    fp_invalidate_attr_cache();
    dl_current_vao = fp_vao;
    dl_replay_dirty = true;
    dl_last_uuse_color = !fp_client_color_active; // 强制首次缓存绘制重设 uUseColor
    dl_last_uv1_active = false;
    dl_last_lighting_revision = 0;
    fp_gui_item_shading_active = false;
    dl_last_gui_shading = false;
    return true;
}

// 退出批量回放：一次性恢复应用状态（纹理 / VAO / EAB / ABO / program）。
static void fp_end_dl_replay(void) {
    // unit1 绑定/使能也可能被列表内 glBindTexture/glEnable(GL_TEXTURE_2D)
    // 改写；先还原 unit1 的真实绑定与 CPU 跟踪，再还原 unit0。
    es3_functions.glActiveTexture(GL_TEXTURE1);
    es3_functions.glBindTexture(GL_TEXTURE_2D, (GLuint)dl_saved_bound_tex1);
    fp_bound_texture1 = (GLuint)dl_saved_bound_tex1;
    fp_bound_texture1_color_tex = dl_saved_tex1_color;
    fp_texture_enabled[1] = dl_saved_texture1_enabled;
    fp_texture_enabled[2] = dl_saved_texture2_enabled;
    // 无论录制前是否绑定了纹理都必须还原：录制前为 0 时若跳过恢复，
    // 列表最后一次绑定会留在 unit0，而 fp_bound_texture 仍记 0/旧值，
    // 后续固定管线绘制判定 uUseTex=0 → 水/手整片纯白。
    es3_functions.glActiveTexture(GL_TEXTURE0);
    es3_functions.glBindTexture(GL_TEXTURE_2D, (GLuint)dl_saved_bound_tex);
    fp_bound_texture = (GLuint)dl_saved_bound_tex; // unit0 绑定已还原，同步跟踪
    fp_bound_texture_valid = true;
    fp_bound_single_channel = dl_saved_single_channel;
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace && fp_texture_enabled[0] != dl_saved_texture_enabled) {
        LTW_ERROR_PRINTF("[GTR] dlend restore en0 %d->%d f%d",
                         fp_texture_enabled[0] ? 1 : 0,
                         dl_saved_texture_enabled ? 1 : 0,
                         (int)ltw_tex_trace_frame);
    }
#endif
    fp_texture_enabled[0] = dl_saved_texture_enabled;
#if LTW_ENABLE_PROBES
    if(ltw_tex_trace &&
       (!fp_texture_enabled[0] || !dl_saved_texture_enabled)) {
        LTW_ERROR_PRINTF("[GTR] dlend en0=%d act=0x%x tex0=%u f%d",
                         fp_texture_enabled[0] ? 1 : 0,
                         (unsigned)dl_saved_active_tex, (unsigned)dl_saved_bound_tex,
                         (int)ltw_tex_trace_frame);
    }
#endif
    es3_functions.glActiveTexture((GLenum)dl_saved_active_tex);
    // 同步内部活动单元跟踪，避免后续 glBindTexture 的刷新判断用旧值
    fp_active_texture = (GLenum)dl_saved_active_tex;
    // EAB 属于 VAO：先切回应用 VAO（含默认 VAO 0）再恢复 EAB，
    // 避免把 EAB 写进私有 fp_vao
    if(dl_saved_vao != 0) {
        fp_gl_bind_vao((GLuint)dl_saved_vao);
    } else {
        fp_gl_bind_vao(0);
    }
    dl_current_vao = (GLuint)dl_saved_vao;
    es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)dl_saved_eab);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)dl_saved_abo);
    if(dl_saved_program == 0) {
        // 默认 program 粘性保持：实际仍绑 fp_program，逻辑 program 回到 0
        if(current_context) current_context->program = 0;
    } else if((GLint)fp_program != dl_saved_program) {
        fp_raw_use_program((GLuint)dl_saved_program);
        if(current_context) current_context->program = (GLuint)dl_saved_program;
    }
    fp_invalidate_attr_cache();
    // MathCode: 2026-08-11 GUI 灰色修复——实体段结束必须清除常量 lightmap，
    // 否则 const_active 残留到 GUI 矩形（客户端数组绘制，touched=0 无 uv1），
    // uselightmap 落到 const 分支（2）→ GUI 整体被 lightmap 调制变灰。
    // 实体段内（begin..end 之间）的 fallback/缓存绘制仍正常使用 const。
    fp_lightmap_const_active = false;
    // 缓存绘制直接读 fp_gui_item_shading_active 设 uniform；段结束清零，
    // 防止 GUI 物品光照泄漏到段外的即时模式/普通矩形。
    fp_gui_item_shading_active = false;
    dl_last_gui_shading = false;
    dl_last_uv1_active = false;
    dl_last_lighting_revision = 0;
    fp_client_uv1_active = false;
}

// 为 CLIENT_DRAW op 建立回放缓存（仅 CPU 快照路径）。录制后的顶点/索引
// 不可变，这里一次性上传到私有 VBO/EBO 并定型 VAO；GL_QUADS 在缓存期
// 展开为三角形索引，回放直接 glDrawElements。
// 返回 true 表示缓存可用；false 表示该 op 需走既有回放路径。
static bool fp_dl_build_client_cache(dl_op_entry_t* op, const dl_client_draw_payload_t* p) {
    if(!op || !p || !current_context) return false;
    // VBO 直通 / 源 EBO 路径不缓存：数据可能在应用侧更新，保持既有语义
    if(p->snap.vertex_abo != 0 || p->indices_ebo != 0) return false;
    if(p->vertex_len == 0 || p->count <= 0) return false;
    if((size_t)p->vertex_off + (size_t)p->vertex_len > (size_t)op->size) return false;

    const fp_dl_client_snapshot_t* snap = &p->snap;
    const uint8_t* base = op->data;
    const void* vdata = base + p->vertex_off;
    size_t tsize = fp_type_bytes(snap->vertex_type);
    size_t vsize = snap->vertex_stride ? (size_t)snap->vertex_stride
                                       : (size_t)snap->vertex_size * tsize;
    if(vsize == 0) return false;
    GLintptr uv1_off = -1;
    bool use_uv1 = p->texcoord1_touched &&
                   fp_dl_snapshot_uv1_offset(snap, vsize, &uv1_off);

    GLuint vao = 0, vbo = 0, ebo = 0;
    es3_functions.glGenVertexArrays(1, &vao);
    if(vao == 0) return false;
    es3_functions.glGenBuffers(1, &vbo);
    if(vbo == 0) { es3_functions.glDeleteVertexArrays(1, &vao); return false; }

    GLenum draw_mode = p->mode;
    GLsizei draw_count = p->count;
    GLsizei draw_first = p->first;
    GLenum draw_itype = GL_UNSIGNED_INT;
    uint32_t* expanded = NULL;
    bool ok = false;

    fp_gl_bind_vao(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    es3_functions.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)p->vertex_len, vdata, GL_STATIC_DRAW);

    es3_functions.glEnableVertexAttribArray(FP_ATTR_POS);
    es3_functions.glVertexAttribPointer(FP_ATTR_POS, snap->vertex_size, snap->vertex_type,
                                        GL_FALSE, snap->vertex_stride, NULL);
    if(snap->texcoord_enabled && snap->texcoord_size > 0 && snap->texcoord_off >= 0 &&
       (size_t)snap->texcoord_off < vsize) {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_UV);
        es3_functions.glVertexAttribPointer(FP_ATTR_UV, snap->texcoord_size, snap->texcoord_type,
                                            GL_FALSE, snap->vertex_stride,
                                            (const void*)(intptr_t)snap->texcoord_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_UV);
    }
    if(snap->color_enabled && snap->color_size > 0 && snap->color_off >= 0 &&
       (size_t)snap->color_off < vsize) {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_COLOR);
        es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, snap->color_size, snap->color_type,
                                            GL_TRUE, snap->vertex_stride,
                                            (const void*)(intptr_t)snap->color_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_COLOR);
    }
    // GUI 物品光照与通用固定管线光照：缓存 VAO 必须带逐顶点法线。
    fp_dl_bind_snapshot_normal(snap, vsize);
    // unit1（lightmap）坐标：缓存 VAO 也必须绑定 FP_ATTR_UV1，否则带
    // 逐顶点光照的显示列表绘制会退回无 lightmap（夜间全亮）。
    if(use_uv1) {
        GLsizei uv1stride = snap->vertex_stride ? snap->vertex_stride : (GLsizei)vsize;
        es3_functions.glEnableVertexAttribArray(FP_ATTR_UV1);
        es3_functions.glVertexAttribPointer(FP_ATTR_UV1, snap->texcoord1_size,
                                            snap->texcoord1_type, GL_FALSE, uv1stride,
                                            (const void*)(intptr_t)uv1_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_UV1);
    }

    if(p->indexed) {
        if(p->indices_len == 0 || (size_t)p->indices_off + (size_t)p->indices_len > (size_t)op->size) {
            goto fail;
        }
        const void* idata = base + p->indices_off;
        if(fp_type_bytes(p->itype) == 0) goto fail;
        if(p->mode == GL_QUADS && p->count >= 4 && (p->count & 3) == 0) {
            // 索引 QUADS：读取源索引并展开为三角形
            GLsizei quads = p->count >> 2;
            GLsizei tri = quads * 6;
            expanded = (uint32_t*)malloc((size_t)tri * sizeof(uint32_t));
            if(!expanded) goto fail;
            for(GLsizei q = 0; q < quads; q++) {
                uint32_t a = fp_dl_read_idx(idata, p->itype, q * 4 + 0);
                uint32_t b = fp_dl_read_idx(idata, p->itype, q * 4 + 1);
                uint32_t c = fp_dl_read_idx(idata, p->itype, q * 4 + 2);
                uint32_t d = fp_dl_read_idx(idata, p->itype, q * 4 + 3);
                uint32_t* t = expanded + q * 6;
                t[0] = a; t[1] = b; t[2] = c;
                t[3] = a; t[4] = c; t[5] = d;
            }
            draw_mode = GL_TRIANGLES;
            draw_count = tri;
            draw_itype = GL_UNSIGNED_INT;
        } else {
            draw_mode = p->mode;
            draw_count = p->count;
            draw_itype = p->itype;
        }
    } else if(p->mode == GL_QUADS && p->count >= 4 && (p->count & 3) == 0) {
        // 非索引 QUADS：first..first+count-1 展开为三角形索引
        GLsizei quads = p->count >> 2;
        GLsizei tri = quads * 6;
        expanded = (uint32_t*)malloc((size_t)tri * sizeof(uint32_t));
        if(!expanded) goto fail;
        for(GLsizei q = 0; q < quads; q++) {
            uint32_t a = (uint32_t)(p->first + q * 4 + 0);
            uint32_t b = (uint32_t)(p->first + q * 4 + 1);
            uint32_t c = (uint32_t)(p->first + q * 4 + 2);
            uint32_t d = (uint32_t)(p->first + q * 4 + 3);
            uint32_t* t = expanded + q * 6;
            t[0] = a; t[1] = b; t[2] = c;
            t[3] = a; t[4] = c; t[5] = d;
        }
        draw_mode = GL_TRIANGLES;
        draw_count = tri;
        draw_itype = GL_UNSIGNED_INT;
    } else {
        draw_mode = p->mode;
        draw_count = p->count;
        draw_first = p->first;
    }

    // 上传索引（展开路径用 expanded，其余用录制时的原数据）
    if(p->indexed || expanded) {
        const void* idata = expanded;
        GLsizeiptr isize = (GLsizeiptr)draw_count * (GLsizeiptr)sizeof(uint32_t);
        if(!expanded) {
            idata = base + p->indices_off;
            isize = (GLsizeiptr)p->indices_len;
        }
        es3_functions.glGenBuffers(1, &ebo);
        if(ebo == 0) goto fail;
        es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER, isize, idata, GL_STATIC_DRAW);
    }

    ok = true;

fail:
    // ok=true 时是正常收尾（无 goto 到此），ok=false 时是错误清理路径
    if(expanded) free(expanded);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)dl_saved_abo);
    fp_gl_bind_vao(0);
    if(!ok) {
        if(ebo) es3_functions.glDeleteBuffers(1, &ebo);
        es3_functions.glDeleteBuffers(1, &vbo);
        es3_functions.glDeleteVertexArrays(1, &vao);
        return false;
    }
    op->cache_vao = vao;
    op->cache_vbo = vbo;
    op->cache_ebo = ebo;
    op->cache_mode = draw_mode;
    op->cache_count = draw_count;
    op->cache_first = draw_first;
    op->cache_itype = draw_itype;
    op->cache_indexed = (ebo != 0) ? 1 : 0;
    op->cache_valid = 1;
    op->cache_ctx = current_context;
    return true;
}

// 快照是否为带法线的 GUI 物品模型（ITEM 28B 或 OLDMODEL 24B）。
// 只判格式；光照状态（正交投影 + GUI 光照参数）由调用方另行确认。
static bool fp_dl_gui_shaded_snapshot(const fp_dl_client_snapshot_t* s) {
    if(!s) return false;
    size_t tsize = fp_type_bytes(s->vertex_type);
    size_t vsize = s->vertex_stride ? (size_t)s->vertex_stride
                                    : (size_t)s->vertex_size * tsize;
    if(vsize == 0 || !s->vertex_enabled || !s->texcoord_enabled ||
       !s->normal_enabled || s->normal_type != GL_BYTE ||
       s->vertex_size != 3 || s->vertex_type != GL_FLOAT ||
       s->texcoord_size != 2 || s->texcoord_type != GL_FLOAT ||
       s->normal_stride != s->vertex_stride || s->normal_off < 0 ||
       (size_t)s->normal_off + 3 > vsize) return false;
    bool item = s->vertex_stride == 28 && s->texcoord_off == 16 &&
                s->normal_off == 24 && s->color_enabled && s->color_size == 4 &&
                s->color_type == GL_UNSIGNED_BYTE && s->color_off == 12;
    bool model = s->vertex_stride == 24 && s->texcoord_off == 12 &&
                 s->normal_off == 20;
    return item || model;
}

// 批量回放 CLIENT_DRAW op：命中缓存时只 bind VAO + draw；首次回放建立缓存；
// 无法缓存（VBO 直通 / OOM）时挂起批量状态，走既有完整绑定路径。
// data/idx 为执行端已做越界校验的数据指针，回退路径直接复用。
static void fp_dl_play_client_cached(dl_op_entry_t* op, const dl_client_draw_payload_t* p,
                                     const void* data, const void* idx) {
    if(!current_context || !op || !p) return;
    if(!op->cache_valid || op->cache_ctx != (const void*)current_context) {
        if(!fp_dl_build_client_cache(op, p)) {
            // 挂起批量状态：旧路径自行绑定/绘制/解绑，再重新进入批量
            dl_replay_active = false;
            fp_end_dl_replay();
            fp_dl_play_client_draw(&p->snap, p->texcoord1_touched != 0,
                                   p->mode, p->first, p->count, p->indexed, p->itype,
                                   p->indices_ebo, p->indices_src_off, idx, p->indices_len, data);
            dl_replay_active = fp_begin_dl_replay();
            return;
        }
        // MathCode: 缓存构建内部绑定过临时 VAO，结束后实际绑定为 0，
        // 清掉跟踪值，下面按需重新绑定 cache_vao。
        dl_current_vao = 0;
    }

    // uUseColor 由客户端颜色数组是否启用决定；判断条件必须与缓存构建端
    // （fp_dl_build_client_cache）完全一致，否则颜色偏移非法时 uUseColor=1
    // 但颜色 attribute 已被禁用，shader 会读到 (0,0,0,1) 的脏值
    size_t tsize = fp_type_bytes(p->snap.vertex_type);
    size_t vsize = p->snap.vertex_stride ? (size_t)p->snap.vertex_stride
                                         : (size_t)p->snap.vertex_size * tsize;
    bool use_color = p->snap.color_enabled && p->snap.color_size > 0 && p->snap.color_off >= 0 &&
                     vsize != 0 && (size_t)p->snap.color_off < vsize;
    bool use_uv1 = p->texcoord1_touched != 0 &&
                   fp_dl_snapshot_uv1_offset(&p->snap, vsize, NULL);
    // GUI 物品光照：缓存 VAO 已绑定法线，这里按当前投影/光照状态决定
    // uGuiLighting；状态变化必须重设 uniforms（否则沿用上一笔的开关）。
    bool gui_shading = fp_dl_gui_shaded_snapshot(&p->snap) && fp_gui_standard_lighting();
#if LTW_ENABLE_PROBES
    if(ltw_lightmap_trace && gui_shading) {
        static int gui_dl_trace_cnt = 0;
        if(gui_dl_trace_cnt++ < 40)
            LTW_ERROR_PRINTF("[GUILIT] dl count=%d stride=%d noff=%ld u0off=%ld",
                             p->count, p->snap.vertex_stride,
                             (long)p->snap.normal_off, (long)p->snap.texcoord_off);
    }
#endif
    bool uv1_changed = (use_uv1 != dl_last_uv1_active);
    bool lighting_changed = (fp_lighting_revision != dl_last_lighting_revision);
    fp_client_uv1_active = use_uv1;
    if(dl_replay_dirty || use_color != dl_last_uuse_color ||
       gui_shading != dl_last_gui_shading || uv1_changed || lighting_changed) {
        fp_client_color_active = use_color;
        fp_gui_item_shading_active = gui_shading;
        fp_draw_nofarclip = false;
        fp_set_default_uniforms();
        dl_last_uuse_color = use_color;
        dl_last_gui_shading = gui_shading;
        dl_last_uv1_active = use_uv1;
        dl_last_lighting_revision = fp_lighting_revision;
        dl_replay_dirty = false;
    }
    // 缓存 VAO 没绑法线时，固定管线光照使用当前法线状态（桌面语义），
    // 而不是依赖上下文里上一次遗留的 generic attribute 值。
    if(fp_lighting_enabled && !gui_shading &&
       !fp_dl_snapshot_normal_bindable(&p->snap, vsize, NULL, NULL)) {
        es3_functions.glVertexAttrib3f(FP_ATTR_NORMAL,
                                       fp_current_normal[0],
                                       fp_current_normal[1],
                                       fp_current_normal[2]);
    }

    if(dl_current_vao != op->cache_vao) {
        fp_gl_bind_vao(op->cache_vao);
        dl_current_vao = op->cache_vao;
    }
    if(op->cache_indexed) {
        es3_functions.glDrawElements(op->cache_mode, op->cache_count, op->cache_itype, NULL);
    } else {
        es3_functions.glDrawArrays(op->cache_mode, op->cache_first, op->cache_count);
    }
    // MathCode: 不再每 op 切回 fp_vao；列表结束/遇到非缓存路径时再恢复，
    // 生物密集场景每个缓存 op 省一次 VAO 绑定。
}

// ---- 整表合并（LTW_DL_MERGE）----
// 只在“整个列表全部是可缓存的 CLIENT_DRAW op、且顶点格式完全一致、中间
// 没有任何纹理/开关/嵌套/即时模式 op”时启用。满足条件就把所有顶点拼进
// 一个大 VBO、索引拼进一个大 EBO，回放一次 glDrawElements；不满足就完全
// 走原来的每 op 缓存路径。
static bool fp_dl_merge_mode_supported(GLenum mode) {
    return mode == GL_QUADS || mode == GL_TRIANGLES;
}

static bool fp_dl_merge_op_cacheable(const dl_op_entry_t* op, const dl_client_draw_payload_t* p) {
    if(!op || !p || op->type != DL_OP_CLIENT_DRAW || op->size < sizeof(*p)) return false;
    if(p->snap.vertex_abo != 0 || p->snap.texcoord_abo != 0 || p->snap.color_abo != 0) return false;
    // 整表合并缓存不绑定 FP_ATTR_UV1；带 unit1 光照坐标的 op 必须走逐 op 缓存。
    if(p->texcoord1_touched) return false;
    if(p->indices_ebo != 0 || p->vertex_len == 0 || p->count <= 0 || p->first != 0) return false;
    if((size_t)p->vertex_off + (size_t)p->vertex_len > (size_t)op->size) return false;
    // 合并 VBO 按 vertex_stride 交错拼接，UV/COLOR 必须与顶点同 stride，
    // 否则合并后的 attribute 偏移全部错位（生物贴图错乱）。
    if(p->snap.texcoord_stride != 0 && p->snap.texcoord_stride != p->snap.vertex_stride) return false;
    if(p->snap.color_stride != 0 && p->snap.color_stride != p->snap.vertex_stride) return false;
    if(p->snap.normal_abo != 0) return false;
    if(p->snap.normal_stride != 0 && p->snap.normal_stride != p->snap.vertex_stride) return false;
    if(p->indexed) {
        if(p->indices_len == 0 || (size_t)p->indices_off + (size_t)p->indices_len > (size_t)op->size) return false;
        if(p->itype != GL_UNSIGNED_BYTE && p->itype != GL_UNSIGNED_SHORT && p->itype != GL_UNSIGNED_INT) return false;
        if((size_t)p->count * fp_type_bytes(p->itype) > (size_t)p->indices_len) return false;
    }
    return true;
}

static bool fp_dl_merge_snapshots_compatible(const fp_dl_client_snapshot_t* a,
                                             const fp_dl_client_snapshot_t* b) {
    return a->vertex_enabled == b->vertex_enabled &&
           a->vertex_size == b->vertex_size &&
           a->vertex_type == b->vertex_type &&
           a->vertex_stride == b->vertex_stride &&
           a->texcoord_enabled == b->texcoord_enabled &&
           a->texcoord_size == b->texcoord_size &&
           a->texcoord_type == b->texcoord_type &&
           a->texcoord_stride == b->texcoord_stride &&
           a->texcoord_off == b->texcoord_off &&
           a->color_enabled == b->color_enabled &&
           a->color_size == b->color_size &&
           a->color_type == b->color_type &&
           a->color_stride == b->color_stride &&
           a->color_off == b->color_off &&
           a->normal_enabled == b->normal_enabled &&
           a->normal_type == b->normal_type &&
           a->normal_stride == b->normal_stride &&
           a->normal_off == b->normal_off;
}

static bool fp_dl_merge_use_color(const fp_dl_client_snapshot_t* s, size_t vsize) {
    return s->color_enabled && s->color_size > 0 && s->color_off >= 0 &&
           vsize != 0 && (size_t)s->color_off < vsize;
}

static bool fp_dl_build_merged_cache(fp_dl_list_t* l) {
    if(!l || !current_context) return false;
    l->merge.attempted = true;
    if(l->op_count < 2) return false;

    const fp_dl_client_snapshot_t* first_snap = NULL;
    size_t vsize = 0;
    size_t total_vertices = 0;
    size_t total_vertex_bytes = 0;
    size_t total_indices = 0;

    // 第一遍：校验整表可合并
    for(uint32_t i = 0; i < l->op_count; i++) {
        const dl_op_entry_t* op = &l->ops[i];
        const dl_client_draw_payload_t* p = (const dl_client_draw_payload_t*)op->data;
        if(!fp_dl_merge_op_cacheable(op, p)) return false;
        if(!fp_dl_merge_mode_supported(p->mode)) return false;
        size_t tsize = fp_type_bytes(p->snap.vertex_type);
        size_t ovsize = p->snap.vertex_stride ? (size_t)p->snap.vertex_stride
                                              : (size_t)p->snap.vertex_size * tsize;
        if(ovsize == 0) return false;
        if(i == 0) {
            first_snap = &p->snap;
            vsize = ovsize;
        } else if(!fp_dl_merge_snapshots_compatible(first_snap, &p->snap)) {
            return false;
        }
        size_t verts = (size_t)p->count;
        if(verts > FP_MAX_VERTICES || total_vertices + verts > FP_MAX_VERTICES) return false;
        if((size_t)p->vertex_len != verts * ovsize) return false;
        if(p->mode == GL_QUADS) {
            if(p->count % 4 != 0) return false;
            total_indices += (verts / 4) * 6;
        } else {
            // MathCode: 三角形列表必须整组对齐，否则跨 op 拼接会把上一条
            // 多余的顶点和下一条顶点凑成错误三角形。
            if(p->count % 3 != 0) return false;
            total_indices += verts;
        }
        if(p->indexed) {
            const uint8_t* src = op->data + p->indices_off;
            for(GLsizei k = 0; k < p->count; k++) {
                if(fp_dl_read_idx(src, p->itype, k) >= (uint32_t)p->count) return false;
            }
        }
        total_vertices += verts;
        total_vertex_bytes += p->vertex_len;
    }
    if(total_vertices == 0 || total_indices == 0 || total_indices > 1024u * 1024u) return false;

    uint8_t* vdata = (uint8_t*)malloc(total_vertex_bytes);
    uint32_t* idata = (uint32_t*)malloc(total_indices * sizeof(uint32_t));
    if(!vdata || !idata) {
        free(vdata);
        free(idata);
        return false;
    }

    size_t v_out = 0;
    size_t i_out = 0;
    GLsizei vbase = 0;
    for(uint32_t i = 0; i < l->op_count; i++) {
        const dl_op_entry_t* op = &l->ops[i];
        const dl_client_draw_payload_t* p = (const dl_client_draw_payload_t*)op->data;
        memcpy(vdata + v_out, op->data + p->vertex_off, p->vertex_len);
        if(p->indexed) {
            const uint8_t* src = op->data + p->indices_off;
            if(p->mode == GL_QUADS) {
                for(GLsizei q = 0; q < p->count; q += 4) {
                    uint32_t a = fp_dl_read_idx(src, p->itype, q + 0);
                    uint32_t b = fp_dl_read_idx(src, p->itype, q + 1);
                    uint32_t c = fp_dl_read_idx(src, p->itype, q + 2);
                    uint32_t d = fp_dl_read_idx(src, p->itype, q + 3);
                    idata[i_out++] = (uint32_t)vbase + a;
                    idata[i_out++] = (uint32_t)vbase + b;
                    idata[i_out++] = (uint32_t)vbase + c;
                    idata[i_out++] = (uint32_t)vbase + a;
                    idata[i_out++] = (uint32_t)vbase + c;
                    idata[i_out++] = (uint32_t)vbase + d;
                }
            } else {
                for(GLsizei k = 0; k < p->count; k++) {
                    idata[i_out++] = (uint32_t)vbase + fp_dl_read_idx(src, p->itype, k);
                }
            }
        } else if(p->mode == GL_QUADS) {
            for(GLsizei q = 0; q < p->count; q += 4) {
                uint32_t a = (uint32_t)vbase + q + 0;
                uint32_t b = (uint32_t)vbase + q + 1;
                uint32_t c = (uint32_t)vbase + q + 2;
                uint32_t d = (uint32_t)vbase + q + 3;
                idata[i_out++] = a;
                idata[i_out++] = b;
                idata[i_out++] = c;
                idata[i_out++] = a;
                idata[i_out++] = c;
                idata[i_out++] = d;
            }
        } else {
            for(GLsizei k = 0; k < p->count; k++) {
                idata[i_out++] = (uint32_t)vbase + (uint32_t)k;
            }
        }
        v_out += p->vertex_len;
        vbase += p->count;
    }
    if(i_out != total_indices) {
        free(vdata);
        free(idata);
        return false;
    }

    GLuint vao = 0, vbo = 0, ebo = 0;
    es3_functions.glGenVertexArrays(1, &vao);
    if(vao == 0) goto fail;
    es3_functions.glGenBuffers(1, &vbo);
    if(vbo == 0) goto fail;
    es3_functions.glGenBuffers(1, &ebo);
    if(ebo == 0) goto fail;

    fp_gl_bind_vao(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    es3_functions.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)total_vertex_bytes, vdata, GL_STATIC_DRAW);

    es3_functions.glEnableVertexAttribArray(FP_ATTR_POS);
    es3_functions.glVertexAttribPointer(FP_ATTR_POS, first_snap->vertex_size, first_snap->vertex_type,
                                        GL_FALSE, first_snap->vertex_stride, NULL);
    if(first_snap->texcoord_enabled && first_snap->texcoord_size > 0 &&
       first_snap->texcoord_off >= 0 && (size_t)first_snap->texcoord_off < vsize) {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_UV);
        es3_functions.glVertexAttribPointer(FP_ATTR_UV, first_snap->texcoord_size, first_snap->texcoord_type,
                                            GL_FALSE, first_snap->vertex_stride,
                                            (const void*)(intptr_t)first_snap->texcoord_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_UV);
    }
    if(first_snap->color_enabled && first_snap->color_size > 0 &&
       first_snap->color_off >= 0 && (size_t)first_snap->color_off < vsize) {
        es3_functions.glEnableVertexAttribArray(FP_ATTR_COLOR);
        es3_functions.glVertexAttribPointer(FP_ATTR_COLOR, first_snap->color_size, first_snap->color_type,
                                            GL_TRUE, first_snap->vertex_stride,
                                            (const void*)(intptr_t)first_snap->color_off);
    } else {
        es3_functions.glDisableVertexAttribArray(FP_ATTR_COLOR);
    }
    // 合并缓存同样要带法线（GUI 物品光照/通用固定管线光照；格式一致已由兼容性检查保证）。
    fp_dl_bind_snapshot_normal(first_snap, vsize);
    l->merge.normal_bound = fp_dl_snapshot_normal_bindable(first_snap, vsize, NULL, NULL);
    // 合并缓存不接受 UV1 快照（fp_dl_merge_op_cacheable 已拒绝）；
    // 新 VAO 默认禁用，显式关闭以防属性状态残留。
    es3_functions.glDisableVertexAttribArray(FP_ATTR_UV1);

    es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    es3_functions.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(total_indices * sizeof(uint32_t)),
                               idata, GL_STATIC_DRAW);

    free(vdata);
    free(idata);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)dl_saved_abo);
    fp_gl_bind_vao(0);
    dl_current_vao = 0;

    l->merge.vao = vao;
    l->merge.vbo = vbo;
    l->merge.ebo = ebo;
    l->merge.draw_count = (GLsizei)total_indices;
    l->merge.use_color = fp_dl_merge_use_color(first_snap, vsize);
    l->merge.gui_shading = fp_dl_gui_shaded_snapshot(first_snap);
    l->merge.valid = true;
    l->merge.ctx = current_context;
    return true;

fail:
    if(ebo) es3_functions.glDeleteBuffers(1, &ebo);
    if(vbo) es3_functions.glDeleteBuffers(1, &vbo);
    if(vao) es3_functions.glDeleteVertexArrays(1, &vao);
    free(vdata);
    free(idata);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)dl_saved_abo);
    fp_gl_bind_vao(0);
    dl_current_vao = 0;
    return false;
}

static bool fp_dl_try_play_merged(fp_dl_list_t* l) {
    if(!l || !current_context || !dl_merge_enabled) return false;
    if(!l->merge.valid || l->merge.ctx != current_context) {
        if(l->merge.attempted) return false;
        if(!fp_dl_build_merged_cache(l)) return false;
    }
    if(l->merge.draw_count <= 0 || !l->merge.vao || !l->merge.ebo) return false;

    fp_client_color_active = l->merge.use_color;
    fp_client_uv1_active = false;
    bool uv1_changed = dl_last_uv1_active;
    bool gui_shading = l->merge.gui_shading && fp_gui_standard_lighting();
    bool lighting_changed = (fp_lighting_revision != dl_last_lighting_revision);
    if(dl_replay_dirty || l->merge.use_color != dl_last_uuse_color ||
       gui_shading != dl_last_gui_shading || uv1_changed || lighting_changed) {
        fp_gui_item_shading_active = gui_shading;
        fp_draw_nofarclip = false;
        fp_set_default_uniforms();
        dl_replay_dirty = false;
        dl_last_uuse_color = l->merge.use_color;
        dl_last_gui_shading = gui_shading;
        dl_last_uv1_active = false;
        dl_last_lighting_revision = fp_lighting_revision;
    }
    if(fp_lighting_enabled && !gui_shading && !l->merge.normal_bound) {
        es3_functions.glVertexAttrib3f(FP_ATTR_NORMAL,
                                       fp_current_normal[0],
                                       fp_current_normal[1],
                                       fp_current_normal[2]);
    }

    // 每次绘制前强制绑定自己的 VAO + EBO（不信任可能过期的跟踪值），
    // 避免用应用侧 VAO（可能没有 EBO）执行 glDrawElements。
    if(dl_current_vao != l->merge.vao) {
        fp_gl_bind_vao(l->merge.vao);
        dl_current_vao = l->merge.vao;
    }
    es3_functions.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, l->merge.ebo);
    es3_functions.glDrawElements(GL_TRIANGLES, l->merge.draw_count, GL_UNSIGNED_INT, NULL);
    return true;
}

static void fp_dl_free_merged(fp_dl_list_t* l) {
    if(!l) return;
    if(l->merge.vao) {
        GLint bound_vao = 0;
        es3_functions.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound_vao);
        if((GLuint)bound_vao == l->merge.vao) {
            fp_gl_bind_vao(0);
            dl_current_vao = 0;
        }
        if(l->merge.ebo) es3_functions.glDeleteBuffers(1, &l->merge.ebo);
        if(l->merge.vbo) es3_functions.glDeleteBuffers(1, &l->merge.vbo);
        es3_functions.glDeleteVertexArrays(1, &l->merge.vao);
    }
    l->merge.vao = l->merge.vbo = l->merge.ebo = 0;
    l->merge.valid = false;
    l->merge.attempted = false;
    l->merge.ctx = NULL;
}

// 释放 op 的回放缓存 GL 对象。缓存句柄非 0 时一定属于当前 context
// （context 重建时 fp_dl_reset_caches 已清零），且调用方保证存在当前
// context（glDeleteLists 等入口均检查 current_context）。
static void fp_dl_free_cache(dl_op_entry_t* op) {
    if(!op || !op->cache_vao) return;
    GLint bound_vao = 0;
    es3_functions.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound_vao);
    if((GLuint)bound_vao == op->cache_vao) {
        fp_gl_bind_vao(0);
        dl_current_vao = 0;
    }
    if(op->cache_ebo) es3_functions.glDeleteBuffers(1, &op->cache_ebo);
    if(op->cache_vbo) es3_functions.glDeleteBuffers(1, &op->cache_vbo);
    es3_functions.glDeleteVertexArrays(1, &op->cache_vao);
    op->cache_vao = 0;
    op->cache_vbo = 0;
    op->cache_ebo = 0;
    op->cache_valid = 0;
    op->cache_ctx = NULL;
}

// EGL context 重建后调用：显示列表 CPU 快照保留，但所有 GL 对象句柄失效，
// 清零后首次回放会在新 context 里重建缓存。
static void fp_dl_reset_caches(void) {
    for(uint32_t i = 0; i < dl_table_cap; i++) {
        fp_dl_list_t* l = dl_table[i];
        if(!l) continue;
        for(uint32_t j = 0; j < l->op_count; j++) {
            dl_op_entry_t* op = &l->ops[j];
            op->cache_vao = 0;
            op->cache_vbo = 0;
            op->cache_ebo = 0;
            op->cache_valid = 0;
            op->cache_ctx = NULL;
        }
        l->merge.vao = l->merge.vbo = l->merge.ebo = 0;
        l->merge.draw_count = 0;
        l->merge.valid = false;
        l->merge.attempted = false;
        l->merge.ctx = NULL;
    }
}

static void fp_dl_execute_op(dl_op_entry_t* op) {
    if(!op || !op->data || op->size == 0) return;
    const uint8_t* payload = op->data;
    switch(op->type) {
        case DL_OP_IMMEDIATE: {
            if(op->size < sizeof(dl_immediate_payload_t)) return;
            const dl_immediate_payload_t* p = (const dl_immediate_payload_t*)payload;
            if((size_t)p->verts_off + (size_t)p->count * FP_VERTEX_BYTES > (size_t)op->size) return;
            fp_dl_play_immediate(p->mode,
                                 (const GLfloat*)((const uint8_t*)payload + p->verts_off),
                                 (GLsizei)p->count);
            break;
        }
        case DL_OP_CLIENT_DRAW: {
            if(op->size < sizeof(dl_client_draw_payload_t)) return;
            const dl_client_draw_payload_t* p = (const dl_client_draw_payload_t*)payload;
            const void* data = NULL;
            const void* idx = NULL;
            if(p->vertex_len > 0 &&
               (size_t)p->vertex_off + (size_t)p->vertex_len <= (size_t)op->size) {
                data = payload + p->vertex_off;
            }
            if(p->indexed && p->indices_len > 0 &&
               (size_t)p->indices_off + (size_t)p->indices_len <= (size_t)op->size) {
                idx = payload + p->indices_off;
            }
            if(dl_replay_active) {
                fp_dl_play_client_cached(op, p, data, idx);
            } else {
                fp_dl_play_client_draw(&p->snap, p->texcoord1_touched != 0,
                                       p->mode, p->first, p->count, p->indexed, p->itype,
                                       p->indices_ebo, p->indices_src_off, idx, p->indices_len, data);
            }
            break;
        }
        case DL_OP_BIND_TEXTURE: {
            if(op->size < sizeof(dl_bind_texture_payload_t)) return;
            const dl_bind_texture_payload_t* p = (const dl_bind_texture_payload_t*)payload;
            if(p->target == GL_TEXTURE_2D) {
                glActiveTexture(p->unit);
                glBindTexture(GL_TEXTURE_2D, p->texture);
                dl_replay_dirty = true; // 纹理绑定已变，绘制前刷新 uniforms
            }
            break;
        }
        case DL_OP_TEXTURE_ENABLE: {
            if(op->size < sizeof(dl_texture_enable_payload_t)) return;
            const dl_texture_enable_payload_t* p = (const dl_texture_enable_payload_t*)payload;
            fp_set_texture_enabled_unit(p->unit, p->enabled != 0);
            dl_replay_dirty = true; // 纹理开关影响 uUseTex/uUseLightMap，绘制前刷新
            break;
        }
        default:
            break;
    }
}

// ---- 显示列表：注册表 / 生命周期 / 执行 ----
// 列表注册表为进程级（与 fixed_pipeline 一致），id 从 1 开始；顶点与客户端
// 数组数据在编译期拷贝，回放不依赖录制时的临时缓冲（MC 的 Tessellator
// ByteBuffer 会被下一个 box 复用，必须快照）。GL 调用均为渲染线程单线程
// 执行，与 fixed_pipeline 其余部分一致，不加锁。

static fp_dl_list_t* dl_lookup(uint32_t id) {
    if(id == 0 || id >= dl_table_cap) return NULL;
    return dl_table[id];
}

static bool dl_table_ensure(uint32_t id) {
    if(id >= DL_MAX_LISTS) return false;
    if(id < dl_table_cap) return true;
    uint32_t ncap = dl_table_cap ? dl_table_cap : 64;
    while(ncap <= id) ncap <<= 1;
    if(ncap > DL_MAX_LISTS) ncap = DL_MAX_LISTS;
    fp_dl_list_t** nt = (fp_dl_list_t**)realloc(dl_table, (size_t)ncap * sizeof(*nt));
    if(!nt) return false;
    memset(nt + dl_table_cap, 0, (size_t)(ncap - dl_table_cap) * sizeof(*nt));
    dl_table = nt;
    dl_table_cap = ncap;
    return true;
}

static fp_dl_list_t* dl_get_or_create(uint32_t id) {
    if(id == 0 || !dl_table_ensure(id)) return NULL;
    if(!dl_table[id]) {
        fp_dl_list_t* l = (fp_dl_list_t*)calloc(1, sizeof(fp_dl_list_t));
        if(!l) return NULL;
        l->id = id;
        dl_table[id] = l;
    }
    dl_table[id]->allocated = true;
    return dl_table[id];
}

static void dl_clear_ops(fp_dl_list_t* l) {
    if(!l) return;
    fp_dl_free_merged(l);
    for(uint32_t i = 0; i < l->op_count; i++) {
        fp_dl_free_cache(&l->ops[i]);
        if(l->ops[i].data) free(l->ops[i].data);
    }
    free(l->ops);
    l->ops = NULL;
    l->op_count = l->op_cap = 0;
    if(dl_total_bytes >= l->bytes) dl_total_bytes -= l->bytes;
    else dl_total_bytes = 0;
    l->bytes = 0;
}

static void dl_free_list(fp_dl_list_t* l) {
    if(!l) return;
    dl_clear_ops(l);
    dl_table[l->id] = NULL;
    free(l);
}

bool dl_is_compiling(void) {
    return dl_compile_depth > 0;
}

bool dl_capture_op(uint32_t type, const void* data, uint32_t size) {
    if(dl_compile_depth <= 0) return false;
    fp_dl_list_t* l = dl_lookup(dl_compile_stack[dl_compile_depth - 1]);
    if(!l || l->failed) return false;
    if(size > DL_OP_CAP || l->bytes + size > DL_LIST_CAP ||
       dl_total_bytes + size > DL_TOTAL_CAP) {
        l->failed = true;
        LTW_ERROR_PRINTF("display list %u: op too large (cap exceeded), list discarded",
                         (unsigned)l->id);
        return false;
    }
    if(l->op_count >= l->op_cap) {
        uint32_t ncap = l->op_cap ? l->op_cap * 2 : 8;
        if(ncap > 4096) ncap = 4096;
        if(ncap <= l->op_cap) {
            l->failed = true;
            return false;
        }
        uint32_t old_count = l->op_count;
        dl_op_entry_t* no = (dl_op_entry_t*)realloc(l->ops, (size_t)ncap * sizeof(dl_op_entry_t));
        if(!no) {
            l->failed = true;
            return false;
        }
        l->ops = no;
        l->op_cap = ncap;
        // MathCode: 扩容后必须把整个新增区域清零，不能只清第一个条目。
        // cache_vao/cache_vbo/cache_ebo 等回放缓存字段未初始化时，
        // dl_clear_ops 清理列表会把垃圾句柄当有效 VAO 删除（诊断日志确认
        // 曾以 vao=1 误删内部私有 fp_vao），导致此后每次绑定 fp_vao 都生成
        // GL_INVALID_OPERATION(0x502)，并连锁刷出数万行 "stale 0x502"
        // （Post render 1282 的根因）。
        memset(&l->ops[old_count], 0, (size_t)(ncap - old_count) * sizeof(dl_op_entry_t));
    }
    uint8_t* buf = NULL;
    if(size > 0) {
        buf = (uint8_t*)malloc(size);
        if(!buf) {
            l->failed = true;
            return false;
        }
        if(data) memcpy(buf, data, size);
        else memset(buf, 0, size); // 防御：无数据时零初始化，避免未定义内容
    }
    l->ops[l->op_count].type = type;
    l->ops[l->op_count].size = size;
    l->ops[l->op_count].data = buf;
    l->op_count++;
    l->bytes += size;
    dl_total_bytes += size;
    return true;
}

// 编译期 glBindTexture / GL_TEXTURE_2D 开关：只记录，不立即生效
void fp_dl_capture_bind_texture(GLenum target, GLuint texture) {
    if(!dl_is_compiling() || target != GL_TEXTURE_2D) return;
    GLint unit = GL_TEXTURE0;
    es3_functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    dl_bind_texture_payload_t p;
    p.target = target;
    p.texture = texture;
    p.unit = (GLenum)unit;
    dl_capture_op(DL_OP_BIND_TEXTURE, &p, sizeof(p));
}

void fp_dl_capture_texture_enable(bool enabled) {
    if(!dl_is_compiling()) return;
    GLint unit = GL_TEXTURE0;
    es3_functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    dl_texture_enable_payload_t p;
    memset(&p, 0, sizeof(p));
    p.enabled = enabled ? 1 : 0;
    p.unit = (GLenum)unit;
    dl_capture_op(DL_OP_TEXTURE_ENABLE, &p, sizeof(p));
}

GLuint dl_gen(GLsizei range) {
    if(range <= 0) return 0;
    uint32_t need = (uint32_t)range;
    if(need >= DL_MAX_LISTS) return 0;
    uint32_t start = dl_next_hint;
    if(start == 0 || start + need > DL_MAX_LISTS) start = 1;
    uint32_t scanned = 0;
    while(scanned < DL_MAX_LISTS) {
        bool free_run = true;
        for(uint32_t i = 0; i < need; i++) {
            fp_dl_list_t* l = dl_lookup(start + i);
            if(l && l->allocated) {
                free_run = false;
                break;
            }
        }
        if(free_run) {
            uint32_t created = 0;
            for(uint32_t i = 0; i < need; i++) {
                if(!dl_get_or_create(start + i)) break;
                created++;
            }
            if(created == need) {
                dl_next_hint = start + need;
                return start;
            }
            // 创建中途失败（OOM）：回滚已保留的槽位，避免泄漏
            for(uint32_t i = 0; i < created; i++) {
                fp_dl_list_t* l = dl_lookup(start + i);
                if(l) {
                    l->allocated = false;
                    if(!l->compiled && !l->pending_delete && l->exec_count == 0) {
                        dl_free_list(l);
                    }
                }
            }
            return 0;
        }
        start++;
        if(start + need > DL_MAX_LISTS) start = 1;
        scanned++;
    }
    return 0;
}

void dl_new(GLuint list, GLenum mode) {
    if(list == 0) return;
    if(mode != GL_COMPILE && mode != GL_COMPILE_AND_EXECUTE) {
        LTW_ERROR_PRINTF("display list: glNewList(%u) with unsupported mode 0x%x",
                         (unsigned)list, (unsigned)mode);
        return;
    }
    if(dl_compile_depth >= DL_MAX_COMPILE) {
        LTW_ERROR_PRINTF("display list: nested compile depth exceeded");
        return;
    }
    // 防止自嵌套 / 与外层同 id
    for(int i = 0; i < dl_compile_depth; i++) {
        if(dl_compile_stack[i] == list) return;
    }
    fp_dl_list_t* l = dl_get_or_create(list);
    if(!l) return;
    if(l->exec_count > 0) return; // 正在执行时重编译：跳过（防御）
    dl_clear_ops(l);
    l->compiled = false;
    l->failed = false;
    dl_compile_stack[dl_compile_depth] = list;
    dl_compile_modes[dl_compile_depth] = mode;
    dl_compile_depth++;
}

void dl_end(void) {
    if(dl_compile_depth <= 0) return;
    dl_compile_depth--;
    GLuint list = dl_compile_stack[dl_compile_depth];
    GLenum mode = dl_compile_modes[dl_compile_depth];
    fp_dl_list_t* l = dl_lookup(list);
    if(l) {
        if(l->failed) {
            // 录制不完整：丢弃，避免回放半成品几何
            dl_clear_ops(l);
            l->compiled = false;
        } else {
            l->compiled = true;
        }
    }
    // 嵌套编译：把内部列表作为 CALL_LIST 记录到外层
    if(dl_compile_depth > 0) {
        dl_call_list_payload_t p;
        p.list = list;
        dl_capture_op(DL_OP_CALL_LIST, &p, sizeof(p));
    }
    // GL_COMPILE_AND_EXECUTE：结束立即执行一次（桌面语义）
    if(mode == GL_COMPILE_AND_EXECUTE) {
        dl_execute_list(list);
    }
}

void dl_delete(GLuint list, GLsizei range) {
    if(range <= 0) return;
    for(GLsizei i = 0; i < range; i++) {
        // 用 64 位累加，避免 list 接近 UINT32_MAX 时溢出回绕删错列表
        uint64_t id64 = (uint64_t)list + (uint64_t)i;
        if(id64 >= DL_MAX_LISTS) break;
        uint32_t id = (uint32_t)id64;
        fp_dl_list_t* l = dl_lookup(id);
        if(!l) continue;
        l->allocated = false;
        if(l->exec_count > 0) {
            l->pending_delete = true; // 执行结束后释放
        } else {
            dl_free_list(l);
        }
    }
}

bool dl_is_list(GLuint list) {
    fp_dl_list_t* l = dl_lookup(list);
    return l && l->compiled && !l->pending_delete;
}

void dl_list_base(GLuint base) {
    dl_list_base_id = base;
}

// 执行：回放 op 序列（调用前已验证非递归）
static void dl_execute_list(GLuint list) {
    if(list == 0 || dl_exec_depth >= DL_MAX_EXEC_DEPTH) return;
    for(int i = 0; i < dl_exec_depth; i++) {
        if(dl_exec_chain[i] == list) return; // 递归保护
    }
    fp_dl_list_t* l = dl_lookup(list);
    if(!l || !l->compiled || l->pending_delete) return;

    // 最外层 glCallList 进入批量回放：默认 program/VAO/纹理只绑定一次，
    // 嵌套列表（DL_OP_CALL_LIST）在同一批内继续执行
    bool outer = !dl_replay_active;
    if(outer) {
        if(!fp_begin_dl_replay()) return;
        dl_replay_active = true;
    }

    dl_exec_chain[dl_exec_depth++] = list;
    l->exec_count++;
    // MathCode: 整表合并。整表可合并时一次 glDrawElements 画完，
    // 跳过逐 op 回放；不可合并/未开启时走原有路径。
    if(dl_replay_active && fp_dl_try_play_merged(l)) {
        // 合并绘制已覆盖整个列表
    } else {
        for(uint32_t i = 0; i < l->op_count; i++) {
            dl_op_entry_t* op = &l->ops[i];
            if(op->type == DL_OP_CALL_LIST) {
                GLuint sub = 0;
                if(op->size >= sizeof(sub)) memcpy(&sub, op->data, sizeof(sub));
                dl_execute_list(sub);
            } else {
                fp_dl_execute_op(op);
            }
        }
    }
    l->exec_count--;
    dl_exec_depth--;
    if(l->pending_delete && l->exec_count == 0) dl_free_list(l);

    if(outer) {
        // fallback 路径可能临时退出并重新进入批量状态；若重新进入失败
        // （理论上仅在 program/VAO 初始化失败时发生），这里不再重复恢复
        if(dl_replay_active) {
            dl_replay_active = false;
            fp_end_dl_replay();
        }
    }
}

void dl_call(GLuint list) {
    if(dl_compile_depth > 0) {
        // 编译期间调用：记录嵌套调用
        dl_call_list_payload_t p;
        p.list = list;
        dl_capture_op(DL_OP_CALL_LIST, &p, sizeof(p));
        return;
    }
    dl_execute_list(list);
}

void dl_calls(GLsizei n, GLenum type, const void* lists) {
    if(n <= 0 || !lists) return;
    const uint8_t* p = (const uint8_t*)lists;
    for(GLsizei i = 0; i < n; i++) {
        GLuint idx = 0;
        switch(type) {
            case GL_BYTE: {
                GLbyte v;
                memcpy(&v, p, 1);
                idx = (GLuint)v;
                p += 1;
                break;
            }
            case GL_UNSIGNED_BYTE:
                idx = (GLuint)p[0];
                p += 1;
                break;
            case GL_SHORT: {
                GLshort v;
                memcpy(&v, p, 2);
                idx = (GLuint)v;
                p += 2;
                break;
            }
            case GL_UNSIGNED_SHORT: {
                GLushort v;
                memcpy(&v, p, 2);
                idx = (GLuint)v;
                p += 2;
                break;
            }
            case GL_INT: {
                GLint v;
                memcpy(&v, p, 4);
                idx = (GLuint)v;
                p += 4;
                break;
            }
            case GL_UNSIGNED_INT: {
                GLuint v;
                memcpy(&v, p, 4);
                idx = v;
                p += 4;
                break;
            }
            case GL_FLOAT: {
                GLfloat v;
                memcpy(&v, p, 4);
                idx = (GLuint)(GLint)v; // 截断（desktop 语义允许取整，此处保守）
                p += 4;
                break;
            }
            case GL_2_BYTES:
                idx = ((GLuint)p[0] << 8) | (GLuint)p[1];
                p += 2;
                break;
            case GL_3_BYTES:
                idx = ((GLuint)p[0] << 16) | ((GLuint)p[1] << 8) | (GLuint)p[2];
                p += 3;
                break;
            case GL_4_BYTES:
                idx = ((GLuint)p[0] << 24) | ((GLuint)p[1] << 16) |
                      ((GLuint)p[2] << 8) | (GLuint)p[3];
                p += 4;
                break;
            default:
                return; // 非法类型：停止
        }
        dl_call(dl_list_base_id + idx);
    }
}
