/* gl_render.c - minimal dynamic OpenGL YUV420P + BGRA UI overlay renderer
 * Zero external GL loader required; resolves functions via glfwGetProcAddress. */
#include "player.h"
#include <string.h>

#ifndef GL_BGR
#define GL_BGR 0x80E0
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_TEXTURE1
#define GL_TEXTURE1 0x84C1
#endif
#ifndef GL_TEXTURE2
#define GL_TEXTURE2 0x84C2
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER 0x8B30
#endif
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER 0x8B31
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS 0x8B81
#endif
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS 0x8B82
#endif

#ifndef APIENTRY
#ifdef _WIN32
#define APIENTRY __stdcall
#else
#define APIENTRY
#endif
#endif

typedef char GLchar;
typedef void   (APIENTRY *PFN_glActiveTexture)(GLenum);
typedef GLuint (APIENTRY *PFN_glCreateShader)(GLenum);
typedef void   (APIENTRY *PFN_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void   (APIENTRY *PFN_glCompileShader)(GLuint);
typedef void   (APIENTRY *PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void   (APIENTRY *PFN_glDeleteShader)(GLuint);
typedef GLuint (APIENTRY *PFN_glCreateProgram)(void);
typedef void   (APIENTRY *PFN_glAttachShader)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_glLinkProgram)(GLuint);
typedef void   (APIENTRY *PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void   (APIENTRY *PFN_glUseProgram)(GLuint);
typedef void   (APIENTRY *PFN_glDeleteProgram)(GLuint);
typedef GLint  (APIENTRY *PFN_glGetUniformLocation)(GLuint, const GLchar *);
typedef void   (APIENTRY *PFN_glUniform1i)(GLint, GLint);

static PFN_glActiveTexture      p_glActiveTexture;
static PFN_glCreateShader       p_glCreateShader;
static PFN_glShaderSource       p_glShaderSource;
static PFN_glCompileShader      p_glCompileShader;
static PFN_glGetShaderiv        p_glGetShaderiv;
static PFN_glDeleteShader       p_glDeleteShader;
static PFN_glCreateProgram      p_glCreateProgram;
static PFN_glAttachShader       p_glAttachShader;
static PFN_glLinkProgram        p_glLinkProgram;
static PFN_glGetProgramiv       p_glGetProgramiv;
static PFN_glUseProgram         p_glUseProgram;
static PFN_glDeleteProgram      p_glDeleteProgram;
static PFN_glGetUniformLocation p_glGetUniformLocation;
static PFN_glUniform1i          p_glUniform1i;

static GLuint g_yuv_prog = 0;
static GLuint g_tex_y = 0, g_tex_u = 0, g_tex_v = 0;
static GLuint g_tex_cover = 0;
static GLuint g_tex_ui = 0;

static int g_yw = 0, g_yh = 0;
static int g_cw = 0, g_ch = 0;
static int g_uw = 0, g_uh = 0;
static int g_has_yuv = 0;
static int g_has_cover = 0;

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = p_glCreateShader(type);
    GLint ok = 0;
    p_glShaderSource(s, 1, &src, NULL);
    p_glCompileShader(s);
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        p_glDeleteShader(s);
        return 0;
    }
    return s;
}

static void init_tex(GLuint *id) {
    glGenTextures(1, id);
    glBindTexture(GL_TEXTURE_2D, *id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

int glr_init(void) {
    p_glActiveTexture      = (PFN_glActiveTexture)glfwGetProcAddress("glActiveTexture");
    p_glCreateShader       = (PFN_glCreateShader)glfwGetProcAddress("glCreateShader");
    p_glShaderSource       = (PFN_glShaderSource)glfwGetProcAddress("glShaderSource");
    p_glCompileShader      = (PFN_glCompileShader)glfwGetProcAddress("glCompileShader");
    p_glGetShaderiv        = (PFN_glGetShaderiv)glfwGetProcAddress("glGetShaderiv");
    p_glDeleteShader       = (PFN_glDeleteShader)glfwGetProcAddress("glDeleteShader");
    p_glCreateProgram      = (PFN_glCreateProgram)glfwGetProcAddress("glCreateProgram");
    p_glAttachShader       = (PFN_glAttachShader)glfwGetProcAddress("glAttachShader");
    p_glLinkProgram        = (PFN_glLinkProgram)glfwGetProcAddress("glLinkProgram");
    p_glGetProgramiv       = (PFN_glGetProgramiv)glfwGetProcAddress("glGetProgramiv");
    p_glUseProgram         = (PFN_glUseProgram)glfwGetProcAddress("glUseProgram");
    p_glDeleteProgram      = (PFN_glDeleteProgram)glfwGetProcAddress("glDeleteProgram");
    p_glGetUniformLocation = (PFN_glGetUniformLocation)glfwGetProcAddress("glGetUniformLocation");
    p_glUniform1i          = (PFN_glUniform1i)glfwGetProcAddress("glUniform1i");

    if (!p_glCreateShader || !p_glCreateProgram || !p_glActiveTexture)
        return 0;

    static const char *vs_src =
        "#version 120\n"
        "void main() {\n"
        "  gl_TexCoord[0] = gl_MultiTexCoord0;\n"
        "  gl_Position = gl_Vertex;\n"
        "}\n";

    static const char *fs_src =
        "#version 120\n"
        "uniform sampler2D texY;\n"
        "uniform sampler2D texU;\n"
        "uniform sampler2D texV;\n"
        "void main() {\n"
        "  vec2 uv = gl_TexCoord[0].xy;\n"
        "  float y = texture2D(texY, uv).r;\n"
        "  float u = texture2D(texU, uv).r - 0.5;\n"
        "  float v = texture2D(texV, uv).r - 0.5;\n"
        "  y = (y - 0.0627451) * 1.1643835;\n"
        "  float r = y + 1.5960268 * v;\n"
        "  float g = y - 0.3917623 * u - 0.8129676 * v;\n"
        "  float b = y + 2.0172321 * u;\n"
        "  gl_FragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) p_glDeleteShader(vs);
        if (fs) p_glDeleteShader(fs);
        return 0;
    }
    g_yuv_prog = p_glCreateProgram();
    p_glAttachShader(g_yuv_prog, vs);
    p_glAttachShader(g_yuv_prog, fs);
    p_glLinkProgram(g_yuv_prog);
    p_glDeleteShader(vs);
    p_glDeleteShader(fs);

    GLint ok = 0;
    p_glGetProgramiv(g_yuv_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        p_glDeleteProgram(g_yuv_prog);
        g_yuv_prog = 0;
        return 0;
    }

    p_glUseProgram(g_yuv_prog);
    p_glUniform1i(p_glGetUniformLocation(g_yuv_prog, "texY"), 0);
    p_glUniform1i(p_glGetUniformLocation(g_yuv_prog, "texU"), 1);
    p_glUniform1i(p_glGetUniformLocation(g_yuv_prog, "texV"), 2);
    p_glUseProgram(0);

    init_tex(&g_tex_y);
    init_tex(&g_tex_u);
    init_tex(&g_tex_v);
    init_tex(&g_tex_cover);
    init_tex(&g_tex_ui);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    return 1;
}

void glr_free(void) {
    GLuint t[5] = { g_tex_y, g_tex_u, g_tex_v, g_tex_cover, g_tex_ui };
    glDeleteTextures(5, t);
    g_tex_y = g_tex_u = g_tex_v = g_tex_cover = g_tex_ui = 0;
    if (g_yuv_prog && p_glDeleteProgram)
        p_glDeleteProgram(g_yuv_prog);
    g_yuv_prog = 0;
}

static void upload_plane(GLuint tex, const uint8_t *data, int stride, int w, int h, int realloc_tex) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
    if (realloc_tex)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, w, h, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, data);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_LUMINANCE, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

void glr_set_video_yuv(const AVFrame *yuv) {
    if (!yuv || !yuv->data[0] || !yuv->data[1] || !yuv->data[2])
        return;
    int w = yuv->width, h = yuv->height;
    int realloc_tex = (w != g_yw || h != g_yh);
    upload_plane(g_tex_y, yuv->data[0], yuv->linesize[0], w, h, realloc_tex);
    upload_plane(g_tex_u, yuv->data[1], yuv->linesize[1], w / 2, h / 2, realloc_tex);
    upload_plane(g_tex_v, yuv->data[2], yuv->linesize[2], w / 2, h / 2, realloc_tex);
    g_yw = w;
    g_yh = h;
    g_has_yuv = 1;
    g_has_cover = 0;
}

void glr_set_cover_bgra(const uint8_t *bgra, int w, int h, int stride) {
    if (!bgra || w <= 0 || h <= 0) return;
    glBindTexture(GL_TEXTURE_2D, g_tex_cover);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
    if (w != g_cw || h != g_ch) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
        g_cw = w;
        g_ch = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    g_has_cover = 1;
    g_has_yuv = 0;
}

void glr_clear_media(void) {
    g_has_yuv = 0;
    g_has_cover = 0;
}

void glr_upload_ui(const uint32_t *bgra, int w, int h, int x, int y, int rw, int rh, int full) {
    if (!bgra || w <= 0 || h <= 0) return;
    glBindTexture(GL_TEXTURE_2D, g_tex_ui);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, w);
    if (full || w != g_uw || h != g_uh) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
        g_uw = w;
        g_uh = h;
    } else if (rw > 0 && rh > 0) {
        const uint32_t *ptr = bgra + (size_t)y * w + x;
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, rw, rh, GL_BGRA, GL_UNSIGNED_BYTE, ptr);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

static void draw_quad_px(int x0, int y0, int x1, int y1, int win_w, int win_h) {
    float l = (2.0f * (float)x0 / (float)win_w) - 1.0f;
    float r = (2.0f * (float)x1 / (float)win_w) - 1.0f;
    float t = 1.0f - (2.0f * (float)y0 / (float)win_h);
    float b = 1.0f - (2.0f * (float)y1 / (float)win_h);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(l, t);
    glTexCoord2f(1.0f, 0.0f); glVertex2f(r, t);
    glTexCoord2f(1.0f, 1.0f); glVertex2f(r, b);
    glTexCoord2f(0.0f, 1.0f); glVertex2f(l, b);
    glEnd();
}

void glr_draw(int win_w, int win_h, const Rc *vid_rc, int show_video, int is_cover) {
    if (win_w <= 0 || win_h <= 0) return;
    glViewport(0, 0, win_w, win_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (show_video && vid_rc && vid_rc->right > vid_rc->left && vid_rc->bottom > vid_rc->top) {
        if (!is_cover && g_has_yuv && g_yuv_prog) {
            glDisable(GL_BLEND);
            p_glUseProgram(g_yuv_prog);
            p_glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_tex_y);
            p_glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_tex_u);
            p_glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, g_tex_v);
            draw_quad_px(vid_rc->left, vid_rc->top, vid_rc->right, vid_rc->bottom, win_w, win_h);
            p_glActiveTexture(GL_TEXTURE0);
            p_glUseProgram(0);
        } else if (is_cover && g_has_cover) {
            glDisable(GL_BLEND);
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, g_tex_cover);
            glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
            draw_quad_px(vid_rc->left, vid_rc->top, vid_rc->right, vid_rc->bottom, win_w, win_h);
            glDisable(GL_TEXTURE_2D);
        }
    }

    if (g_tex_ui && g_uw > 0 && g_uh > 0) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, g_tex_ui);
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        draw_quad_px(0, 0, win_w, win_h, win_w, win_h);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_BLEND);
    }
}
