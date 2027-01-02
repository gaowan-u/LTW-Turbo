/**
 * 文件功能：固定管线桌面 GL API 入口包装。
 *
 * 把 glBegin/glEnd/glVertex 系列/glTexCoord 系列/glColor 系列、矩阵栈函数、
 * 显示列表（glGenLists/glNewList/glCallList 等）等桌面 API 全部转发到
 * fixed_pipeline.c 的模拟实现。这些函数在 GLES 上不存在，此前被
 * functionMissingAbort 静默丢弃。
 */
#include <stdio.h>
#include <GLES3/gl3.h>
#include "GL/gl.h"
#include "fixed_pipeline.h"
#include "egl.h"
#include "debug.h"

// ---- 矩阵栈 ----
// 任何矩阵变化都先冲刷批次：批次按录制时的 MVP 快照提交，矩阵一变
// 快照即失效。F3 段内矩阵不变，文字攒到段末 popMatrix 一次性提交
// （docs/f3-overlay-single-submit-plan.md 阶段 A）。
void glMatrixMode(GLenum mode) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_matrix_mode(mode);
}
void glLoadIdentity(void) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_load_identity();
}
void glLoadMatrixf(const GLfloat* m) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_load_matrixf(m);
}
void glLoadMatrixd(const GLdouble* m) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_load_matrixd(m);
}
void glMultMatrixf(const GLfloat* m) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_mult_matrixf(m);
}
void glMultMatrixd(const GLdouble* m) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_mult_matrixd(m);
}
void glPushMatrix(void) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_push_matrix();
}
void glPopMatrix(void) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_pop_matrix();
}
void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_ortho(left, right, bottom, top, zNear, zFar);
}
void glFrustum(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_frustum(left, right, bottom, top, zNear, zFar);
}
void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_translatef(x, y, z);
}
void glTranslated(GLdouble x, GLdouble y, GLdouble z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_translated(x, y, z);
}
void glScalef(GLfloat x, GLfloat y, GLfloat z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_scalef(x, y, z);
}
void glScaled(GLdouble x, GLdouble y, GLdouble z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_scaled(x, y, z);
}
void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_rotatef(angle, x, y, z);
}
void glRotated(GLdouble angle, GLdouble x, GLdouble y, GLdouble z) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_rotated(angle, x, y, z);
}

// ---- 即时模式 ----
void glBegin(GLenum mode) {
    if(!current_context) return;
    fp_begin(mode);
}
void glEnd(void) {
    if(!current_context) return;
    fp_end();
}
void glVertex3fv(const GLfloat* v) {
    if(!current_context) return;
    fp_vertex3fv(v);
}
void glVertex3f(GLfloat x, GLfloat y, GLfloat z) {
    if(!current_context) return;
    fp_vertex3f(x, y, z);
}
void glVertex3d(GLdouble x, GLdouble y, GLdouble z) {
    if(!current_context) return;
    fp_vertex3d(x, y, z);
}
void glVertex2f(GLfloat x, GLfloat y) {
    if(!current_context) return;
    fp_vertex2f(x, y);
}
void glVertex2d(GLdouble x, GLdouble y) {
    if(!current_context) return;
    fp_vertex2d(x, y);
}
void glVertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    if(!current_context) return;
    fp_vertex4f(x, y, z, w);
}
void glVertex3iv(const GLint* v) {
    if(!current_context) return;
    fp_vertex3iv(v);
}
void glVertex3sv(const GLshort* v) {
    if(!current_context) return;
    fp_vertex3sv(v);
}
void glVertex4fv(const GLfloat* v) {
    if(!current_context) return;
    fp_vertex4fv(v);
}
void glVertex2fv(const GLfloat* v) {
    if(!current_context) return;
    fp_vertex2fv(v);
}

// ---- 颜色 ----
void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    if(!current_context) return;
    fp_color4f(r, g, b, a);
}
void glColor3f(GLfloat r, GLfloat g, GLfloat b) {
    if(!current_context) return;
    fp_color3f(r, g, b);
}
void glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    if(!current_context) return;
    fp_color4ub(r, g, b, a);
}
void glColor3ub(GLubyte r, GLubyte g, GLubyte b) {
    if(!current_context) return;
    fp_color3ub(r, g, b);
}
void glColor4fv(const GLfloat* v) {
    if(!current_context) return;
    fp_color4fv(v);
}
void glColor3fv(const GLfloat* v) {
    if(!current_context) return;
    fp_color3fv(v);
}
void glColor4ubv(const GLubyte* v) {
    if(!current_context) return;
    fp_color4ubv(v);
}

// ---- 纹理坐标 ----
void glTexCoord2f(GLfloat s, GLfloat t) {
    if(!current_context) return;
    fp_texcoord2f(s, t);
}
void glTexCoord2fv(const GLfloat* v) {
    if(!current_context) return;
    fp_texcoord2fv(v);
}
void glTexCoord1f(GLfloat s) {
    if(!current_context) return;
    fp_texcoord1f(s);
}
void glTexCoord3f(GLfloat s, GLfloat t, GLfloat r) {
    if(!current_context) return;
    fp_texcoord3f(s, t, r);
}
void glTexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    if(!current_context) return;
    fp_texcoord4f(s, t, r, q);
}
void glTexCoord2d(GLdouble s, GLdouble t) {
    if(!current_context) return;
    fp_texcoord2d(s, t);
}

// ---- 多纹理坐标（直接指定单元）----
// LWJGL2 时代代码/老版本 MC 用 glMultiTexCoord2f(GL_TEXTURE1, ...) 设光照
// 贴图坐标。固定管线模拟只消费 unit0，unit1 忽略；实现这些入口同时避免
// LWJGL 因解析不到函数而刷 "No context is current"。
// MathCode: 1.12.2 实体渲染前 MC 调 setLightmapCoordinates → 多纹理坐标
// (GL_TEXTURE1, x, y) ——这是每个实体的真实光照，截获记录供 DL 回放使用。
float fp_multi_lm_uv[2] = {0.f, 0.f};
bool fp_multi_lm_valid = false;
// MathCode 2026-09-28 手持/掉落物亮度根因修复(#2)——"当前 lightmap 坐标"的
// 持久镜像（桌面固定管线语义：glMultiTexCoord2f(unit1) 是粘性状态，无 unit1
// 坐标的 ITEM 格式绘制沿用它）。与 fp_multi_lm_uv 的区别：本镜像不做一次性
// 消费（DL 回放不会清空它），仅供 Tessellator 物品路径读取，避免影响
// 天空/云的 mc2f 一次性消费修复（19c3d99）。
float fp_cur_lm_uv[2] = {0.f, 0.f};
bool fp_cur_lm_valid = false;
// GUI ITEM 使用独立的满亮坐标，避免玩家模型的世界光照覆盖 GUI 图标状态。
// 世界 ITEM 按透视投影读取 fp_cur_lm_uv；GUI ITEM 按正交投影读取此镜像。
float fp_gui_lm_uv[2] = {240.f, 240.f};
bool fp_gui_lm_valid = true;
void glMultiTexCoord2f(GLenum texture, GLfloat s, GLfloat t) {
    if(!current_context) return;
    if(texture == GL_TEXTURE0) fp_texcoord2f_raw(s, t);
    else if(texture == GL_TEXTURE1) {
        // 值域过滤：光照坐标是 0-240 像素域（格×16）；OptiFine 在窗口内也会
        // 用 unit1 传非光照数据（如 61680=0xF0F0 的纹理动画坐标），取到会
        // UV 错位采样 lightmap 亮区=物品发亮。只接受合法像素域。
        bool valid_domain = (s >= 0.f && s <= 240.f && t >= 0.f && t <= 240.f);
        bool lightmap_enabled = fp_lightmap_enabled();
        // 世界绘制更新当前世界坐标；GUI 在 unit1 disabled 时发出的 (240,240)
        // 单独更新 GUI 镜像。绘制时再按投影类型选择，防止 GUI 满亮泄漏到手持物。
        if(valid_domain && lightmap_enabled) {
            // 世界光照坐标：供透视投影中的 Tessellator ITEM 绘制读取。
            fp_cur_lm_uv[0] = s; fp_cur_lm_uv[1] = t;
            fp_cur_lm_valid = true;
#if LTW_ENABLE_PROBES
            if(s == 240.f && t == 240.f) {
                if(ltw_lightmap_trace) {
                    static int lm_world_fullbright_cnt = 0;
                    if(lm_world_fullbright_cnt++ < 20)
                        LTW_ERROR_PRINTF("[LMT] mc2f_world_fullbright s=%.3f t=%.3f", s, t);
                }
            } else {
                fp_multi_lm_uv[0] = s; fp_multi_lm_uv[1] = t;
                fp_multi_lm_valid = true;
                if(ltw_lightmap_trace) {
                    static int lm_mc_cnt = 0;
                    if(lm_mc_cnt++ < 40 || (lm_mc_cnt & 1023) == 0)
                        LTW_ERROR_PRINTF("[LMT] mc2f s=%.3f t=%.3f", s, t);
                }
            }
#else
            if(!(s == 240.f && t == 240.f)) {
                fp_multi_lm_uv[0] = s; fp_multi_lm_uv[1] = t;
                fp_multi_lm_valid = true;
            }
#endif
        } else if(valid_domain && s == 240.f && t == 240.f) {
            if(!lightmap_enabled) {
                fp_gui_lm_uv[0] = s; fp_gui_lm_uv[1] = t;
                fp_gui_lm_valid = true;
            }
#if LTW_ENABLE_PROBES
            if(ltw_lightmap_trace) {
                static int lm_mc_gui_cnt = 0;
                if(lm_mc_gui_cnt++ < 20)
                    LTW_ERROR_PRINTF("[LMT] mc2f_fullbright s=%.3f t=%.3f en=%d",
                                     s, t, lightmap_enabled ? 1 : 0);
            }
#endif
#if LTW_ENABLE_PROBES
        } else if(ltw_lightmap_trace) {
            static int lm_mc_junk_cnt = 0;
            if(lm_mc_junk_cnt++ < 20)
                LTW_ERROR_PRINTF("[LMT] mc2f_junk s=%.3f t=%.3f en=%d",
                                 s, t, lightmap_enabled ? 1 : 0);
#endif
        }
    }
}
void glMultiTexCoord2fv(GLenum texture, const GLfloat* v) {
    if(!current_context || !v) return;
    if(texture == GL_TEXTURE0) fp_texcoord2f_raw(v[0], v[1]);
    else if(texture == GL_TEXTURE1) glMultiTexCoord2f(texture, v[0], v[1]);
}
void glMultiTexCoord3f(GLenum texture, GLfloat s, GLfloat t, GLfloat r) {
    if(!current_context) return;
    if(texture == GL_TEXTURE0) fp_texcoord3f_raw(s, t, r);
    else if(texture == GL_TEXTURE1) glMultiTexCoord2f(texture, s, t);
}
void glMultiTexCoord4f(GLenum texture, GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    if(!current_context) return;
    if(texture == GL_TEXTURE0) fp_texcoord4f_raw(s, t, r, q);
    else if(texture == GL_TEXTURE1) glMultiTexCoord2f(texture, s, t);
}
void glMultiTexCoord2fARB(GLenum texture, GLfloat s, GLfloat t) { glMultiTexCoord2f(texture, s, t); }
void glMultiTexCoord2fvARB(GLenum texture, const GLfloat* v) { glMultiTexCoord2fv(texture, v); }
void glMultiTexCoord3fARB(GLenum texture, GLfloat s, GLfloat t, GLfloat r) { glMultiTexCoord3f(texture, s, t, r); }
void glMultiTexCoord4fARB(GLenum texture, GLfloat s, GLfloat t, GLfloat r, GLfloat q) { glMultiTexCoord4f(texture, s, t, r, q); }

// ---- 法线 ----
void glNormal3f(GLfloat x, GLfloat y, GLfloat z) {
    if(!current_context) return;
    fp_normal3f(x, y, z);
}
void glNormal3fv(const GLfloat* v) {
    if(!current_context) return;
    fp_normal3fv(v);
}
void glNormal3b(GLbyte x, GLbyte y, GLbyte z) {
    if(!current_context) return;
    fp_normal3f((GLfloat)x, (GLfloat)y, (GLfloat)z);
}
void glNormal3bv(const GLbyte* v) {
    if(!current_context || !v) return;
    fp_normal3f((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]);
}
void glNormal3d(GLdouble x, GLdouble y, GLdouble z) {
    if(!current_context) return;
    fp_normal3f((GLfloat)x, (GLfloat)y, (GLfloat)z);
}
void glNormal3dv(const GLdouble* v) {
    if(!current_context || !v) return;
    fp_normal3f((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]);
}
void glNormal3i(GLint x, GLint y, GLint z) {
    if(!current_context) return;
    fp_normal3f((GLfloat)x, (GLfloat)y, (GLfloat)z);
}
void glNormal3iv(const GLint* v) {
    if(!current_context || !v) return;
    fp_normal3f((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]);
}
void glNormal3s(GLshort x, GLshort y, GLshort z) {
    if(!current_context) return;
    fp_normal3f((GLfloat)x, (GLfloat)y, (GLfloat)z);
}
void glNormal3sv(const GLshort* v) {
    if(!current_context || !v) return;
    fp_normal3f((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]);
}

// ---- 客户端数组 ----
void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    if(!current_context) return;
    fp_vertex_pointer(size, type, stride, pointer);
}
void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    if(!current_context) return;
    fp_texcoord_pointer(size, type, stride, pointer);
}
void glColorPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    if(!current_context) return;
    fp_color_pointer(size, type, stride, pointer);
}
void glNormalPointer(GLenum type, GLsizei stride, const void* pointer) {
    if(!current_context) return;
    fp_normal_pointer(type, stride, pointer);
}

void glColorMaterial(GLenum face, GLenum mode) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_set_color_material(face, mode);
}

static int fp_light_param_count(GLenum pname) {
    switch(pname) {
        case GL_DIFFUSE:
        case GL_AMBIENT:
        case GL_SPECULAR:
        case GL_POSITION:
            return 4;
        case GL_SPOT_DIRECTION:
            return 3;
        case GL_SPOT_EXPONENT:
        case GL_SPOT_CUTOFF:
        case GL_CONSTANT_ATTENUATION:
        case GL_LINEAR_ATTENUATION:
        case GL_QUADRATIC_ATTENUATION:
            return 1;
        default:
            return 0;
    }
}

static int fp_light_model_param_count(GLenum pname) {
    switch(pname) {
        case GL_LIGHT_MODEL_AMBIENT: return 4;
        case GL_LIGHT_MODEL_LOCAL_VIEWER:
        case GL_LIGHT_MODEL_TWO_SIDE: return 1;
        default: return 0;
    }
}

static int fp_material_param_count(GLenum pname) {
    switch(pname) {
        case GL_AMBIENT:
        case GL_DIFFUSE:
        case GL_SPECULAR:
        case GL_EMISSION:
        case GL_AMBIENT_AND_DIFFUSE:
            return 4;
        case GL_SHININESS:
            return 1;
        default:
            return 0;
    }
}

void glLightfv(GLenum light, GLenum pname, const GLfloat* params) {
    if(!current_context || !params) return;
    fp_flush_immediate_batch();
    fp_lightfv(light, pname, params);
}

void glLightf(GLenum light, GLenum pname, GLfloat param) {
    if(!current_context) return;
    if(fp_light_param_count(pname) != 1) return;
    GLfloat v[1] = {param};
    fp_flush_immediate_batch();
    fp_lightfv(light, pname, v);
}

void glLighti(GLenum light, GLenum pname, GLint param) {
    if(!current_context) return;
    if(fp_light_param_count(pname) != 1) return;
    GLfloat v[1] = {(GLfloat)param};
    fp_flush_immediate_batch();
    fp_lightfv(light, pname, v);
}

void glLightiv(GLenum light, GLenum pname, const GLint* params) {
    if(!current_context || !params) return;
    int count = fp_light_param_count(pname);
    if(count <= 0) return;
    GLfloat v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for(int i = 0; i < count && i < 4; i++) v[i] = (GLfloat)params[i];
    fp_flush_immediate_batch();
    fp_lightfv(light, pname, v);
}

void glLightModelfv(GLenum pname, const GLfloat* params) {
    if(!current_context || !params) return;
    fp_flush_immediate_batch();
    fp_light_modelfv(pname, params);
}

void glLightModelf(GLenum pname, GLfloat param) {
    if(!current_context) return;
    if(fp_light_model_param_count(pname) != 1) return;
    GLfloat v[1] = {param};
    fp_flush_immediate_batch();
    fp_light_modelfv(pname, v);
}

void glLightModeli(GLenum pname, GLint param) {
    if(!current_context) return;
    if(fp_light_model_param_count(pname) != 1) return;
    GLfloat v[1] = {(GLfloat)param};
    fp_flush_immediate_batch();
    fp_light_modelfv(pname, v);
}

void glLightModeliv(GLenum pname, const GLint* params) {
    if(!current_context || !params) return;
    int count = fp_light_model_param_count(pname);
    if(count <= 0) return;
    GLfloat v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for(int i = 0; i < count && i < 4; i++) v[i] = (GLfloat)params[i];
    fp_flush_immediate_batch();
    fp_light_modelfv(pname, v);
}

void glMaterialfv(GLenum face, GLenum pname, const GLfloat* params) {
    if(!current_context || !params) return;
    fp_flush_immediate_batch();
    fp_materialfv(face, pname, params);
}

void glMaterialf(GLenum face, GLenum pname, GLfloat param) {
    if(!current_context) return;
    if(pname != GL_SHININESS) return;
    GLfloat v[1] = {param};
    fp_flush_immediate_batch();
    fp_materialfv(face, pname, v);
}

void glMateriali(GLenum face, GLenum pname, GLint param) {
    if(!current_context) return;
    if(pname != GL_SHININESS) return;
    GLfloat v[1] = {(GLfloat)param};
    fp_flush_immediate_batch();
    fp_materialfv(face, pname, v);
}

void glMaterialiv(GLenum face, GLenum pname, const GLint* params) {
    if(!current_context || !params) return;
    int count = fp_material_param_count(pname);
    if(count <= 0) return;
    GLfloat v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for(int i = 0; i < count && i < 4; i++) v[i] = (GLfloat)params[i];
    fp_flush_immediate_batch();
    fp_materialfv(face, pname, v);
}
// glClientActiveTexture 决定 glTexCoordPointer / glEnableClientState(GL_TEXTURE_COORD_ARRAY)
// 作用于哪个纹理单元。GLES 没有此入口，桌面 MC 1.12 用它在 unit1 上设置
// 光照贴图坐标；这里记录单元选择，fixed_pipeline.c 只消费 unit0 的坐标。
void glClientActiveTexture(GLenum texture) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_set_client_active_texture(texture);
}
void glClientActiveTextureARB(GLenum texture) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_set_client_active_texture(texture);
}
void glEnableClientState(GLenum cap) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_enable_client_state(cap);
}
void glDisableClientState(GLenum cap) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_disable_client_state(cap);
}
void glArrayElement(GLint i) {
    if(!current_context) return;
    fp_array_element(i);
}

// ---- 显示列表（display list）----
// GLES 无显示列表，由 fixed_pipeline.c 录制/回放（MC <=1.12 生物模型依赖）。
GLuint glGenLists(GLsizei range) {
    if(!current_context) return 0;
    return dl_gen(range);
}
void glNewList(GLuint list, GLenum mode) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    dl_new(list, mode);
}
void glEndList(void) {
    if(!current_context) return;
    dl_end();
}
void glCallList(GLuint list) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    dl_call(list);
}
void glCallLists(GLsizei n, GLenum type, const void* lists) {
    if(!current_context || n <= 0 || !lists) return;
    fp_flush_immediate_batch();
    dl_calls(n, type, lists);
}
void glDeleteLists(GLuint list, GLsizei range) {
    if(!current_context) return;
    dl_delete(list, range);
}
GLboolean glIsList(GLuint list) {
    if(!current_context) return GL_FALSE;
    return dl_is_list(list) ? GL_TRUE : GL_FALSE;
}
void glListBase(GLuint base) {
    if(!current_context) return;
    dl_list_base(base);
}

// ---- 其他固定管线函数（no-op 兜底，避免 functionMissingAbort）----
void glShadeModel(GLenum mode) {
    if(!current_context) return;
    fp_shade_model(mode);
}

// MathCode: 纹理环境（桌面 GL_TEXTURE_ENV；GLES 无对应物，2026-08 新增）
// MC 1.12 生物受伤红闪依赖 RenderLivingBase.setBrightness 在光照贴图单元
// 上设置 GL_COMBINE/GL_INTERPOLATE + GL_TEXTURE_ENV_COLOR=(1,0,0,0.3)。
// 状态由固定管线记录，默认 shader 在绘制时模拟，不透传宿主机。
void glTexEnvi(GLenum target, GLenum pname, GLint param) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_texenv(target, pname, NULL, &param, true);
}
void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_texenv(target, pname, &param, NULL, false);
}
void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* params) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_texenv(target, pname, params, NULL, false);
}
void glTexEnviv(GLenum target, GLenum pname, const GLint* params) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_texenv(target, pname, NULL, params, true);
}
void glTexEnv(GLenum target, GLenum pname, const GLfloat* params) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_texenv(target, pname, params, NULL, false);
}
void glPushAttrib(GLbitfield mask) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_push_attrib(mask);
}
void glPopAttrib(void) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_pop_attrib();
}

// alpha test（MC 1.12 文字渲染依赖；GLES 无此功能，由默认 shader discard 模拟）
void glAlphaFunc(GLenum func, GLfloat ref) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    fp_alpha_func(func, ref);
}

// ---- 状态查询：固定管线矩阵走内部栈，其余透传 GLES ----
void glGetFloatv(GLenum pname, GLfloat* params) {
    if(!current_context) return;
    if(!fp_get_matrix(pname, params) &&
       !fp_query_fixed_state_float(pname, params)) {
        es3_functions.glGetFloatv(pname, params);
    }
}
// glGetDoublev 每次写入的元素个数：矩阵 16，范围类 2，向量类 4，其余按标量。
// 不能对非矩阵查询固定写 16 个 double，会越界写坏调用方缓冲区。
static int fp_doublev_count(GLenum pname) {
    switch(pname) {
        case GL_DEPTH_RANGE:
        case GL_ALIASED_POINT_SIZE_RANGE:
        case GL_ALIASED_LINE_WIDTH_RANGE:
        // 注意：GL_POINT_SIZE_RANGE 与 GL_SMOOTH_POINT_SIZE_RANGE、GL_LINE_WIDTH_RANGE
        // 与 GL_SMOOTH_LINE_WIDTH_RANGE 值相同（0x0B12 / 0x0B22），不能同时出现。
        case GL_LINE_WIDTH_RANGE:
        case GL_POINT_SIZE_RANGE:
            return 2;
        case GL_BLEND_COLOR:
        case GL_COLOR_CLEAR_VALUE:
        case GL_FOG_COLOR:
        case GL_CURRENT_COLOR:
        case GL_VIEWPORT:
        case GL_SCISSOR_BOX:
            return 4;
        default:
            return 1;
    }
}
void glGetDoublev(GLenum pname, GLdouble* params) {
    if(!current_context || !params) return;
    GLfloat tmp[FP_MATRIX_SIZE] = {0};
    bool is_matrix = fp_get_matrix(pname, tmp);
    if(!is_matrix && !fp_query_fixed_state_float(pname, tmp)) {
        es3_functions.glGetFloatv(pname, tmp);
    }
    // 之前直接把 float 位模式写进 double 缓冲区，值全是垃圾；必须逐元素转换。
    // 同时按查询类型写正确数量的元素，避免固定写 16 个 double 越界。
    int count = is_matrix ? FP_MATRIX_SIZE : fp_doublev_count(pname);
    for(int i = 0; i < count; i++) params[i] = (GLdouble)tmp[i];
}
void glGetBooleanv(GLenum pname, GLboolean* params) {
    if(!current_context || !params) return;
    GLint iv = 0;
    if(fp_query_fixed_state_int(pname, &iv)) {
        *params = iv ? GL_TRUE : GL_FALSE;
        return;
    }
    // 矩阵和固定管线浮点状态由 LTW 跟踪；其余（含 GL_VIEWPORT 等数组查询）
    // 直接交给驱动，避免用单个 GLint 接收数组导致栈越界。
    GLfloat fv[FP_MATRIX_SIZE];
    if(fp_get_matrix(pname, fv)) {
        for(int i = 0; i < FP_MATRIX_SIZE; i++) {
            params[i] = fv[i] != 0.0f ? GL_TRUE : GL_FALSE;
        }
        return;
    }
    if(fp_query_fixed_state_float(pname, fv)) {
        int count = (pname == GL_FOG_COLOR || pname == GL_CURRENT_COLOR) ? 4 : 1;
        for(int i = 0; i < count; i++) {
            params[i] = fv[i] != 0.0f ? GL_TRUE : GL_FALSE;
        }
        return;
    }
    es3_functions.glGetBooleanv(pname, params);
}
