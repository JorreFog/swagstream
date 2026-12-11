// Marker detection for the input->photon harness (03 §7.2): sample a small region of each decoded frame on
// the GPU (the decoder output is PRIVATE/UBWC, not CPU-readable) and report the bits per frame.
// Runs on its own thread with its own EGL context; never on the present path.
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <unistd.h>

#include <algorithm>
#include <map>

#include "swv_marker.h"

namespace swv {

namespace {

const char *kVs = R"(#version 300 es
out vec2 v_uv;
uniform vec4 u_rect; // x0,y0,x1,y1 in normalised buffer coordinates
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); // 0..2 fullscreen tri
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    v_uv = p;
})";

// One output pixel per cell; each samples a 4x4 grid inside its cell and averages (robust to codec noise).
const char *kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES u_tex;
uniform vec4 u_rect;
uniform float u_cells;
out vec4 o;
void main() {
    float cell = floor(gl_FragCoord.x);
    float cw = (u_rect.z - u_rect.x) / u_cells;
    vec3 acc = vec3(0.0);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        vec2 f = (vec2(float(i), float(j)) + 0.5) / 4.0;
        vec2 uv = vec2(u_rect.x + (cell + 0.2 + 0.6 * f.x) * cw, mix(u_rect.y, u_rect.w, 0.2 + 0.6 * f.y));
        acc += texture(u_tex, uv).rgb;
    }
    o = vec4(acc / 16.0, 1.0);
})";

// Probe: raw Y'CbCr (GL_EXT_YUV_target, no YUV->RGB conversion), mean of an 8x8 texel block per point.
const char *kFsProbe = R"(#version 300 es
#extension GL_EXT_YUV_target : require
precision highp float;
uniform __samplerExternal2DY2YEXT u_tex;
uniform vec2 u_pts[32];
uniform vec2 u_texel;
out vec4 o;
void main() {
    int i = int(floor(gl_FragCoord.x));
    vec3 acc = vec3(0.0);
    for (int dy = 0; dy < 8; dy++) for (int dx = 0; dx < 8; dx++)
        acc += texture(u_tex, u_pts[i] + (vec2(float(dx), float(dy)) - 3.5) * u_texel).rgb;
    o = vec4(acc / 64.0, 1.0);
})";

GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        SWV_LOGE("marker shader: %s", log);
    }
    return s;
}

}  // namespace

struct MarkerReader::Gl {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    GLuint prog = 0, fbo = 0, rt = 0, tex = 0;
    GLint u_rect = -1, u_cells = -1, u_pts = -1, u_texel = -1;
    bool probe = false;
    std::map<AHardwareBuffer *, EGLImageKHR> images;

    bool init(int cells, bool probe_mode) {
        probe = probe_mode;
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (!eglInitialize(dpy, nullptr, nullptr)) return false;
        const EGLint cattr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig cfg;
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cattr, &cfg, 1, &n) || n < 1) return false;
        const EGLint ctxattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxattr);
        const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        surf = eglCreatePbufferSurface(dpy, cfg, pb);
        if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) return false;
        prog = glCreateProgram();
        glAttachShader(prog, compile(GL_VERTEX_SHADER, kVs));
        glAttachShader(prog, compile(GL_FRAGMENT_SHADER, probe ? kFsProbe : kFs));
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) return false;
        u_rect = glGetUniformLocation(prog, "u_rect");
        u_cells = glGetUniformLocation(prog, "u_cells");
        u_pts = glGetUniformLocation(prog, "u_pts");
        u_texel = glGetUniformLocation(prog, "u_texel");
        glGenTextures(1, &rt);
        glBindTexture(GL_TEXTURE_2D, rt);
        glTexStorage2D(GL_TEXTURE_2D, 1, probe ? GL_RGBA32F : GL_RGBA8, cells, 1);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
        glGenTextures(1, &tex);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    void fini() {
        if (dpy == EGL_NO_DISPLAY) return;
        for (auto &kv : images) {
            eglDestroyImageKHR(dpy, kv.second);
            AHardwareBuffer_release(kv.first);
        }
        images.clear();
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        dpy = EGL_NO_DISPLAY;
    }

    // Binds the buffer as the external texture; returns false on failure. Fills desc.
    bool bind(AHardwareBuffer *ahb, AHardwareBuffer_Desc &d) {
        EGLImageKHR img;
        auto it = images.find(ahb);
        if (it == images.end()) {
            EGLClientBuffer cb = eglGetNativeClientBufferANDROID(ahb);
            const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
            img = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attr);
            if (img == EGL_NO_IMAGE_KHR) return false;
            AHardwareBuffer_acquire(ahb);
            images[ahb] = img;
        } else {
            img = it->second;
        }
        AHardwareBuffer_describe(ahb, &d);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        return true;
    }

    int read(AHardwareBuffer *ahb, int x, int y, int cell_px, int cells) {
        AHardwareBuffer_Desc d;
        if (!bind(ahb, d)) return -1;
        glViewport(0, 0, cells, 1);
        glUseProgram(prog);
        glUniform4f(u_rect, (float)x / d.width, (float)y / d.height, (float)(x + cell_px * cells) / d.width,
                    (float)(y + cell_px) / d.height);
        glUniform1f(u_cells, (float)cells);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t px[4 * 32];
        glReadPixels(0, 0, cells, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        int bits = 0;
        for (int i = 0; i < cells; i++) {
            int luma = (px[i * 4] * 77 + px[i * 4 + 1] * 150 + px[i * 4 + 2] * 29) >> 8;
            if (luma > 128) bits |= 1 << i;
        }
        return bits;
    }

    bool read_probe(AHardwareBuffer *ahb, const std::vector<std::pair<int, int>> &pts, float code_max, float *out) {
        AHardwareBuffer_Desc d;
        if (!bind(ahb, d)) return false;
        int n = (int)pts.size();
        float p[64];
        for (int i = 0; i < n; i++) {
            p[2 * i] = (pts[i].first + 0.5f) / d.width;
            p[2 * i + 1] = (pts[i].second + 0.5f) / d.height;
        }
        glViewport(0, 0, n, 1);
        glUseProgram(prog);
        glUniform2fv(u_pts, n, p);
        glUniform2f(u_texel, 1.0f / d.width, 1.0f / d.height);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        float px[4 * 32];
        glReadPixels(0, 0, n, 1, GL_RGBA, GL_FLOAT, px);
        if (glGetError() != GL_NO_ERROR) return false;
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 3; c++) out[3 * i + c] = px[4 * i + c] * code_max;
        return true;
    }
};

MarkerReader::MarkerReader(int x, int y, int cell_px, int cells, Done done)
    : x_(x), y_(y), cell_px_(cell_px), cells_(cells < 1 ? 1 : (cells > 32 ? 32 : cells)), done_(std::move(done)) {
    thread_ = std::thread([this] { loop(); });
}

MarkerReader::MarkerReader(const std::vector<std::pair<int, int>> &pts, float code_max, Done done, ProbeDone probe)
    : cells_((int)std::min<size_t>(pts.size(), 32)), done_(std::move(done)), probe_mode_(true),
      pts_(pts.begin(), pts.begin() + std::min<size_t>(pts.size(), 32)), code_max_(code_max), probe_(std::move(probe)) {
    thread_ = std::thread([this] { loop(); });
}

MarkerReader::~MarkerReader() {
    {
        std::lock_guard<std::mutex> l(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    for (auto &j : jobs_) {
        if (j.fence >= 0) close(j.fence);
        AHardwareBuffer_release(j.ahb);
        if (done_) done_(j.id, j.token, -1, 0);
    }
}

void MarkerReader::push(uint32_t id, void *token, AHardwareBuffer *ahb, int fence_fd) {
    AHardwareBuffer_acquire(ahb);
    std::lock_guard<std::mutex> l(mu_);
    // keep the queue short: the harness only needs the newest frames
    while (jobs_.size() >= 3) {
        Job j = jobs_.front();
        jobs_.pop_front();
        if (j.fence >= 0) close(j.fence);
        AHardwareBuffer_release(j.ahb);
        if (done_) done_(j.id, j.token, -1, 0);
    }
    jobs_.push_back({id, token, ahb, fence_fd});
    cv_.notify_one();
}

void MarkerReader::loop() {
    Gl gl;
    bool ok = gl.init(cells_, probe_mode_);
    SWV_LOGI("%s reader: GL init %s, region x=%d y=%d cell=%d cells=%d", probe_mode_ ? "probe" : "marker",
             ok ? "ok" : "FAILED", x_, y_, cell_px_, cells_);
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> l(mu_);
            cv_.wait(l, [&] { return stop_ || !jobs_.empty(); });
            if (stop_) break;
            j = jobs_.front();
            jobs_.pop_front();
        }
        if (j.fence >= 0) {
            fence_wait(j.fence, 100);
            close(j.fence);
        }
        int bits = -1;
        if (ok && probe_mode_) {
            float codes[3 * 32];
            if (gl.read_probe(j.ahb, pts_, code_max_, codes)) {
                bits = 0;
                if (probe_) probe_(j.id, (int)pts_.size(), codes);
            }
        } else if (ok) {
            bits = gl.read(j.ahb, x_, y_, cell_px_, cells_);
        }
        AHardwareBuffer_release(j.ahb);
        if (done_) done_(j.id, j.token, bits, now_ns());
    }
    gl.fini();
}

}  // namespace swv
