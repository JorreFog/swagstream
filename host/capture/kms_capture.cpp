// SPDX-License-Identifier: MIT
#include "swag/capture/kms_capture.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

extern "C" {
#include "kms_common.h"
#include "kms_helper_proto.h"
}

extern char** environ;

namespace swag::capture {

int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

DmabufFds::~DmabufFds() {
    for (int i = 0; i < count; i++)
        if (fds[i] >= 0) ::close(fds[i]);
}

struct KmsCapture::Impl {
    KmsCaptureOptions opt;
    swag_kms_target t{};
    bool direct = false;
    int sock = -1;
    pid_t helper_pid = -1;
    std::string helper_path;
    int64_t last_export_ns = 0, last_ipc_ns = 0;
    uint64_t acquired_sig = 0;  // overlay signature at the last acquire
    uint64_t overlay_frames = 0;
    bool overlay_export_failed_logged = false;

    uint64_t overlay_sig(swag_kms_plane_state* ps, int* n_out) {
        int n = t.n_extra ? swag_kms_extra_planes(&t, ps, SWAG_KMS_MAX_EXTRA) : 0;
        if (n < 0) n = 0;
        if (n_out) *n_out = n;
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        for (int i = 0; i < n; i++) {
            mix(ps[i].plane_id);
            mix(ps[i].fb_id);
            mix(uint32_t(ps[i].crtc_x));
            mix(uint32_t(ps[i].crtc_y));
            mix(ps[i].crtc_w);
            mix(ps[i].crtc_h);
            mix(ps[i].src_x);
            mix(ps[i].src_y);
        }
        return n ? h : 0;
    }

    ~Impl() {
        if (sock >= 0) ::close(sock);
        if (helper_pid > 0) {
            int st;
            waitpid(helper_pid, &st, 0);
        }
        swag_kms_close(&t);
    }

    static bool exists_exec(const std::string& p) { return !p.empty() && access(p.c_str(), X_OK) == 0; }

    std::string find_helper() {
        if (!opt.helper_path.empty()) return opt.helper_path;
        if (const char* e = getenv("SWAG_KMS_HELPER"); e && *e) return e;
        std::string sys = "/usr/local/libexec/swagstream/swag-kms-helper";
        if (exists_exec(sys)) return sys;
        char buf[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n > 0) {
            buf[n] = 0;
            std::string d(buf);
            d = d.substr(0, d.rfind('/'));
            for (const char* rel : {"/swag-kms-helper", "/../capture/swag-kms-helper"})
                if (exists_exec(d + rel)) return d + rel;
        }
        return sys;
    }

    bool spawn_helper(std::string* err) {
        helper_path = find_helper();
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
            *err = std::string("socketpair: ") + strerror(errno);
            return false;
        }
        int child_end = sv[1];
        if (child_end == 3) {  // dup2(3,3) would not clear CLOEXEC
            child_end = fcntl(sv[1], F_DUPFD_CLOEXEC, 10);
            ::close(sv[1]);
        }
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, child_end, 3);
        const char* argv[] = {helper_path.c_str(), opt.connector.c_str(), nullptr};
        char* envp[] = {nullptr};
        pid_t pid;
        int r = posix_spawn(&pid, helper_path.c_str(), &fa, nullptr, const_cast<char**>(argv), envp);
        posix_spawn_file_actions_destroy(&fa);
        ::close(child_end);
        if (r) {
            ::close(sv[0]);
            *err = "spawn " + helper_path + ": " + strerror(r);
            return false;
        }
        sock = sv[0];
        helper_pid = pid;
        swag_kms_reply rep{};
        int fds[4];
        int nfds = 0;
        if (!request(SWAG_KMS_OP_HELLO, 0, rep, fds, nfds, err)) return false;
        if (rep.status == SWAG_KMS_ERR_NO_HANDLES) {
            *err = "swag-kms-helper at " + helper_path +
                   " cannot get GEM handles: it needs the file capability (NEEDS OWNER: sudo setcap "
                   "cap_sys_admin=ep " + helper_path + ")";
            return false;
        }
        return true;
    }

    bool request(uint32_t op, uint32_t expect, swag_kms_reply& rep, int fds[4], int& nfds, std::string* err) {
        swag_kms_request req{SWAG_KMS_PROTO_MAGIC, SWAG_KMS_PROTO_VERSION, op, expect};
        if (send(sock, &req, sizeof req, MSG_NOSIGNAL) != (ssize_t)sizeof req) {
            *err = std::string("helper send: ") + strerror(errno);
            return false;
        }
        iovec iov{&rep, sizeof rep};
        alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 4)];
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof cbuf;
        ssize_t n;
        do {
            n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);
        nfds = 0;
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                nfds = int((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                memcpy(fds, CMSG_DATA(c), sizeof(int) * nfds);
            }
        }
        if (n != (ssize_t)sizeof rep || rep.magic != SWAG_KMS_PROTO_MAGIC) {
            for (int i = 0; i < nfds; i++) ::close(fds[i]);
            nfds = 0;
            *err = "helper reply invalid (helper exited?)";
            return false;
        }
        return true;
    }
};

KmsCapture::KmsCapture() : impl_(std::make_unique<Impl>()) {}
KmsCapture::~KmsCapture() = default;

std::unique_ptr<KmsCapture> KmsCapture::open(const KmsCaptureOptions& opt, std::string* err) {
    std::unique_ptr<KmsCapture> c(new KmsCapture());
    auto& I = *c->impl_;
    I.opt = opt;
    int r = swag_kms_open(&I.t, opt.connector.c_str());
    if (r) {
        *err = "open connector " + opt.connector + ": " + strerror(-r);
        return nullptr;
    }
    if (!I.t.crtc_id) {
        *err = "connector " + opt.connector + " is not lit (enable it, e.g. kscreen-doctor output." + opt.connector +
               ".enable)";
        return nullptr;
    }
    if (opt.allow_direct && swag_kms_can_get_handles(&I.t) > 0) {
        I.direct = true;
        return c;
    }
    if (!I.spawn_helper(err)) return nullptr;
    return c;
}

int64_t KmsCapture::poll_fb_id() {
    uint32_t crtc = 0;
    int64_t fb = swag_kms_current_fb(&impl_->t, &crtc);
    if (fb < 0 || (fb > 0 && crtc != impl_->t.crtc_id)) {
        swag_kms_resolve(&impl_->t);
        fb = swag_kms_current_fb(&impl_->t, nullptr);
    }
    return fb;
}

int64_t KmsCapture::wait_fb_change(int64_t last, double poll_hz, int64_t timeout_ns, int64_t* detect_ns) {
    const int64_t period = int64_t(1e9 / poll_hz);
    const int64_t end = mono_ns() + timeout_ns;
    timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        int64_t fb = poll_fb_id();
        int64_t now = mono_ns();
        if (fb < 0) return fb;
        if (fb != last && fb != 0) {
            if (detect_ns) *detect_ns = now;
            return fb;
        }
        if (impl_->opt.overlays && fb > 0 && impl_->t.n_extra) {
            swag_kms_plane_state ps[SWAG_KMS_MAX_EXTRA];
            if (impl_->overlay_sig(ps, nullptr) != impl_->acquired_sig) {  // cursor moved / overlay changed
                if (detect_ns) *detect_ns = mono_ns();
                return fb;
            }
        }
        if (now >= end) return 0;
        next.tv_nsec += period;
        while (next.tv_nsec >= 1000000000) {
            next.tv_nsec -= 1000000000;
            next.tv_sec++;
        }
        // If we fell behind, resync instead of spinning through missed slots.
        int64_t next_ns = int64_t(next.tv_sec) * 1000000000ll + next.tv_nsec;
        if (next_ns < now) {
            next.tv_sec = now / 1000000000ll;
            next.tv_nsec = now % 1000000000ll + period;
            while (next.tv_nsec >= 1000000000) {
                next.tv_nsec -= 1000000000;
                next.tv_sec++;
            }
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
    }
}

static uint64_t inode_of(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? uint64_t(st.st_ino) : 0;
}

// Export fb `fb` (primary: 0 = current) into `out` (fds + layout). plane_fb: the fb sits on a cursor/overlay plane.
static bool export_into(KmsCapture::Impl& I, uint32_t fb, bool plane_fb, FrameDesc& out, std::string* err);

bool KmsCapture::acquire(FrameDesc& out, std::string* err) {
    auto& I = *impl_;
    int64_t t0 = mono_ns();
    swag_kms_plane_state ps[SWAG_KMS_MAX_EXTRA];
    int nps = 0;
    uint64_t sig = I.opt.overlays ? I.overlay_sig(ps, &nps) : 0;
    if (!export_into(I, 0, false, out, err)) return false;
    I.last_export_ns = I.direct ? mono_ns() - t0 : I.last_export_ns;
    I.last_ipc_ns = I.direct ? 0 : mono_ns() - t0;
    out.overlays.clear();
    for (int i = 0; i < nps; i++) {
        auto buf = std::make_shared<FrameDesc>();
        std::string e2;
        if (!export_into(I, ps[i].fb_id, true, *buf, &e2)) {
            if (!I.overlay_export_failed_logged) {
                fprintf(stderr, "swag capture: cursor/overlay plane %u not captured: %s\n", ps[i].plane_id,
                        e2.c_str());
                I.overlay_export_failed_logged = true;
            }
            continue;
        }
        OverlayDesc o;
        o.buf = std::move(buf);
        o.plane_type = ps[i].type;
        o.dst_x = float(ps[i].crtc_x);
        o.dst_y = float(ps[i].crtc_y);
        o.dst_w = float(ps[i].crtc_w);
        o.dst_h = float(ps[i].crtc_h);
        o.src_x = ps[i].src_x / 65536.0f;
        o.src_y = ps[i].src_y / 65536.0f;
        o.src_w = ps[i].src_w / 65536.0f;
        o.src_h = ps[i].src_h / 65536.0f;
        out.overlays.push_back(std::move(o));
    }
    if (!out.overlays.empty()) I.overlay_frames++;
    I.acquired_sig = sig;
    out.acquire_ns = mono_ns();
    return true;
}

static bool export_into(KmsCapture::Impl& I, uint32_t want_fb, bool plane_fb, FrameDesc& out, std::string* err) {
    auto fds = std::make_shared<DmabufFds>();
    if (I.direct) {
        int64_t fb = plane_fb ? int64_t(want_fb) : swag_kms_current_fb(&I.t, nullptr);
        if (fb <= 0) {
            *err = "no fb on plane";
            return false;
        }
        swag_kms_fb_info info;
        int r = swag_kms_getfb2(I.t.fd, uint32_t(fb), &info);
        if (r) {
            *err = std::string("GETFB2: ") + strerror(-r);
            return false;
        }
        int idx[4], uniq = 0;
        r = swag_kms_export_fb(I.t.fd, &info, fds->fds, &uniq, idx);
        if (r < 0) {
            *err = std::string("export fb: ") + strerror(-r);
            return false;
        }
        fds->count = uniq;
        out.fb_id = info.fb_id;
        out.width = info.width;
        out.height = info.height;
        out.fourcc = info.pixel_format;
        out.modifier = info.modifier;
        out.num_planes = info.num_planes;
        for (int i = 0; i < 4; i++) {
            out.pitches[i] = info.pitches[i];
            out.offsets[i] = info.offsets[i];
            out.fd_index[i] = idx[i];
        }
    } else {
        swag_kms_reply rep{};
        int nfds = 0;
        if (!I.request(plane_fb ? SWAG_KMS_OP_EXPORT_PLANE_FB : SWAG_KMS_OP_EXPORT_PRIMARY, want_fb, rep, fds->fds,
                       nfds, err))
            return false;
        fds->count = nfds;
        if (rep.status != SWAG_KMS_OK) {
            *err = "helper export failed status=" + std::to_string(rep.status) + " err=" + strerror(-rep.err) +
                   (rep.status == SWAG_KMS_ERR_PROTO ? " (old helper? reinstall swag-kms-helper)" : "");
            return false;
        }
        out.fb_id = rep.fb_id;
        out.width = rep.width;
        out.height = rep.height;
        out.fourcc = rep.pixel_format;
        out.modifier = rep.modifier;
        out.num_planes = rep.num_planes;
        for (int i = 0; i < 4; i++) {
            out.pitches[i] = rep.pitches[i];
            out.offsets[i] = rep.offsets[i];
            out.fd_index[i] = rep.fd_index[i];
        }
        if (!plane_fb) I.last_export_ns = rep.export_ns;
    }
    out.buffer_key = fds->count ? inode_of(fds->fds[0]) : 0;
    out.fds = std::move(fds);
    out.acquire_ns = mono_ns();
    return true;
}

uint64_t KmsCapture::overlay_frames() const { return impl_->overlay_frames; }

KmsModeInfo KmsCapture::mode() const {
    KmsModeInfo m;
    m.crtc_id = impl_->t.crtc_id;
    m.plane_id = impl_->t.primary_plane_id;
    m.width = impl_->t.mode_w;
    m.height = impl_->t.mode_h;
    m.refresh_hz = impl_->t.mode_vrefresh_mhz / 1000.0;
    return m;
}

HdrInfo KmsCapture::hdr() const {
    HdrInfo h;
    swag_kms_hdr_state st;
    if (swag_kms_hdr(&impl_->t, &st) != 0) return h;
    h.eotf = st.has_metadata ? st.eotf : 0;
    h.hdr = h.eotf == 2 || h.eotf == 3;
    h.bt2020 = st.colorspace == 9 || st.colorspace == 10;
    memcpy(h.primaries, st.primaries, sizeof h.primaries);
    memcpy(h.white, st.white, sizeof h.white);
    h.max_lum = st.max_lum;
    h.min_lum = st.min_lum;
    h.max_cll = st.max_cll;
    h.max_fall = st.max_fall;
    h.edid_max_lum = st.edid_max_lum;
    return h;
}

bool KmsCapture::via_helper() const { return !impl_->direct; }

std::string KmsCapture::describe() const {
    const auto& I = *impl_;
    std::string s = std::string(I.t.card_path) + " " + I.t.connector_name + " crtc=" + std::to_string(I.t.crtc_id) +
                    " plane=" + std::to_string(I.t.primary_plane_id) + " ";
    s += I.direct ? "export=in-process (process has CAP_SYS_ADMIN or is master)" : "export=helper " + I.helper_path;
    return s;
}

int64_t KmsCapture::last_export_ns() const { return impl_->last_export_ns; }
int64_t KmsCapture::last_export_ipc_ns() const { return impl_->last_ipc_ns; }

}  // namespace swag::capture
