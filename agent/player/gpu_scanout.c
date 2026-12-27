/* Software scanout's work (soft_scanout.c) done by the graphics card: for displays that can only show RGB at the
 * screen's size, a shader converts, scales and letterboxes each picture and draws the overlay over it, with the same
 * sums as the CPU's, into a buffer that goes on the screen. Pictures are written straight into memory the card reads
 * (gpu_buf_create), so nothing is copied for it.
 *
 * Mesa's libraries are loaded at run time, and only a PC has them: without them, without a card that can, or with
 * PINDI_GPU=0, the CPU draws. Everything here runs on the main thread, where the OpenGL context is. */
#include "gpu_scanout.h"
#include "buffer.h"
#include "output.h"
#include "plane.h"
#include "soft_scanout.h"

#if !defined(PINDI_NO_GPU) && defined(__has_include)
#if __has_include(<gbm.h>) && __has_include(<EGL/egl.h>) && __has_include(<GLES3/gl32.h>)
#define HAVE_GPU
#endif
#endif

#ifdef HAVE_GPU
#define EGL_NO_X11
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <gbm.h>

#define GL_FUNCS(F)                                                                                                    \
    F(PFNGLGETSTRINGPROC, GetString) F(PFNGLGETINTEGERVPROC, GetIntegerv) F(PFNGLGETERRORPROC, GetError)               \
    F(PFNGLGETGRAPHICSRESETSTATUSPROC, GetGraphicsResetStatus)                                                         \
    F(PFNGLCREATESHADERPROC, CreateShader) F(PFNGLSHADERSOURCEPROC, ShaderSource)                                      \
    F(PFNGLCOMPILESHADERPROC, CompileShader) F(PFNGLGETPROGRAMIVPROC, GetProgramiv)                                    \
    F(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog) F(PFNGLCREATEPROGRAMPROC, CreateProgram)                          \
    F(PFNGLATTACHSHADERPROC, AttachShader) F(PFNGLLINKPROGRAMPROC, LinkProgram) F(PFNGLUSEPROGRAMPROC, UseProgram)     \
    F(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) F(PFNGLUNIFORM1IPROC, Uniform1i)                                \
    F(PFNGLUNIFORM4IPROC, Uniform4i) F(PFNGLGENBUFFERSPROC, GenBuffers) F(PFNGLBINDBUFFERPROC, BindBuffer)             \
    F(PFNGLBUFFERSTORAGEEXTPROC, BufferStorageEXT) F(PFNGLMAPBUFFERRANGEPROC, MapBufferRange)                          \
    F(PFNGLDELETEBUFFERSPROC, DeleteBuffers) F(PFNGLGENTEXTURESPROC, GenTextures)                                      \
    F(PFNGLACTIVETEXTUREPROC, ActiveTexture) F(PFNGLBINDTEXTUREPROC, BindTexture) F(PFNGLTEXBUFFERPROC, TexBuffer)     \
    F(PFNGLDELETETEXTURESPROC, DeleteTextures) F(PFNGLGENRENDERBUFFERSPROC, GenRenderbuffers)                          \
    F(PFNGLBINDRENDERBUFFERPROC, BindRenderbuffer) F(PFNGLDELETERENDERBUFFERSPROC, DeleteRenderbuffers)                \
    F(PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC, EGLImageTargetRenderbufferStorageOES)                             \
    F(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) F(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer)                          \
    F(PFNGLFRAMEBUFFERRENDERBUFFERPROC, FramebufferRenderbuffer)                                                       \
    F(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) F(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers)      \
    F(PFNGLVIEWPORTPROC, Viewport) F(PFNGLDISABLEPROC, Disable) F(PFNGLDRAWARRAYSPROC, DrawArrays)                     \
    F(PFNGLFLUSHPROC, Flush)

static struct {
#define F(type, name) type name;
    GL_FUNCS(F)
#undef F
} gl;

static struct {
    bool tried, ok;
    struct gbm_device *gbm;
    EGLDisplay dpy;
    GLuint prog;
    GLint u_src, u_ovl, u_rect, u_orect, u_dim, u_odim, u_fmt, u_k;
    GLint max_texels;
    __typeof__(&eglGetProcAddress) proc;
    __typeof__(&gbm_bo_create) bo_create;
    __typeof__(&gbm_bo_destroy) bo_destroy;
    __typeof__(&gbm_bo_get_handle) bo_handle;
    __typeof__(&gbm_bo_get_stride) bo_stride;
    PFNEGLCREATEIMAGEKHRPROC image_create;
    PFNEGLDESTROYIMAGEKHRPROC image_destroy;
} gpu;

/* What a struct buf of the card's has: a picture (bo, tex), or a screen buffer (bo_scr .. fbo). */
struct gpu_buf {
    GLuint bo, tex;
    struct gbm_bo *bo_scr;
    EGLImageKHR img;
    GLuint rbo, fbo;
};

static const char VERT[] =
    "#version 320 es\n"
    "void main() {\n"
    "    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
    "}\n";

/* Pictures are read as bytes, 4 to a texel. rect, orect: the picture's and the overlay's x, y, w, h on the screen;
 * dim: w, h, pitch, uv_off; k: the colours' rv, gu, gv, bu (soft_scanout.c). */
static const char FRAG[] =
    "#version 320 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp usamplerBuffer src, ovl;\n"
    "uniform ivec4 rect, orect, dim, odim, k;\n"
    "uniform int fmt;\n"
    "out vec4 color;\n"
    "int at(int i) { return int(texelFetch(src, i >> 2)[i & 3]); }\n"
    "ivec3 yuv(int y, int u, int v) {\n"
    "    int c = 298 * (y - 16) + 128;\n"
    "    u -= 128;\n"
    "    v -= 128;\n"
    "    return clamp(ivec3(c + k.x * v, c - k.y * u - k.z * v, c + k.w * u) >> 8, 0, 255);\n"
    "}\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy), q = p - rect.xy;\n"
    "    ivec3 c = ivec3(0);\n"
    "    if (all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, rect.zw))) {\n"
    "        ivec2 s = q * dim.xy / rect.zw;\n"
    "        int line = s.y * dim.z;\n"
    "        if (fmt == 0) {\n" /* UYVY */
    "            ivec4 t = ivec4(texelFetch(src, (line >> 2) + (s.x >> 1)));\n"
    "            c = yuv((s.x & 1) == 1 ? t.w : t.y, t.x, t.z);\n"
    "        } else if (fmt <= 2) {\n" /* NV16, NV12 */
    "            int uv = dim.w + (fmt == 2 ? s.y / 2 : s.y) * dim.z + (s.x & ~1);\n"
    "            c = yuv(at(line + s.x), at(uv), at(uv + 1));\n"
    "        } else {\n" /* XRGB8888, XBGR8888 */
    "            ivec3 t = ivec3(texelFetch(src, (line >> 2) + s.x).xyz);\n"
    "            c = fmt == 3 ? t.zyx : t;\n"
    "        }\n"
    "    }\n"
    "    q = p - orect.xy;\n"
    "    if (all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, orect.zw))) {\n"
    "        ivec2 s = q * odim.xy / orect.zw;\n"
    "        ivec4 t = ivec4(texelFetch(ovl, s.y * (odim.z >> 2) + s.x));\n"
    "        c = (t.zyx * t.w + c * (255 - t.w) + 127) / 255;\n"
    "    }\n"
    "    color = vec4(vec3(c) / 255.0, 1.0);\n"
    "}\n";

static bool gpu_program(void)
{
    const char *src[2] = { VERT, FRAG };
    const GLenum type[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
    gpu.prog = gl.CreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint s = gl.CreateShader(type[i]);
        gl.ShaderSource(s, 1, &src[i], NULL);
        gl.CompileShader(s);
        gl.AttachShader(gpu.prog, s);
    }
    gl.LinkProgram(gpu.prog);
    GLint ok = 0;
    gl.GetProgramiv(gpu.prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[256] = "";
        gl.GetProgramInfoLog(gpu.prog, sizeof log, NULL, log);
        LOG("gpu: the shader doesn't build: %s", log);
        return false;
    }
    gpu.u_src = gl.GetUniformLocation(gpu.prog, "src");
    gpu.u_ovl = gl.GetUniformLocation(gpu.prog, "ovl");
    gpu.u_rect = gl.GetUniformLocation(gpu.prog, "rect");
    gpu.u_orect = gl.GetUniformLocation(gpu.prog, "orect");
    gpu.u_dim = gl.GetUniformLocation(gpu.prog, "dim");
    gpu.u_odim = gl.GetUniformLocation(gpu.prog, "odim");
    gpu.u_fmt = gl.GetUniformLocation(gpu.prog, "fmt");
    gpu.u_k = gl.GetUniformLocation(gpu.prog, "k");
    return true;
}

/* The OpenGL context on display device fd. fd < 0: on no device, drawn by the CPU (the tests). NULL, or why not. */
static const char *gpu_open(int fd)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    void *gbm = fd >= 0 ? dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL) : NULL;
    if (!egl || (fd >= 0 && !gbm))
        return "Mesa's libraries (libEGL, libgbm) are not installed";
#define SYM(lib, p, name) ((*(void **)&(p) = dlsym(lib, name)) != NULL)
    __typeof__(&eglInitialize) init;
    __typeof__(&eglBindAPI) bind;
    __typeof__(&eglCreateContext) context;
    __typeof__(&eglMakeCurrent) current;
    if (!SYM(egl, gpu.proc, "eglGetProcAddress") || !SYM(egl, init, "eglInitialize") || !SYM(egl, bind, "eglBindAPI") ||
        !SYM(egl, context, "eglCreateContext") || !SYM(egl, current, "eglMakeCurrent"))
        return "libEGL is not usable";
    if (fd >= 0) {
        __typeof__(&gbm_create_device) create;
        if (!SYM(gbm, create, "gbm_create_device") || !SYM(gbm, gpu.bo_create, "gbm_bo_create") ||
            !SYM(gbm, gpu.bo_destroy, "gbm_bo_destroy") || !SYM(gbm, gpu.bo_handle, "gbm_bo_get_handle") ||
            !SYM(gbm, gpu.bo_stride, "gbm_bo_get_stride"))
            return "libgbm is not usable";
        if (!(gpu.gbm = create(fd)))
            return "no graphics driver for this card";
    }
#undef SYM
    PFNEGLGETPLATFORMDISPLAYEXTPROC display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)(void *)gpu.proc("eglGetPlatformDisplayEXT");
    gpu.image_create = (PFNEGLCREATEIMAGEKHRPROC)(void *)gpu.proc("eglCreateImageKHR");
    gpu.image_destroy = (PFNEGLDESTROYIMAGEKHRPROC)(void *)gpu.proc("eglDestroyImageKHR");
    if (!display || !gpu.image_create || !gpu.image_destroy)
        return "EGL lacks an extension";
    gpu.dpy = display(fd >= 0 ? EGL_PLATFORM_GBM_KHR : EGL_PLATFORM_SURFACELESS_MESA,
                      fd >= 0 ? (void *)gpu.gbm : (void *)EGL_DEFAULT_DISPLAY, NULL);
    if (gpu.dpy == EGL_NO_DISPLAY || !init(gpu.dpy, NULL, NULL) || !bind(EGL_OPENGL_ES_API))
        return "EGL doesn't start";
    /* Told when the card was reset, where the driver can: the CPU takes over then. */
    const EGLint robust[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                              EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET, EGL_NONE };
    const EGLint plain[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE };
    EGLContext ctx = context(gpu.dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, robust);
    if (ctx == EGL_NO_CONTEXT)
        ctx = context(gpu.dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, plain);
    if (ctx == EGL_NO_CONTEXT || !current(gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
        return "the card has no OpenGL ES 3.2";
#define F(type, name)                                                                                                  \
    if (!(gl.name = (type)(void *)gpu.proc("gl" #name)))                                                                   \
        return "gl" #name " is missing";
    GL_FUNCS(F)
#undef F
    const char *ext = (const char *)gl.GetString(GL_EXTENSIONS), *name = (const char *)gl.GetString(GL_RENDERER);
    if (!ext || !strstr(ext, "GL_EXT_buffer_storage") || (fd >= 0 && !strstr(ext, "GL_OES_EGL_image")))
        return "the card's OpenGL lacks an extension";
    if (fd >= 0 && (!name || strstr(name, "llvmpipe") || strstr(name, "softpipe")))
        return "no 3D driver for this card";
    gl.GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &gpu.max_texels);
    return gpu_program() ? NULL : "the shader doesn't build";
}

void gpu_start(void)
{
    if (gpu.tried || drm_fd < 0)
        return;
    gpu.tried = true;
    if (!strcmp(cfg("PINDI_GPU", "1"), "0")) {
        LOG("gpu: off (PINDI_GPU=0): pictures are drawn by the CPU");
        return;
    }
    const char *why = gpu_open(drm_fd);
    gpu.ok = !why;
    if (why)
        LOG("gpu: %s: pictures are drawn by the CPU", why);
    else
        LOG("gpu: pictures are drawn by %s", (const char *)gl.GetString(GL_RENDERER));
}

/* Something failed while drawing: the CPU draws from now on. The pictures' memory stays readable. */
static void gpu_failed(const char *what)
{
    LOG("gpu: %s: pictures are drawn by the CPU from now on", what);
    gpu.ok = false;
}

/* A picture as buf_create_cpu's, in memory the card reads too (cached, so the CPU reads it as fast). */
bool gpu_buf_create(int w, int h, uint32_t fmt, struct buf *b)
{
    if (!gpu.ok || !buf_layout(w, h, fmt, b))
        return false;
    struct gpu_buf *g = b->size / 4 <= (uint64_t)gpu.max_texels ? calloc(1, sizeof *g) : NULL;
    if (!g) {
        memset(b, 0, sizeof *b);
        return false;
    }
    b->gpu = g;
    const GLbitfield map = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
    while (gl.GetError() != GL_NO_ERROR) { }
    gl.GenBuffers(1, &g->bo);
    gl.BindBuffer(GL_TEXTURE_BUFFER, g->bo);
    gl.BufferStorageEXT(GL_TEXTURE_BUFFER, (GLsizeiptr)b->size, NULL, map | GL_CLIENT_STORAGE_BIT_EXT);
    b->map = gl.MapBufferRange(GL_TEXTURE_BUFFER, 0, (GLsizeiptr)b->size, map);
    gl.GenTextures(1, &g->tex);
    gl.BindTexture(GL_TEXTURE_BUFFER, g->tex);
    gl.TexBuffer(GL_TEXTURE_BUFFER, GL_RGBA8UI, g->bo);
    if (b->map && gl.GetError() == GL_NO_ERROR)
        return true;
    gpu_buf_destroy(b);
    return false;
}

void gpu_buf_destroy(struct buf *b)
{
    struct gpu_buf *g = b->gpu;
    if (b->fb)
        drmModeRmFB(drm_fd, b->fb);
    gl.DeleteTextures(1, &g->tex); /* (0 is ignored) */
    gl.DeleteBuffers(1, &g->bo);
    gl.DeleteFramebuffers(1, &g->fbo);
    gl.DeleteRenderbuffers(1, &g->rbo);
    if (g->img)
        gpu.image_destroy(gpu.dpy, g->img);
    if (g->bo_scr)
        gpu.bo_destroy(g->bo_scr);
    free(g);
    memset(b, 0, sizeof *b);
}

/* A screen buffer the card draws in and the display shows. */
static bool gpu_scr_create(int w, int h, struct buf *b)
{
    memset(b, 0, sizeof *b);
    struct gpu_buf *g = calloc(1, sizeof *g);
    if (!g)
        return false;
    b->gpu = g;
    b->w = w;
    b->h = h;
    b->fmt = DRM_FORMAT_XRGB8888;
    const uint32_t use = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    g->bo_scr = gpu.bo_create(gpu.gbm, (uint32_t)w, (uint32_t)h, GBM_FORMAT_XRGB8888, use | GBM_BO_USE_LINEAR);
    if (!g->bo_scr)
        g->bo_scr = gpu.bo_create(gpu.gbm, (uint32_t)w, (uint32_t)h, GBM_FORMAT_XRGB8888, use);
    if (!g->bo_scr)
        goto fail;
    uint32_t handles[4] = { gpu.bo_handle(g->bo_scr).u32 }, pitches[4] = { gpu.bo_stride(g->bo_scr) }, offsets[4] = { 0 };
    b->pitch = pitches[0];
    if (drmModeAddFB2(drm_fd, (uint32_t)w, (uint32_t)h, b->fmt, handles, pitches, offsets, &b->fb, 0))
        goto fail;
    g->img = gpu.image_create(gpu.dpy, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR, (EGLClientBuffer)g->bo_scr, NULL);
    if (!g->img)
        goto fail;
    gl.GenRenderbuffers(1, &g->rbo);
    gl.BindRenderbuffer(GL_RENDERBUFFER, g->rbo);
    gl.EGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, g->img);
    gl.GenFramebuffers(1, &g->fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->rbo);
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        return true;
fail:
    gpu_buf_destroy(b);
    return false;
}

/* Picture b at r (x, y, w, h) on the W x H framebuffer fbo, black around it, the overlay ov (NULL: none) at ovr. */
static bool gpu_draw(GLuint fbo, int W, int H, const struct buf *b, const int r[4], const struct buf *ov,
                     const int ovr[4])
{
    int fmt = b->fmt == DRM_FORMAT_UYVY ? 0 : b->fmt == DRM_FORMAT_NV16 ? 1 : b->fmt == DRM_FORMAT_NV12 ? 2 :
              b->fmt == DRM_FORMAT_XRGB8888 ? 3 : b->fmt == DRM_FORMAT_XBGR8888 ? 4 : -1;
    if (fmt < 0)
        return false;
    int k[4];
    soft_colours(b->h, k);
    while (gl.GetError() != GL_NO_ERROR) { }
    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl.Viewport(0, 0, W, H);
    gl.Disable(GL_DITHER);
    gl.UseProgram(gpu.prog);
    gl.ActiveTexture(GL_TEXTURE1);
    gl.BindTexture(GL_TEXTURE_BUFFER, ((const struct gpu_buf *)(ov ? ov : b)->gpu)->tex);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_BUFFER, ((const struct gpu_buf *)b->gpu)->tex);
    gl.Uniform1i(gpu.u_src, 0);
    gl.Uniform1i(gpu.u_ovl, 1);
    gl.Uniform1i(gpu.u_fmt, fmt);
    gl.Uniform4i(gpu.u_rect, r[0], r[1], r[2], r[3]);
    gl.Uniform4i(gpu.u_dim, b->w, b->h, (GLint)b->pitch, (GLint)b->uv_off);
    gl.Uniform4i(gpu.u_k, k[0], k[1], k[2], k[3]);
    if (ov) {
        gl.Uniform4i(gpu.u_orect, ovr[0], ovr[1], ovr[2], ovr[3]);
        gl.Uniform4i(gpu.u_odim, ov->w, ov->h, (GLint)ov->pitch, 0);
    } else {
        gl.Uniform4i(gpu.u_orect, 0, 0, 0, 0);
    }
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    gl.Flush(); /* the display waits for the card to finish before it shows the buffer */
    return gl.GetError() == GL_NO_ERROR;
}

/* soft_frame by the card; NULL: not possible, the CPU draws this one. */
struct buf *gpu_frame(struct output *o, const struct buf *b, double ar, const struct buf *ov, double ov_ar)
{
    if (!gpu.ok || !b->gpu || (ov && !ov->gpu))
        return NULL;
    if (gl.GetGraphicsResetStatus() != GL_NO_ERROR) {
        gpu_failed("the graphics card was reset");
        return NULL;
    }
    struct buf *s = &o->gscr[o->gscr_next];
    if (s->w != o->W || s->h != o->H) {
        for (int i = 0; i < 2; i++)
            buf_destroy(&o->gscr[i]);
        o->gscr_next = 0;
        s = &o->gscr[0];
        if (!gpu_scr_create(o->W, o->H, &o->gscr[0]) || !gpu_scr_create(o->W, o->H, &o->gscr[1])) {
            buf_destroy(&o->gscr[0]);
            gpu_failed("no screen buffers on the card");
            return NULL;
        }
    }
    int r[4], ovr[4] = { 0 };
    fit_rect(o, ar, &r[0], &r[1], &r[2], &r[3]);
    if (ov)
        fit_rect(o, ov_ar, &ovr[0], &ovr[1], &ovr[2], &ovr[3]);
    if (!gpu_draw(((struct gpu_buf *)s->gpu)->fbo, o->W, o->H, b, r, ov, ovr)) {
        gpu_failed("drawing failed");
        return NULL;
    }
    return s;
}

#else /* built without Mesa's headers */

void gpu_start(void) { }

bool gpu_buf_create(int w, int h, uint32_t fmt, struct buf *b)
{
    (void)w; (void)h; (void)fmt; (void)b;
    return false;
}

void gpu_buf_destroy(struct buf *b) { (void)b; }

struct buf *gpu_frame(struct output *o, const struct buf *b, double ar, const struct buf *ov, double ov_ar)
{
    (void)o; (void)b; (void)ar; (void)ov; (void)ov_ar;
    return NULL;
}

#endif
