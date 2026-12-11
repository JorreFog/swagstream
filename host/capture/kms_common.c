// SPDX-License-Identifier: MIT
#include "kms_common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r == -1 ? -errno : 0;
}

static const char *conn_type_name(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_VGA: return "VGA";
    case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA: return "DVI-A";
    case DRM_MODE_CONNECTOR_Composite: return "Composite";
    case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
    case DRM_MODE_CONNECTOR_eDP: return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL: return "Virtual";
    case DRM_MODE_CONNECTOR_DSI: return "DSI";
    case DRM_MODE_CONNECTOR_WRITEBACK: return "Writeback";
    default: return "Unknown";
    }
}

// Fetch an array of ids from a GET ioctl that uses count/ptr pairs (two-call pattern).
static uint32_t *fetch_ids(uint32_t count) {
    return count ? (uint32_t *)calloc(count, sizeof(uint32_t)) : NULL;
}

static int plane_type(int fd, uint32_t plane_id, uint64_t *type_out) {
    struct drm_mode_obj_get_properties gp;
    memset(&gp, 0, sizeof gp);
    gp.obj_id = plane_id;
    gp.obj_type = DRM_MODE_OBJECT_PLANE;
    int r = xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp);
    if (r) return r;
    uint32_t n = gp.count_props;
    uint32_t *props = fetch_ids(n);
    uint64_t *vals = n ? (uint64_t *)calloc(n, sizeof(uint64_t)) : NULL;
    gp.props_ptr = (uintptr_t)props;
    gp.prop_values_ptr = (uintptr_t)vals;
    r = xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp);
    int found = -ENOENT;
    for (uint32_t i = 0; !r && i < gp.count_props && i < n; i++) {
        struct drm_mode_get_property p;
        memset(&p, 0, sizeof p);
        p.prop_id = props[i];
        if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) continue;
        if (strcmp(p.name, "type") == 0) {
            *type_out = vals[i];
            found = 0;
            break;
        }
    }
    free(props);
    free(vals);
    return r ? r : found;
}

static const char *const k_extra_props[SWAG_KMS_P_COUNT] = {"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_X",
                                                            "SRC_Y",  "SRC_W",  "SRC_H",  "zpos"};

static void extra_prop_ids(int fd, uint32_t plane_id, uint32_t ids[SWAG_KMS_P_COUNT]) {
    memset(ids, 0, sizeof(uint32_t) * SWAG_KMS_P_COUNT);
    uint32_t props[64];
    uint64_t vals[64];
    struct drm_mode_obj_get_properties gp;
    memset(&gp, 0, sizeof gp);
    gp.obj_id = plane_id;
    gp.obj_type = DRM_MODE_OBJECT_PLANE;
    gp.count_props = 64;
    gp.props_ptr = (uintptr_t)props;
    gp.prop_values_ptr = (uintptr_t)vals;
    if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp)) return;
    for (uint32_t i = 0; i < gp.count_props && i < 64; i++) {
        struct drm_mode_get_property p;
        memset(&p, 0, sizeof p);
        p.prop_id = props[i];
        if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) continue;
        for (int k = 0; k < SWAG_KMS_P_COUNT; k++)
            if (strcmp(p.name, k_extra_props[k]) == 0) ids[k] = props[i];
    }
}

int swag_kms_extra_planes(const swag_kms_target *t, swag_kms_plane_state *out, int max) {
    int n = 0;
    for (uint32_t e = 0; e < t->n_extra && n < max; e++) {
        struct drm_mode_get_plane p;
        memset(&p, 0, sizeof p);
        p.plane_id = t->extra[e].id;
        if (xioctl(t->fd, DRM_IOCTL_MODE_GETPLANE, &p)) continue;
        if (p.crtc_id != t->crtc_id || !p.fb_id || !t->crtc_id) continue;
        uint32_t props[64];
        uint64_t vals[64];
        struct drm_mode_obj_get_properties gp;
        memset(&gp, 0, sizeof gp);
        gp.obj_id = p.plane_id;
        gp.obj_type = DRM_MODE_OBJECT_PLANE;
        gp.count_props = 64;
        gp.props_ptr = (uintptr_t)props;
        gp.prop_values_ptr = (uintptr_t)vals;
        if (xioctl(t->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp)) continue;
        uint64_t v[SWAG_KMS_P_COUNT] = {0};
        for (uint32_t i = 0; i < gp.count_props && i < 64; i++)
            for (int k = 0; k < SWAG_KMS_P_COUNT; k++)
                if (t->extra[e].prop[k] && props[i] == t->extra[e].prop[k]) v[k] = vals[i];
        swag_kms_plane_state *o = &out[n++];
        o->plane_id = p.plane_id;
        o->type = t->extra[e].type;
        o->fb_id = p.fb_id;
        o->crtc_x = (int32_t)(int64_t)v[SWAG_KMS_P_CRTC_X];
        o->crtc_y = (int32_t)(int64_t)v[SWAG_KMS_P_CRTC_Y];
        o->crtc_w = (uint32_t)v[SWAG_KMS_P_CRTC_W];
        o->crtc_h = (uint32_t)v[SWAG_KMS_P_CRTC_H];
        o->src_x = (uint32_t)v[SWAG_KMS_P_SRC_X];
        o->src_y = (uint32_t)v[SWAG_KMS_P_SRC_Y];
        o->src_w = (uint32_t)v[SWAG_KMS_P_SRC_W];
        o->src_h = (uint32_t)v[SWAG_KMS_P_SRC_H];
        o->zpos = t->extra[e].prop[SWAG_KMS_P_ZPOS] ? (uint32_t)v[SWAG_KMS_P_ZPOS] : (o->type == 2 ? 1000u : 100u);
    }
    // sort: zpos ascending (cursor last when equal)
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0; j--) {
            swag_kms_plane_state *a = &out[j - 1], *b = &out[j];
            if (a->zpos > b->zpos || (a->zpos == b->zpos && a->type == 2 && b->type != 2)) {
                swag_kms_plane_state tmp = *a;
                *a = *b;
                *b = tmp;
            }
        }
    return n;
}

static int try_card(swag_kms_target *t, const char *path, const char *want) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct drm_set_client_cap cap = {DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1};
    xioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
        close(fd);
        return -ENODEV;
    }
    uint32_t nconn = res.count_connectors;
    uint32_t *conns = fetch_ids(nconn);
    struct drm_mode_card_res res2;
    memset(&res2, 0, sizeof res2);
    res2.connector_id_ptr = (uintptr_t)conns;
    res2.count_connectors = nconn;
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res2)) {
        free(conns);
        close(fd);
        return -ENODEV;
    }
    int found = 0;
    for (uint32_t i = 0; i < nconn && i < res2.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        char name[32];
        snprintf(name, sizeof name, "%s-%u", conn_type_name(c.connector_type), c.connector_type_id);
        if (strcmp(name, want) == 0) {
            t->connector_id = conns[i];
            found = 1;
            break;
        }
    }
    free(conns);
    if (!found) {
        close(fd);
        return -ENOENT;
    }
    t->fd = fd;
    snprintf(t->card_path, sizeof t->card_path, "%s", path);
    snprintf(t->connector_name, sizeof t->connector_name, "%s", want);
    return 0;
}

int swag_kms_open(swag_kms_target *t, const char *connector_name) {
    memset(t, 0, sizeof *t);
    t->fd = -1;
    DIR *d = opendir("/dev/dri");
    if (!d) return -errno;
    struct dirent *e;
    int r = -ENOENT;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "card", 4) != 0) continue;
        char path[64];
        snprintf(path, sizeof path, "/dev/dri/%s", e->d_name);
        if (try_card(t, path, connector_name) == 0) {
            r = 0;
            break;
        }
    }
    closedir(d);
    if (r) return r;
    return swag_kms_resolve(t);
}

int swag_kms_resolve(swag_kms_target *t) {
    t->crtc_id = 0;
    t->primary_plane_id = 0;
    t->n_extra = 0;
    struct drm_mode_get_connector c;
    memset(&c, 0, sizeof c);
    c.connector_id = t->connector_id;
    int r = xioctl(t->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
    if (r) return r;
    if (!c.encoder_id) return 0; // not lit
    struct drm_mode_get_encoder enc;
    memset(&enc, 0, sizeof enc);
    enc.encoder_id = c.encoder_id;
    r = xioctl(t->fd, DRM_IOCTL_MODE_GETENCODER, &enc);
    if (r) return r;
    if (!enc.crtc_id) return 0;
    t->crtc_id = enc.crtc_id;

    struct drm_mode_crtc crtc;
    memset(&crtc, 0, sizeof crtc);
    crtc.crtc_id = t->crtc_id;
    if (!xioctl(t->fd, DRM_IOCTL_MODE_GETCRTC, &crtc) && crtc.mode_valid) {
        t->mode_w = crtc.mode.hdisplay;
        t->mode_h = crtc.mode.vdisplay;
        uint64_t total = (uint64_t)crtc.mode.htotal * crtc.mode.vtotal;
        t->mode_vrefresh_mhz = total ? (uint32_t)((uint64_t)crtc.mode.clock * 1000000ull / total) : 0;
    }

    // crtc index (needed to match possible_crtcs bitmasks)
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    xioctl(t->fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
    uint32_t ncrtc = res.count_crtcs;
    uint32_t *crtcs = fetch_ids(ncrtc);
    struct drm_mode_card_res res2;
    memset(&res2, 0, sizeof res2);
    res2.crtc_id_ptr = (uintptr_t)crtcs;
    res2.count_crtcs = ncrtc;
    xioctl(t->fd, DRM_IOCTL_MODE_GETRESOURCES, &res2);
    for (uint32_t i = 0; i < ncrtc; i++)
        if (crtcs[i] == t->crtc_id) t->crtc_index = i;
    free(crtcs);

    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    r = xioctl(t->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr);
    if (r) return r;
    uint32_t np = pr.count_planes;
    uint32_t *planes = fetch_ids(np);
    pr.plane_id_ptr = (uintptr_t)planes;
    r = xioctl(t->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr);
    for (uint32_t i = 0; !r && i < np; i++) {
        struct drm_mode_get_plane p;
        memset(&p, 0, sizeof p);
        p.plane_id = planes[i];
        if (xioctl(t->fd, DRM_IOCTL_MODE_GETPLANE, &p)) continue;
        if (!(p.possible_crtcs & (1u << t->crtc_index))) continue;
        uint64_t type = 0;
        if (plane_type(t->fd, planes[i], &type)) continue;
        if (type != 1 /* DRM_PLANE_TYPE_PRIMARY */) {
            if (t->n_extra < SWAG_KMS_MAX_EXTRA) {
                t->extra[t->n_extra].id = planes[i];
                t->extra[t->n_extra].type = (uint32_t)type;
                extra_prop_ids(t->fd, planes[i], t->extra[t->n_extra].prop);
                t->n_extra++;
            }
            continue;
        }
        // Prefer the primary plane that is currently on our crtc.
        if (p.crtc_id == t->crtc_id || !t->primary_plane_id) t->primary_plane_id = planes[i];
    }
    free(planes);
    return r;
}

void swag_kms_close(swag_kms_target *t) {
    if (t->fd >= 0) close(t->fd);
    t->fd = -1;
}

int64_t swag_kms_current_fb(const swag_kms_target *t, uint32_t *crtc_out) {
    if (!t->primary_plane_id) return -ENODEV;
    struct drm_mode_get_plane p;
    memset(&p, 0, sizeof p);
    p.plane_id = t->primary_plane_id;
    int r = xioctl(t->fd, DRM_IOCTL_MODE_GETPLANE, &p);
    if (r) return r;
    if (crtc_out) *crtc_out = p.crtc_id;
    return p.fb_id;
}

int swag_kms_getfb2(int fd, uint32_t fb_id, swag_kms_fb_info *out) {
    struct drm_mode_fb_cmd2 cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.fb_id = fb_id;
    int r = xioctl(fd, DRM_IOCTL_MODE_GETFB2, &cmd);
    if (r) return r;
    memset(out, 0, sizeof *out);
    out->fb_id = fb_id;
    out->width = cmd.width;
    out->height = cmd.height;
    out->pixel_format = cmd.pixel_format;
    out->modifier = (cmd.flags & DRM_MODE_FB_MODIFIERS) ? cmd.modifier[0] : 0x00ffffffffffffffull; // INVALID
    for (int i = 0; i < SWAG_KMS_MAX_PLANES; i++) {
        if (!cmd.pitches[i]) break;
        out->pitches[i] = cmd.pitches[i];
        out->offsets[i] = cmd.offsets[i];
        out->handles[i] = cmd.handles[i];
        out->num_planes = i + 1;
    }
    return 0;
}

int swag_kms_export_fb(int fd, swag_kms_fb_info *info, int fds[SWAG_KMS_MAX_PLANES], int *num_unique,
                       int fd_index[SWAG_KMS_MAX_PLANES]) {
    uint32_t uniq[SWAG_KMS_MAX_PLANES];
    int n = 0, err = 0;
    for (int i = 0; i < SWAG_KMS_MAX_PLANES; i++) {
        fds[i] = -1;
        fd_index[i] = -1;
    }
    for (uint32_t i = 0; i < info->num_planes; i++) {
        uint32_t h = info->handles[i];
        if (!h) {
            err = -EPERM;
            break;
        }
        int k = -1;
        for (int j = 0; j < n; j++)
            if (uniq[j] == h) k = j;
        if (k < 0) {
            struct drm_prime_handle ph;
            memset(&ph, 0, sizeof ph);
            ph.handle = h;
            ph.flags = DRM_CLOEXEC | DRM_RDWR;
            int r = xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph);
            if (r) {
                err = r;
                break;
            }
            k = n;
            uniq[n] = h;
            fds[n] = ph.fd;
            n++;
        }
        fd_index[i] = k;
    }
    // Close every distinct GEM handle exactly once (also on error).
    for (uint32_t i = 0; i < info->num_planes; i++) {
        uint32_t h = info->handles[i];
        if (!h) continue;
        int dup = 0;
        for (uint32_t j = 0; j < i; j++)
            if (info->handles[j] == h) dup = 1;
        if (dup) continue;
        struct drm_gem_close gc = {h, 0};
        xioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
    for (uint32_t i = 0; i < info->num_planes; i++) info->handles[i] = 0;
    if (err) {
        for (int j = 0; j < n; j++) close(fds[j]);
        for (int j = 0; j < SWAG_KMS_MAX_PLANES; j++) fds[j] = -1;
        return err;
    }
    *num_unique = n;
    return n;
}

int swag_kms_can_get_handles(const swag_kms_target *t) {
    int64_t fb = swag_kms_current_fb(t, NULL);
    if (fb <= 0) return -ENODEV;
    swag_kms_fb_info info;
    int r = swag_kms_getfb2(t->fd, (uint32_t)fb, &info);
    if (r) return r;
    int has = info.num_planes && info.handles[0] != 0;
    for (uint32_t i = 0; i < info.num_planes; i++) {
        if (!info.handles[i]) continue;
        int dup = 0;
        for (uint32_t j = 0; j < i; j++)
            if (info.handles[j] == info.handles[i]) dup = 1;
        if (dup) continue;
        struct drm_gem_close gc = {info.handles[i], 0};
        xioctl(t->fd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
    return has;
}

static void parse_edid_hdr(const uint8_t *d, size_t n, swag_kms_hdr_state *out) {
    for (size_t ext = 1; (ext + 1) * 128 <= n; ext++) {
        const uint8_t *b = d + ext * 128;
        if (b[0] != 0x02) continue; // CTA extension
        uint8_t end = b[2];
        for (size_t i = 4; i < end && i < 127;) {
            uint8_t tag = b[i] >> 5, len = b[i] & 31;
            if (i + 1 + len > 127) break;
            if (tag == 7 && len >= 3 && b[i + 1] == 6) { // extended tag 6: HDR static metadata
                // bytes: [eotfs, sm types, max lum cv, max frame-avg cv, min lum cv]
                if (len >= 4 && b[i + 4]) out->edid_max_lum = 50.0f * powf(2.0f, b[i + 4] / 32.0f);
                if (len >= 5 && b[i + 5]) out->edid_max_avg = 50.0f * powf(2.0f, b[i + 5] / 32.0f);
                if (len >= 6 && out->edid_max_lum > 0) {
                    float r = b[i + 6] / 255.0f;
                    out->edid_min_lum = out->edid_max_lum * r * r / 100.0f;
                }
            }
            i += 1 + len;
        }
    }
}

int swag_kms_hdr(const swag_kms_target *t, swag_kms_hdr_state *out) {
    memset(out, 0, sizeof *out);
    struct drm_mode_obj_get_properties gp;
    memset(&gp, 0, sizeof gp);
    gp.obj_id = t->connector_id;
    gp.obj_type = DRM_MODE_OBJECT_CONNECTOR;
    int r = xioctl(t->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp);
    if (r) return r;
    uint32_t n = gp.count_props;
    uint32_t *props = fetch_ids(n);
    uint64_t *vals = n ? (uint64_t *)calloc(n, sizeof(uint64_t)) : NULL;
    gp.props_ptr = (uintptr_t)props;
    gp.prop_values_ptr = (uintptr_t)vals;
    r = xioctl(t->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp);
    for (uint32_t i = 0; !r && i < gp.count_props && i < n; i++) {
        struct drm_mode_get_property p;
        memset(&p, 0, sizeof p);
        p.prop_id = props[i];
        if (xioctl(t->fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) continue;
        if (strcmp(p.name, "EDID") == 0 && vals[i]) {
            uint8_t edid[1024];
            struct drm_mode_get_blob b;
            memset(&b, 0, sizeof b);
            b.blob_id = (uint32_t)vals[i];
            // the kernel copies only when length matches the blob exactly: ask for the size first
            if (xioctl(t->fd, DRM_IOCTL_MODE_GETPROPBLOB, &b) == 0 && b.length <= sizeof edid) {
                b.data = (uintptr_t)edid;
                if (xioctl(t->fd, DRM_IOCTL_MODE_GETPROPBLOB, &b) != 0) b.length = 0;
            } else {
                b.length = 0;
            }
            if (b.length)
                parse_edid_hdr(edid, b.length < sizeof edid ? b.length : sizeof edid, out);
        } else if (strcmp(p.name, "Colorspace") == 0) {
            out->colorspace = (uint32_t)vals[i];
            out->valid = 1;
        } else if (strcmp(p.name, "HDR_OUTPUT_METADATA") == 0 && vals[i]) {
            struct hdr_output_metadata md;
            memset(&md, 0, sizeof md);
            struct drm_mode_get_blob b;
            memset(&b, 0, sizeof b);
            b.blob_id = (uint32_t)vals[i];
            b.length = sizeof md;  // the HDR metadata blob is exactly sizeof(struct hdr_output_metadata)
            b.data = (uintptr_t)&md;
            if (xioctl(t->fd, DRM_IOCTL_MODE_GETPROPBLOB, &b) == 0 && b.length == sizeof md) {
                const struct hdr_metadata_infoframe *f = &md.hdmi_metadata_type1;
                out->has_metadata = 1;
                out->eotf = f->eotf;
                for (int k = 0; k < 3; k++) {
                    out->primaries[k][0] = f->display_primaries[k].x;
                    out->primaries[k][1] = f->display_primaries[k].y;
                }
                out->white[0] = f->white_point.x;
                out->white[1] = f->white_point.y;
                out->max_lum = f->max_display_mastering_luminance;
                out->min_lum = f->min_display_mastering_luminance;
                out->max_cll = f->max_cll;
                out->max_fall = f->max_fall;
            }
        }
    }
    free(props);
    free(vals);
    return r;
}
