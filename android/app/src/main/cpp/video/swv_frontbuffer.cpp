// EXPERIMENT (research 02 §7.3/§7.5/§11): front-buffer presentation. The decoded image is drawn by the GPU,
// rotated by 90 degrees, straight into a single-buffered, auto-refreshed EGL window surface of a PORTRAIT window,
// so the DPU scans it out at every TE without SurfaceFlinger's latch->present pipeline. Constraints from the
// Qualcomm HAL: no rotation/scaling on the layer, the stream must be the only app layer (use the window's own
// surface, not a SurfaceView). Not the default path.
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include "swv_frontbuffer.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include <map>

#ifndef EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID
#define EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID 0x314C
#endif
#ifndef EGL_MUTABLE_RENDER_BUFFER_BIT_KHR
#define EGL_MUTABLE_RENDER_BUFFER_BIT_KHR 0x1000
#endif

namespace swv {

namespace {
const char *kVs = R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    v_uv = vec2(p.x, 1.0 - p.y); // window space, origin top-left
})";
// Portrait window (W=1080 x H=1920) showing a landscape stream rotated like the display's ROT_90:
// output (u,v) samples source (v, 1-u).
const char *kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
uniform samplerExternalOES u_tex;
uniform vec2 u_crop; // visible fraction of the buffer (crop / buffer size)
in vec2 v_uv;
out vec4 o;
void main() {
    vec2 s = vec2(v_uv.y, 1.0 - v_uv.x) * u_crop;
    o = vec4(texture(u_tex, s).rgb, 1.0);
})";

GLuint sh(GLenum t, const char *src) {
    GLuint s = glCreateShader(t);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        SWV_LOGE("fb shader: %s", log);
    }
    return s;
}
}  // namespace

struct FrontBuffer::Gl {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    GLuint prog = 0, tex = 0;
    GLint u_crop = -1;
    int w = 0, h = 0;
    bool single = false;
    std::map<AHardwareBuffer *, EGLImageKHR> images;
};

FrontBuffer::FrontBuffer(ANativeWindow *win, bool single_buffer, Shown shown, Release release)
    : win_(win), want_single_(single_buffer), shown_(std::move(shown)), release_(std::move(release)) {
    ANativeWindow_acquire(win_);
    thread_ = std::thread([this] { loop(); });
}

FrontBuffer::~FrontBuffer() {
    {
        std::lock_guard<std::mutex> l(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (pending_.img) release_(pending_.img, pending_.fence);
    ANativeWindow_release(win_);
}

void FrontBuffer::push(uint32_t id, AImage *img, int fence) {
    std::lock_guard<std::mutex> l(mu_);
    if (pending_.img) {  // latest frame wins
        release_(pending_.img, pending_.fence);
        dropped_++;
    }
    pending_ = {id, img, fence};
    cv_.notify_one();
}

bool FrontBuffer::init(Gl &g) {
    g.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g.dpy, nullptr, nullptr)) return false;
    const char *ext = eglQueryString(g.dpy, EGL_EXTENSIONS);
    bool has_mutable = ext && strstr(ext, "EGL_KHR_mutable_render_buffer");
    bool has_auto = ext && strstr(ext, "EGL_ANDROID_front_buffer_auto_refresh");
    SWV_LOGI("fb: EGL_KHR_mutable_render_buffer=%d EGL_ANDROID_front_buffer_auto_refresh=%d", has_mutable, has_auto);
    EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                      EGL_SURFACE_TYPE, EGL_WINDOW_BIT | (has_mutable ? EGL_MUTABLE_RENDER_BUFFER_BIT_KHR : 0),
                      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(g.dpy, attrs, &cfg, 1, &n) || n < 1) { SWV_LOGE("fb: no config"); return false; }
    const EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g.ctx = eglCreateContext(g.dpy, cfg, EGL_NO_CONTEXT, cattr);
    g.surf = eglCreateWindowSurface(g.dpy, cfg, win_, nullptr);
    if (g.surf == EGL_NO_SURFACE || !eglMakeCurrent(g.dpy, g.surf, g.surf, g.ctx)) { SWV_LOGE("fb: surface"); return false; }
    eglQuerySurface(g.dpy, g.surf, EGL_WIDTH, &g.w);
    eglQuerySurface(g.dpy, g.surf, EGL_HEIGHT, &g.h);
    eglSwapInterval(g.dpy, 0);
    if (want_single_ && has_mutable) {
        bool a = eglSurfaceAttrib(g.dpy, g.surf, EGL_RENDER_BUFFER, EGL_SINGLE_BUFFER);
        bool b = has_auto && eglSurfaceAttrib(g.dpy, g.surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, EGL_TRUE);
        // the render-buffer change takes effect at the next swap
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        eglSwapBuffers(g.dpy, g.surf);
        EGLint rb = 0;
        eglQueryContext(g.dpy, g.ctx, EGL_RENDER_BUFFER, &rb);
        g.single = rb == EGL_SINGLE_BUFFER;
        SWV_LOGI("fb: single-buffer request %d, auto-refresh request %d -> context render buffer %s", a, b,
                 g.single ? "SINGLE" : "BACK");
    }
    SWV_LOGI("fb: window %dx%d, mode %s", g.w, g.h, g.single ? "front buffer" : "double buffered (swap per frame)");
    GLuint p = glCreateProgram();
    glAttachShader(p, sh(GL_VERTEX_SHADER, kVs));
    glAttachShader(p, sh(GL_FRAGMENT_SHADER, kFs));
    glLinkProgram(p);
    g.prog = p;
    g.u_crop = glGetUniformLocation(p, "u_crop");
    glGenTextures(1, &g.tex);
    return true;
}

void FrontBuffer::loop() {
    raise_thread_priority_fb();
    Gl g;
    bool ok = init(g);
    single_ = g.single;
    for (;;) {
        Pending p;
        {
            std::unique_lock<std::mutex> l(mu_);
            cv_.wait(l, [&] { return stop_ || pending_.img; });
            if (stop_) break;
            p = pending_;
            pending_ = {};
        }
        if (!ok) { release_(p.img, p.fence); continue; }
        AHardwareBuffer *ahb = nullptr;
        AImage_getHardwareBuffer(p.img, &ahb);
        EGLImageKHR eimg;
        auto it = g.images.find(ahb);
        if (it == g.images.end()) {
            EGLClientBuffer cb = eglGetNativeClientBufferANDROID(ahb);
            const EGLint a[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
            eimg = eglCreateImageKHR(g.dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, a);
            AHardwareBuffer_acquire(ahb);
            g.images[ahb] = eimg;
        } else {
            eimg = it->second;
        }
        // GPU waits for the decoder's output fence (no CPU stall)
        if (p.fence >= 0) {
            const EGLint fa[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, p.fence, EGL_NONE};
            EGLSyncKHR s = eglCreateSyncKHR(g.dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, fa);  // takes the fd
            if (s != EGL_NO_SYNC_KHR) {
                eglWaitSyncKHR(g.dpy, s, 0);
                eglDestroySyncKHR(g.dpy, s);
            } else {
                close(p.fence);
            }
        }
        AImageCropRect crop{0, 0, 0, 0};
        AImage_getCropRect(p.img, &crop);
        AHardwareBuffer_Desc d;
        AHardwareBuffer_describe(ahb, &d);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, g.tex);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)eimg);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glViewport(0, 0, g.w, g.h);
        glUseProgram(g.prog);
        glUniform2f(g.u_crop, crop.right > 0 ? (float)crop.right / d.width : 1.f,
                    crop.bottom > 0 ? (float)crop.bottom / d.height : 1.f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        int64_t t_submit = now_ns();
        if (!g.single) eglSwapBuffers(g.dpy, g.surf);
        const EGLint na[] = {EGL_NONE};
        EGLSyncKHR done = eglCreateSyncKHR(g.dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, na);
        glFlush();
        if (g.single) eglSwapBuffers(g.dpy, g.surf);  // shared-buffer mode: notifies the compositor, no queueing
        static auto dup_fence =
            (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");  // not in libEGL's NDK exports
        int fd = (done != EGL_NO_SYNC_KHR && dup_fence) ? dup_fence(g.dpy, done) : -1;
        if (done != EGL_NO_SYNC_KHR) eglDestroySyncKHR(g.dpy, done);
        // the decoder may reuse the buffer once the GPU has read it
        release_(p.img, fd >= 0 ? dup(fd) : -1);
        if (shown_) shown_(p.id, t_submit, fd);  // receiver owns fd
        else if (fd >= 0) close(fd);
    }
    for (auto &kv : g.images) {
        eglDestroyImageKHR(g.dpy, kv.second);
        AHardwareBuffer_release(kv.first);
    }
    if (g.dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g.surf != EGL_NO_SURFACE) eglDestroySurface(g.dpy, g.surf);
        if (g.ctx != EGL_NO_CONTEXT) eglDestroyContext(g.dpy, g.ctx);
    }
}

void FrontBuffer::raise_thread_priority_fb() {
    setpriority(PRIO_PROCESS, 0, -10);
}

}  // namespace swv
