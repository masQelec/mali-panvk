#ifndef EGL_FBDEV_CONTEXT_H
#define EGL_FBDEV_CONTEXT_H

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <string.h>

#define FUNCTIONS(X) \
    X(eglGetDisplay) \
    X(eglInitialize) \
    X(eglQueryString) \
    X(eglGetError) \
    X(eglBindAPI) \
    X(eglChooseConfig) \
    X(eglCreateWindowSurface) \
    X(eglDestroySurface) \
    X(eglQuerySurface) \
    X(eglSwapInterval) \
    X(eglSwapBuffers) \
    X(eglCreateContext) \
    X(eglMakeCurrent) \
    X(eglDestroyContext) \
    X(eglTerminate) \
    X(eglGetProcAddress) \
    X(glGetString) \
    X(glGetError) \
    X(glGenTextures) \
    X(glBindTexture) \
    X(glTexParameteri) \
    X(glTexImage2D) \
    X(glDeleteTextures) \
    X(glGenFramebuffers) \
    X(glBindFramebuffer) \
    X(glFramebufferTexture2D) \
    X(glCheckFramebufferStatus) \
    X(glDeleteFramebuffers) \
    X(glCreateShader) \
    X(glShaderSource) \
    X(glCompileShader) \
    X(glGetShaderiv) \
    X(glDeleteShader) \
    X(glCreateProgram) \
    X(glAttachShader) \
    X(glBindAttribLocation) \
    X(glLinkProgram) \
    X(glGetProgramiv) \
    X(glUseProgram) \
    X(glDeleteProgram) \
    X(glGenBuffers) \
    X(glBindBuffer) \
    X(glBufferData) \
    X(glDeleteBuffers) \
    X(glVertexAttribPointer) \
    X(glEnableVertexAttribArray) \
    X(glActiveTexture) \
    X(glDisable) \
    X(glViewport) \
    X(glDrawArrays) \
    X(glReadPixels) \
    X(glFinish)


#define FBDEV_MAX_IMAGES 4

struct fbdev_image {
    EGLImageKHR image;
    GLuint texture;
};

struct fbdev_context {
#define DECLARE(n) __typeof__(&n) p_##n;
    FUNCTIONS(DECLARE)
#undef DECLARE

    void *plibrary;
    int display_initialized;
    int ready;
    EGLDisplay pd;
    EGLContext pc;
    EGLSurface surface;

    struct {
        unsigned short width;
        unsigned short height;
    } native_window;

    struct fbdev_image fbdev_images[FBDEV_MAX_IMAGES];

    unsigned fbdev_image_count;

    GLuint ps, pp, pv;
    int pw, ph;

    PFNEGLDESTROYIMAGEKHRPROC pdestroy_image;
    PFNEGLCREATEIMAGEKHRPROC fbdev_create_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC fbdev_image_texture;
};

_Static_assert(
    sizeof(((struct fbdev_context *)0)->native_window)==4,
    "Unexpected window ABI");

static GLuint persistent_shader(struct fbdev_context *ctx, GLenum type, const char *source)
{
    GLuint s = ctx->p_glCreateShader(type);
    GLint ok = 0;

    ctx->p_glShaderSource(s,1,&source,NULL);
    ctx->p_glCompileShader(s);
    ctx->p_glGetShaderiv(s,GL_COMPILE_STATUS,&ok);

    if (!ok) {
        if (s)
            ctx->p_glDeleteShader(s);
        return 0;
    }
    return s;
}

static int persistent_init(struct fbdev_context *ctx, const char *path, int w, int h)
{
    if (!ctx || !path || ctx->plibrary ||
        w <= 0 || h <= 0 ||
        w > 65535 || h > 65535)
        return 0;

    ctx->plibrary = dlopen(path,RTLD_NOW|RTLD_LOCAL);

    if (!ctx->plibrary)
        return 0;

#define RESOLVE(n) \
    ctx->p_##n = (__typeof__(&n))dlsym(ctx->plibrary,#n); \
    if (!ctx->p_##n) { puts("MISSING=" #n); return 0; }

    FUNCTIONS(RESOLVE)
#undef RESOLVE

    ctx->pw = w;
    ctx->ph = h;

    ctx->pd = ctx->p_eglGetDisplay(EGL_DEFAULT_DISPLAY);

    if (ctx->pd == EGL_NO_DISPLAY ||
        !ctx->p_eglInitialize(ctx->pd,NULL,NULL))
        return 0;

    ctx->display_initialized = 1;

    const char *ext =
        ctx->p_eglQueryString(ctx->pd,EGL_EXTENSIONS);

    if (!ext ||
        !strstr(ext,"EGL_EXT_image_dma_buf_import"))
        return 0;

    const EGLint ca[] = {
        EGL_CONTEXT_CLIENT_VERSION,2,
        EGL_NONE
    };

    if (!ctx->p_eglBindAPI(EGL_OPENGL_ES_API))
        return 0;


    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE,EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE,8,
        EGL_GREEN_SIZE,8,
        EGL_BLUE_SIZE,8,
        EGL_ALPHA_SIZE,8,
        EGL_NONE
    };

    EGLConfig config;
    EGLint count=0;

    if (!ctx->p_eglChooseConfig(
        ctx->pd,config_attrs,&config,1,&count)
        || count<1) {
        printf("EGL_CONFIG_FAIL=0x%x\n",ctx->p_eglGetError());
        return 0;
    }

    ctx->native_window.width=w;
    ctx->native_window.height=h;

    ctx->surface=ctx->p_eglCreateWindowSurface(
        ctx->pd,config,
        (EGLNativeWindowType)&ctx->native_window,NULL);

    if (ctx->surface==EGL_NO_SURFACE) {
        printf("EGL_SURFACE_FAIL=0x%x\n",ctx->p_eglGetError());
        return 0;
    }

    EGLint sw=0,sh=0;

    if (!ctx->p_eglQuerySurface(ctx->pd,ctx->surface,EGL_WIDTH,&sw)
        || !ctx->p_eglQuerySurface(ctx->pd,ctx->surface,EGL_HEIGHT,&sh))
        return 0;

    printf("EGL_SURFACE_SIZE=%dx%d\n",sw,sh);

    if (sw!=w || sh!=h)
        return 0;

    ctx->pc=ctx->p_eglCreateContext(
        ctx->pd,config,EGL_NO_CONTEXT,ca);

    if (ctx->pc==EGL_NO_CONTEXT ||
        !ctx->p_eglMakeCurrent(ctx->pd,ctx->surface,ctx->surface,ctx->pc)) {
        printf("EGL_CONTEXT_FAIL=0x%x\n",ctx->p_eglGetError());
        return 0;
    }

    if (!ctx->p_eglSwapInterval(ctx->pd,1)) {
        printf("EGL_VSYNC_FAIL=0x%x\n",ctx->p_eglGetError());
        return 0;
    }

    puts("EGL_WINDOW_SURFACE=PASS");
    puts("EGL_SWAP_INTERVAL=1");


    ctx->fbdev_create_image =
        (PFNEGLCREATEIMAGEKHRPROC)
        ctx->p_eglGetProcAddress("eglCreateImageKHR");

    ctx->pdestroy_image =
        (PFNEGLDESTROYIMAGEKHRPROC)
        ctx->p_eglGetProcAddress("eglDestroyImageKHR");

    ctx->fbdev_image_texture =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
        ctx->p_eglGetProcAddress(
            "glEGLImageTargetTexture2DOES");

    if (!ctx->fbdev_create_image ||
        !ctx->pdestroy_image ||
        !ctx->fbdev_image_texture)
        return 0;

    ctx->p_glBindFramebuffer(GL_FRAMEBUFFER,0);

    const char *vs =
        "attribute vec2 pos;"
        "varying highp vec2 uv;"
        "void main(){"
        "gl_Position=vec4(pos,0.0,1.0);"
        "uv=vec2(pos.x*0.5+0.5,0.5-pos.y*0.5);"
        "}";

    const char *fs =
        "precision highp float;"
        "varying highp vec2 uv;"
        "uniform sampler2D tex;"
        "void main(){"
        "gl_FragColor=texture2D(tex,uv);"
        "}";

    GLuint v = persistent_shader(ctx, GL_VERTEX_SHADER,vs);
    GLuint f = persistent_shader(ctx, GL_FRAGMENT_SHADER,fs);

    if (!v || !f) {
        if (v)
            ctx->p_glDeleteShader(v);
        if (f)
            ctx->p_glDeleteShader(f);
        return 0;
    }

    ctx->pp = ctx->p_glCreateProgram();
    ctx->p_glAttachShader(ctx->pp,v);
    ctx->p_glAttachShader(ctx->pp,f);
    ctx->p_glBindAttribLocation(ctx->pp,0,"pos");
    ctx->p_glLinkProgram(ctx->pp);

    GLint linked = 0;
    ctx->p_glGetProgramiv(ctx->pp,GL_LINK_STATUS,&linked);

    ctx->p_glDeleteShader(v);
    ctx->p_glDeleteShader(f);

    if (!linked)
        return 0;

    ctx->p_glUseProgram(ctx->pp);

    const GLfloat vertices[] = {
        -1,-1, 3,-1, -1,3
    };

    ctx->p_glGenBuffers(1,&ctx->pv);
    ctx->p_glBindBuffer(GL_ARRAY_BUFFER,ctx->pv);

    ctx->p_glBufferData(GL_ARRAY_BUFFER,
        sizeof(vertices),vertices,GL_STATIC_DRAW);

    ctx->p_glVertexAttribPointer(
        0,2,GL_FLOAT,GL_FALSE,0,NULL);

    ctx->p_glEnableVertexAttribArray(0);

    ctx->p_glDisable(GL_DITHER);
    ctx->p_glDisable(GL_BLEND);
    ctx->p_glDisable(GL_DEPTH_TEST);
    ctx->p_glDisable(GL_SCISSOR_TEST);

    ctx->p_glViewport(0,0,w,h);

    printf("GLES_RENDERER=%s\n",
        ctx->p_glGetString(GL_RENDERER));

    if (ctx->p_glGetError() != GL_NO_ERROR)
        return 0;

    puts("FBDEV_EGL_CONTEXT=PASS");
    ctx->ready = 1;
    puts("PERSISTENT_GLES_SHADER=PASS");

    return 1;
}



static int fbdev_bind_context(struct fbdev_context *ctx)
{
    if (!ctx || !ctx->ready)
        return 0;

    return ctx->p_eglMakeCurrent(
        ctx->pd,ctx->surface,ctx->surface,ctx->pc);
}

static int fbdev_unbind_context(struct fbdev_context *ctx)
{
    if (!ctx || !ctx->display_initialized)
        return 0;

    return ctx->p_eglMakeCurrent(
        ctx->pd,EGL_NO_SURFACE,EGL_NO_SURFACE,
        EGL_NO_CONTEXT);
}


static int fbdev_import_image(
    struct fbdev_context *ctx,
    struct fbdev_image *img,
    int fd, int offset, int pitch)
{
    if (!img || img->texture ||
        img->image != EGL_NO_IMAGE_KHR ||
        fd < 0 || offset < 0 || pitch <= 0)
        return 0;

    const EGLint attrs[] = {
        EGL_WIDTH, ctx->pw,
        EGL_HEIGHT, ctx->ph,
        EGL_LINUX_DRM_FOURCC_EXT, 0x34324241,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, offset,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch,
        EGL_NONE
    };

    img->image = ctx->fbdev_create_image(
        ctx->pd, EGL_NO_CONTEXT,
        EGL_LINUX_DMA_BUF_EXT, NULL, attrs);

    if (img->image == EGL_NO_IMAGE_KHR)
        return 0;

    ctx->p_glGenTextures(1, &img->texture);
    ctx->p_glBindTexture(GL_TEXTURE_2D, img->texture);

    ctx->p_glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ctx->p_glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    ctx->p_glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    ctx->p_glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    ctx->fbdev_image_texture(
        GL_TEXTURE_2D, img->image);

    /*
     * Any partially created resources remain owned by
     * the swapchain until its checked cleanup.
     */
    GLenum err = ctx->p_glGetError();

    return img->texture && err == GL_NO_ERROR;
}

static int fbdev_release_image(
    struct fbdev_context *ctx,
    struct fbdev_image *img)
{
    if (img->texture) {
        if (ctx->ps == img->texture)
            ctx->ps = 0;

        ctx->p_glDeleteTextures(1, &img->texture);

        if (ctx->p_glGetError() != GL_NO_ERROR)
            return 0;

        img->texture = 0;
    }

    if (img->image != EGL_NO_IMAGE_KHR) {
        if (!ctx->pdestroy_image(ctx->pd, img->image))
            return 0;

        img->image = EGL_NO_IMAGE_KHR;
    }

    return 1;
}



static int persistent_frame(struct fbdev_context *ctx, unsigned frame, int verify)
{
    ctx->p_glActiveTexture(GL_TEXTURE0);
    ctx->p_glBindTexture(GL_TEXTURE_2D,ctx->ps);
    ctx->p_glDrawArrays(GL_TRIANGLES,0,3);
    ctx->p_glFinish();

    GLenum err = ctx->p_glGetError();

    if (err != GL_NO_ERROR) {
        printf("GLES_ERROR=0x%x\n",err);
        return 0;
    }

    if (!verify)
        goto present;

    const unsigned char bg[4] = {
        frame & 255,
        32 + 127 * ((frame >> 8)&1),
        255,255
    };

    const unsigned char red[4] = {255,0,0,255};

    const int xy[5][2] = {
        {2,2},
        {ctx->pw-3,2},
        {2,ctx->ph-3},
        {ctx->pw-3,ctx->ph-3},
        {ctx->pw/2,ctx->ph/2}
    };

    for (unsigned i=0;i<5;i++) {
        unsigned char pixel[4];

        ctx->p_glReadPixels(
            xy[i][0],xy[i][1],1,1,
            GL_RGBA,GL_UNSIGNED_BYTE,pixel);

        if (ctx->p_glGetError() != GL_NO_ERROR)
            return 0;

        const unsigned char *expected =
            i == 4 ? red : bg;

        if (memcmp(pixel,expected,4)) {
            printf(
                "PIXEL_ERROR frame=%u point=%u "
                "expected=%u,%u,%u,%u "
                "actual=%u,%u,%u,%u\n",
                frame,i,
                expected[0],expected[1],
                expected[2],expected[3],
                pixel[0],pixel[1],
                pixel[2],pixel[3]);

            return 0;
        }
    }

present:

    if (!ctx->p_eglSwapBuffers(ctx->pd,ctx->surface)) {
        printf("EGL_SWAP_FAIL=0x%x\\n",ctx->p_eglGetError());
        return 0;
    }

    return 1;
}



static int persistent_close(struct fbdev_context *ctx)
{
    if (!ctx)
        return 0;

    if (!ctx->plibrary)
        return 1;

    int ok = 1;

    ctx->ready = 0;

    if (ctx->display_initialized) {
        int bound = 0;

        if (ctx->pc != EGL_NO_CONTEXT &&
            ctx->surface != EGL_NO_SURFACE) {

            bound = ctx->p_eglMakeCurrent(
                ctx->pd, ctx->surface,
                ctx->surface, ctx->pc);

            if (!bound) {
                fprintf(stderr,
                    "FBDEV: cleanup MakeCurrent failed\n");
                ok = 0;
            }
        }

        if (bound) {
            ctx->p_glFinish();

            if (ctx->pp)
                ctx->p_glDeleteProgram(ctx->pp);

            if (ctx->pv)
                ctx->p_glDeleteBuffers(1, &ctx->pv);
        }

        for (unsigned i = 0;
             i < FBDEV_MAX_IMAGES; i++) {

            struct fbdev_image *img =
                &ctx->fbdev_images[i];

            if (bound && img->texture)
                ctx->p_glDeleteTextures(
                    1, &img->texture);

            if (img->image != EGL_NO_IMAGE_KHR &&
                ctx->pdestroy_image) {

                if (!ctx->pdestroy_image(
                    ctx->pd, img->image))
                    ok = 0;
            }

            img->texture = 0;
            img->image = EGL_NO_IMAGE_KHR;
        }

        if (bound) {
            if (!ctx->p_eglMakeCurrent(
                ctx->pd,
                EGL_NO_SURFACE,
                EGL_NO_SURFACE,
                EGL_NO_CONTEXT)) {

                fprintf(stderr,
                    "FBDEV: cleanup unbind failed\n");

                ok = 0;
            }
        }

        if (ctx->surface != EGL_NO_SURFACE) {
            if (!ctx->p_eglDestroySurface(
                ctx->pd, ctx->surface))
                ok = 0;
        }

        if (ctx->pc != EGL_NO_CONTEXT) {
            if (!ctx->p_eglDestroyContext(
                ctx->pd, ctx->pc))
                ok = 0;
        }

        if (!ctx->p_eglTerminate(ctx->pd))
            ok = 0;
    }

    /*
     * Do not unload the proprietary driver after an
     * EGL failure: it may retain internal references.
     * Process termination is the final recovery boundary.
     */
    if (ok) {
        dlclose(ctx->plibrary);
    } else {
        fprintf(stderr,
            "FBDEV: EGL cleanup incomplete; "
            "driver retained until process exit\n");
    }

    if (ok)
        memset(ctx, 0, sizeof(*ctx));

    return ok;
}


#endif
