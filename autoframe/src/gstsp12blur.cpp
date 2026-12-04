// sp12blur: background blur or replacement for the Surface Pro 12 front
// camera relay, in place on NV12, like Windows Studio Effects' "standard
// blur" (and Teams' background images).
//
// A person segmenter (PP-HumanSeg at 448x256) runs on the NPU every
// `interval` frames and gives a coarse person mask; a colour guided filter
// snaps its edges to the frame's (see GF_RADIUS). The background is the
// frame shrunk 8x, stack-blurred and scaled back up: the same look as a
// full-size blur for a fraction of the work. Each pixel is then mixed
// between the frame and that background by the mask. Measured per 1080p
// frame, single thread: shrink, blur, scale up and blend about 1 ms; every
// second frame the mask, 7 ms (2.3 of them waiting for the NPU, 2.2 the
// guided filter). INTER_AREA and GaussianBlur at quarter size cost 6 ms; the
// heavy blur hides the shrink's aliasing anyway. Disabled, the element is in
// passthrough and costs nothing; the segmenter loads the first time blur is
// switched on.
//
// background=image replaces the background with a picture instead: the mask
// mixes the frame with `image-file`, a raw NV12 frame of exactly the video's
// size in the video's colour (BT.709 matrix, limited range at this point of
// the relay, before sp12bt601). `sp12-autoframe --background-image` makes it
// with ffmpeg, so the relay (root) never decodes an image file itself. No
// shrink or blur is needed then: about 1.5 ms per frame less than blur.
// Without a valid image file the element blurs.
//
// Pipeline: ... ! sp12autoframe ! NV12 1920x1080 ! sp12blur ! sp12bt601 ! ...
// Control: the same file as sp12autoframe, keys background=off|blur|image
// (or the older blur=on|off) and blur-strength=N, re-read about once a
// second; the image file is re-read when its mtime changes.
// SPDX-License-Identifier: MIT
#include <gst/gst.h>
#include <gst/video/gstvideofilter.h>
#include <gst/video/video.h>
#include <opencv2/imgproc.hpp>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>

#include "ovutil.h"
#include "segmenter.h"

GST_DEBUG_CATEGORY_STATIC(gst_sp12_blur_debug);
#define GST_CAT_DEFAULT gst_sp12_blur_debug

#define DEFAULT_MODEL "/usr/share/sp12/human_segmentation_pphumanseg_2023mar.onnx"
#define DEFAULT_DEVICE "NPU"
/* The segmenter's input: 16:9 like the video (the model was trained at
 * 192x192 but takes any multiple of 32; a squashed square lost the ears). */
#define SEG_W 448
#define SEG_H 256
/* PP-HumanSeg's person probability is poorly calibrated: plain background
 * sits around 0.3, clutter near a person up to 0.5, the person above 0.8.
 * smoothstep(LO, HI) maps that to a clean 0..1 mask. */
#define MASK_LO 0.45f
#define MASK_HI 0.75f
/* Edge refinement: a colour guided filter (He et al.) on the segmenter's
 * input snaps the coarse mask to the frame's own edges: ears, the gap
 * between ear and head (wall and skin differ in colour more than in
 * brightness), hands and arms. Radius in pixels of the segmenter input
 * (about 4 px of 1080p each); eps (colour 0..1, squared) is the contrast
 * below which the mask stays smooth. The filter's per-pixel linear model,
 * mask = a . colour + b, is scaled up and applied to the frame at chroma
 * size (960x540), so the edge is within a pixel or two of the frame's. */
#define GF_RADIUS 3
#define GF_EPS 1e-3f
/* Weight of the newest mask against the running one: steadier edges. */
#define MASK_EMA 0.6f
#define DEFAULT_IMAGE_FILE "/run/sp12/background.nv12"

enum { BG_BLUR = 0, BG_IMAGE = 1 };

namespace {
struct BlurState {
    std::unique_ptr<sp12::Segmenter> seg;
    bool load_failed = false;
    bool have_mask = false;
    cv::Mat ys, uvs;               /* frame shrunk 8x (Y, interleaved UV) */
    cv::Mat ybg_s, uvbg_s;         /* the same, blurred */
    cv::Mat ybg, uvbg;             /* blurred background at full size */
    cv::Mat yh, yq, uvq;           /* luma shrunk 2x, frame shrunk 4x */
    cv::Mat seg_nv12, seg_uv, seg_bgr, prob, ema, coarse;
    /* guided filter: guide, products, box means, coefficients */
    cv::Mat g_i, g_ip, g_ii1, g_ii2, m_i, m_p, m_ip, m_ii1, m_ii2, g_a, g_b;
    cv::Mat k4, k4_half;           /* the model for Y, U, V, 1 */
    cv::Mat mask_y, mask_uv;       /* person mask at full Y and UV size, 0..255 */
    cv::Mat img_y, img_uv;         /* replacement background, frame size */
    time_t img_mtime = 0;
    bool img_ok = false, img_check = true, img_warned = false;
    guint64 frame_no = 0;
    time_t ctl_mtime = 0;
    double t_seg = 0, t_blur = 0;
    int n_timed = 0, n_seg = 0;
};
}  // namespace

typedef struct _GstSp12Blur {
    GstVideoFilter parent;
    gboolean enable;
    gchar *device;
    gchar *model;
    gdouble strength;   /* blur radius in pixels of the 8x-shrunk frame */
    gint interval;
    gint background;    /* BG_BLUR or BG_IMAGE */
    gchar *image_file;
    gchar *control_file;
    gchar *cache_dir;
    BlurState *st;
} GstSp12Blur;

typedef struct _GstSp12BlurClass {
    GstVideoFilterClass parent_class;
} GstSp12BlurClass;

enum { PROP_0, PROP_ENABLE, PROP_DEVICE, PROP_MODEL, PROP_STRENGTH, PROP_INTERVAL, PROP_CONTROL_FILE, PROP_CACHE_DIR,
       PROP_BACKGROUND, PROP_IMAGE_FILE };

#define GST_TYPE_SP12_BLUR_BACKGROUND (gst_sp12_blur_background_get_type())
static GType gst_sp12_blur_background_get_type(void) {
    static GType t = 0;
    static const GEnumValue values[] = {
        {BG_BLUR, "Blur the background", "blur"},
        {BG_IMAGE, "Replace the background with image-file (blur without one)", "image"},
        {0, NULL, NULL}};
    if (!t) t = g_enum_register_static("GstSp12BlurBackground", values);
    return t;
}

#define CAPS_STR GST_VIDEO_CAPS_MAKE("NV12")
static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));
static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));

G_DEFINE_TYPE(GstSp12Blur, gst_sp12_blur, GST_TYPE_VIDEO_FILTER);
#define GST_SP12_BLUR(obj) ((GstSp12Blur *)(obj))

static void gst_sp12_blur_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec) {
    GstSp12Blur *self = GST_SP12_BLUR(object);
    GST_OBJECT_LOCK(self);
    switch (prop_id) {
    case PROP_ENABLE: self->enable = g_value_get_boolean(value); break;
    case PROP_DEVICE: g_free(self->device); self->device = g_value_dup_string(value); break;
    case PROP_MODEL: g_free(self->model); self->model = g_value_dup_string(value); break;
    case PROP_STRENGTH: self->strength = g_value_get_double(value); break;
    case PROP_INTERVAL: self->interval = g_value_get_int(value); break;
    case PROP_CONTROL_FILE:
        g_free(self->control_file);
        self->control_file = g_value_dup_string(value);
        self->st->ctl_mtime = 0;
        break;
    case PROP_CACHE_DIR: g_free(self->cache_dir); self->cache_dir = g_value_dup_string(value); break;
    case PROP_BACKGROUND: self->background = g_value_get_enum(value); self->st->img_check = true; break;
    case PROP_IMAGE_FILE:
        g_free(self->image_file);
        self->image_file = g_value_dup_string(value);
        self->st->img_check = true;
        self->st->img_mtime = 0;
        break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec); break;
    }
    GST_OBJECT_UNLOCK(self);
}

static void gst_sp12_blur_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec) {
    GstSp12Blur *self = GST_SP12_BLUR(object);
    GST_OBJECT_LOCK(self);
    switch (prop_id) {
    case PROP_ENABLE: g_value_set_boolean(value, self->enable); break;
    case PROP_DEVICE: g_value_set_string(value, self->device); break;
    case PROP_MODEL: g_value_set_string(value, self->model); break;
    case PROP_STRENGTH: g_value_set_double(value, self->strength); break;
    case PROP_INTERVAL: g_value_set_int(value, self->interval); break;
    case PROP_CONTROL_FILE: g_value_set_string(value, self->control_file); break;
    case PROP_CACHE_DIR: g_value_set_string(value, self->cache_dir); break;
    case PROP_BACKGROUND: g_value_set_enum(value, self->background); break;
    case PROP_IMAGE_FILE: g_value_set_string(value, self->image_file); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec); break;
    }
    GST_OBJECT_UNLOCK(self);
}

static void gst_sp12_blur_finalize(GObject *object) {
    GstSp12Blur *self = GST_SP12_BLUR(object);
    delete self->st;
    g_free(self->device);
    g_free(self->model);
    g_free(self->control_file);
    g_free(self->cache_dir);
    g_free(self->image_file);
    G_OBJECT_CLASS(gst_sp12_blur_parent_class)->finalize(object);
}

/* background=off|blur|image (or the older blur=on|off) and blur-strength=N
 * from the shared control file, when its mtime changes; also re-checks the
 * image file. Other keys belong to sp12autoframe. */
static void poll_control_file(GstSp12Blur *self) {
    GST_OBJECT_LOCK(self);
    gchar *path = g_strdup(self->control_file);
    GST_OBJECT_UNLOCK(self);
    self->st->img_check = true;  /* the image file may have changed too */
    if (!path) return;
    struct stat sb;
    if (stat(path, &sb) != 0 || sb.st_mtime == self->st->ctl_mtime) {
        g_free(path);
        return;
    }
    self->st->ctl_mtime = sb.st_mtime;
    gchar *data = nullptr;
    gboolean on = FALSE;  /* a file without background= or blur= means off */
    gboolean have_bg = FALSE;
    gint bg = BG_BLUR;
    if (g_file_get_contents(path, &data, nullptr, nullptr)) {
        gchar **lines = g_strsplit(data, "\n", -1);
        for (gchar **l = lines; *l; l++) {
            gchar *line = g_strstrip(*l);
            if (g_str_has_prefix(line, "background=")) {
                const char *v = line + 11;
                have_bg = TRUE;
                on = g_strcmp0(v, "blur") == 0 || g_strcmp0(v, "image") == 0;
                bg = g_strcmp0(v, "image") == 0 ? BG_IMAGE : BG_BLUR;
            } else if (g_str_has_prefix(line, "blur=") && !have_bg) {
                on = g_strcmp0(line + 5, "on") == 0 || g_strcmp0(line + 5, "1") == 0;
            } else if (g_str_has_prefix(line, "blur-strength="))
                g_object_set(self, "strength", std::clamp(g_ascii_strtod(line + 14, nullptr), 1.0, 20.0), NULL);
        }
        g_strfreev(lines);
        g_free(data);
    }
    GST_INFO_OBJECT(self, "control file: background=%s", !on ? "off" : bg == BG_IMAGE ? "image" : "blur");
    g_object_set(self, "enable", on, "background", bg, NULL);
    g_free(path);
}

/* Called for every buffer, also in passthrough: polls the control file and
 * switches passthrough to follow `enable`. */
static void gst_sp12_blur_before_transform(GstBaseTransform *trans, GstBuffer *buffer) {
    (void)buffer;
    GstSp12Blur *self = GST_SP12_BLUR(trans);
    BlurState *st = self->st;
    if (st->frame_no++ % 30 == 0) poll_control_file(self);
    GST_OBJECT_LOCK(self);
    const gboolean on = self->enable;
    GST_OBJECT_UNLOCK(self);
    if (gst_base_transform_is_passthrough(trans) == on) {
        gst_base_transform_set_passthrough(trans, !on);
        if (!on) st->have_mask = false;  /* start fresh next time */
        GST_INFO_OBJECT(self, "background effect %s", on ? "on" : "off");
    }
}

static bool ensure_segmenter(GstSp12Blur *self) {
    BlurState *st = self->st;
    if (st->seg) return true;
    if (st->load_failed) return false;
    GST_OBJECT_LOCK(self);
    std::string model = self->model ? self->model : DEFAULT_MODEL;
    std::string want = self->device ? self->device : DEFAULT_DEVICE;
    std::string cache = self->cache_dir ? self->cache_dir : "";
    GST_OBJECT_UNLOCK(self);
    const char *order[] = {want.c_str(), "GPU", "CPU"};
    gint64 t0 = g_get_monotonic_time();
    for (const char *dev : order) {
        try {
            st->seg.reset(new sp12::Segmenter(model, dev, SEG_W, SEG_H, cache));
            break;
        } catch (const std::exception &e) {
            GST_WARNING_OBJECT(self, "segmenter on %s failed: %s", dev, e.what());
        }
    }
    if (!st->seg) {
        /* Keep streaming without blur rather than stopping the camera. */
        GST_ELEMENT_WARNING(self, LIBRARY, INIT, ("Background blur unavailable"), ("%s", model.c_str()));
        st->load_failed = true;
        return false;
    }
    GST_INFO_OBJECT(self, "segmenter %s on %s in %.0f ms, cache %s", model.c_str(), st->seg->device().c_str(),
                    (g_get_monotonic_time() - t0) / 1000.0, cache.empty() ? "off" : cache.c_str());
    return true;
}

/* (Re)loads image-file when asked to and its mtime changed: a raw NV12
 * frame of exactly fw x fh. Returns whether a valid image is loaded. */
static bool update_image(GstSp12Blur *self, int fw, int fh) {
    BlurState *st = self->st;
    if (!st->img_check && (!st->img_ok || (st->img_y.cols == fw && st->img_y.rows == fh))) return st->img_ok;
    st->img_check = false;
    GST_OBJECT_LOCK(self);
    gchar *path = g_strdup(self->image_file);
    GST_OBJECT_UNLOCK(self);
    struct stat sb;
    const size_t want = (size_t)fw * fh * 3 / 2;
    if (!path || stat(path, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        if (!st->img_warned) GST_INFO_OBJECT(self, "no background image (%s): blurring", path ? path : "unset");
        st->img_warned = true;
        st->img_ok = false;
        st->img_mtime = 0;
        g_free(path);
        return false;
    }
    if (st->img_ok && sb.st_mtime == st->img_mtime && st->img_y.cols == fw && st->img_y.rows == fh) {
        g_free(path);
        return true;
    }
    st->img_mtime = sb.st_mtime;
    st->img_ok = false;
    gchar *data = nullptr;
    gsize len = 0;
    if ((size_t)sb.st_size != want) {
        GST_WARNING_OBJECT(self, "%s is %lld bytes, not %zu (NV12 %dx%d): blurring", path, (long long)sb.st_size, want, fw, fh);
    } else if (g_file_get_contents(path, &data, &len, nullptr) && len == want) {
        cv::Mat(fh, fw, CV_8UC1, data).copyTo(st->img_y);
        cv::Mat(fh / 2, fw / 2, CV_8UC2, data + (size_t)fw * fh).copyTo(st->img_uv);
        st->img_ok = true;
        st->img_warned = false;
        GST_INFO_OBJECT(self, "background image %s loaded", path);
    }
    g_free(data);
    g_free(path);
    return st->img_ok;
}

static inline float smoothstep(float x, float lo, float hi) {
    x = std::clamp((x - lo) / (hi - lo), 0.f, 1.f);
    return x * x * (3.f - 2.f * x);
}

static void guided_mask(BlurState *st, const cv::Mat &uv_io, int fw, int fh);

/* New person mask for the frame; updates mask_y and mask_uv. */
static void update_mask(GstSp12Blur *self, const cv::Mat &y_io, const cv::Mat &uv_io, int fw, int fh) {
    BlurState *st = self->st;
    const int qw = std::max(1, fw / 4), qh = std::max(1, fh / 4);
    /* Area shrinks by exact factors: a clean input and guide, no aliasing. */
    cv::resize(y_io, st->yh, cv::Size(fw / 2, fh / 2), 0, 0, cv::INTER_AREA);
    cv::resize(st->yh, st->yq, cv::Size(qw, qh), 0, 0, cv::INTER_AREA);
    cv::resize(uv_io, st->uvq, cv::Size(std::max(1, qw / 2), std::max(1, qh / 2)), 0, 0, cv::INTER_AREA);

    const int sw = SEG_W, sh = SEG_H;
    if (st->seg_nv12.empty()) st->seg_nv12.create(sh * 3 / 2, sw, CV_8UC1);
    cv::Mat ydst = st->seg_nv12(cv::Rect(0, 0, sw, sh));
    cv::resize(st->yq, ydst, ydst.size(), 0, 0, cv::INTER_LINEAR);
    cv::resize(st->uvq, st->seg_uv, cv::Size(sw / 2, sh / 2), 0, 0, cv::INTER_LINEAR);
    st->seg_uv.reshape(1, sh / 2).copyTo(st->seg_nv12(cv::Rect(0, sh, sw, sh / 2)));
    cv::cvtColor(st->seg_nv12, st->seg_bgr, cv::COLOR_YUV2BGR_NV12);
    st->seg->infer(st->seg_bgr, st->prob);

    if (!st->have_mask) st->prob.copyTo(st->ema);
    else cv::addWeighted(st->prob, MASK_EMA, st->ema, 1.f - MASK_EMA, 0, st->ema);
    st->have_mask = true;

    /* Coarse mask p: 0..1 at the segmenter's size. */
    st->coarse.create(sh, sw, CV_32F);
    for (int y = 0; y < sh; y++) {
        const float *e = st->ema.ptr<float>(y);
        float *m = st->coarse.ptr<float>(y);
        for (int x = 0; x < sw; x++) m[x] = smoothstep(e[x], MASK_LO, MASK_HI);
    }
    guided_mask(st, uv_io, fw, fh);
}

/* Colour guided filter, guide = the segmenter's BGR input (0..1), input =
 * the coarse mask. Per window p ~ a . I + b: a = (Sigma + eps)^-1 cov(I, p),
 * b = mean(p) - a . mean(I); a and b are averaged once more. Then, since
 * that BGR came from NV12 by a linear map (OpenCV's BT.601 YUV2BGR), the
 * model is rewritten for Y, U and V, scaled up and applied to the frame's
 * own NV12 at chroma size: mask = kY * Y + kU * U + kV * V + k0, then
 * scaled up for Y. */
static void guided_mask(BlurState *st, const cv::Mat &uv_io, int fw, int fh) {
    const int sw = st->coarse.cols, sh = st->coarse.rows;
    const cv::Size k(2 * GF_RADIUS + 1, 2 * GF_RADIUS + 1);
    auto box = [&](const cv::Mat &src, cv::Mat &dst) {
        cv::boxFilter(src, dst, CV_32F, k, cv::Point(-1, -1), true, cv::BORDER_REFLECT);
    };
    st->seg_bgr.convertTo(st->g_i, CV_32FC3, 1.0 / 255);
    st->g_ip.create(sh, sw, CV_32FC3);
    st->g_ii1.create(sh, sw, CV_32FC3);  /* BB BG BR */
    st->g_ii2.create(sh, sw, CV_32FC3);  /* GG GR RR */
    for (int y = 0; y < sh; y++) {
        const float *I = st->g_i.ptr<float>(y), *p = st->coarse.ptr<float>(y);
        float *ip = st->g_ip.ptr<float>(y), *i1 = st->g_ii1.ptr<float>(y), *i2 = st->g_ii2.ptr<float>(y);
        for (int x = 0; x < sw; x++) {
            const float b = I[3 * x], g = I[3 * x + 1], r = I[3 * x + 2];
            ip[3 * x] = b * p[x], ip[3 * x + 1] = g * p[x], ip[3 * x + 2] = r * p[x];
            i1[3 * x] = b * b, i1[3 * x + 1] = b * g, i1[3 * x + 2] = b * r;
            i2[3 * x] = g * g, i2[3 * x + 1] = g * r, i2[3 * x + 2] = r * r;
        }
    }
    box(st->g_i, st->m_i);
    box(st->coarse, st->m_p);
    box(st->g_ip, st->m_ip);
    box(st->g_ii1, st->m_ii1);
    box(st->g_ii2, st->m_ii2);
    st->g_a.create(sh, sw, CV_32FC3);
    st->g_b.create(sh, sw, CV_32F);
    for (int y = 0; y < sh; y++) {
        const float *mi = st->m_i.ptr<float>(y), *mp = st->m_p.ptr<float>(y), *mip = st->m_ip.ptr<float>(y);
        const float *i1 = st->m_ii1.ptr<float>(y), *i2 = st->m_ii2.ptr<float>(y);
        float *a = st->g_a.ptr<float>(y), *b = st->g_b.ptr<float>(y);
        for (int x = 0; x < sw; x++) {
            const float mb = mi[3 * x], mg = mi[3 * x + 1], mr = mi[3 * x + 2], p = mp[x];
            /* covariance of the guide (symmetric) and of guide and mask */
            const float sbb = i1[3 * x] - mb * mb + GF_EPS, sbg = i1[3 * x + 1] - mb * mg,
                        sbr = i1[3 * x + 2] - mb * mr, sgg = i2[3 * x] - mg * mg + GF_EPS,
                        sgr = i2[3 * x + 1] - mg * mr, srr = i2[3 * x + 2] - mr * mr + GF_EPS;
            const float cb = mip[3 * x] - mb * p, cg = mip[3 * x + 1] - mg * p, cr = mip[3 * x + 2] - mr * p;
            /* 3x3 symmetric inverse by cofactors */
            const float c00 = sgg * srr - sgr * sgr, c01 = sbr * sgr - sbg * srr, c02 = sbg * sgr - sbr * sgg;
            const float c11 = sbb * srr - sbr * sbr, c12 = sbg * sbr - sbb * sgr, c22 = sbb * sgg - sbg * sbg;
            const float inv = 1.f / (sbb * c00 + sbg * c01 + sbr * c02);
            const float ab = (c00 * cb + c01 * cg + c02 * cr) * inv;
            const float ag = (c01 * cb + c11 * cg + c12 * cr) * inv;
            const float ar = (c02 * cb + c12 * cg + c22 * cr) * inv;
            a[3 * x] = ab, a[3 * x + 1] = ag, a[3 * x + 2] = ar;
            b[x] = p - ab * mb - ag * mg - ar * mr;
        }
    }
    box(st->g_a, st->g_a);
    box(st->g_b, st->g_b);

    /* B = 1.164 (Y-16) + 2.018 (U-128), G = 1.164 (Y-16) - 0.391 (U-128)
     * - 0.813 (V-128), R = 1.164 (Y-16) + 1.596 (V-128), all / 255; the
     * mask is wanted in 0..255, which cancels the / 255. */
    st->k4.create(sh, sw, CV_32FC4);
    for (int y = 0; y < sh; y++) {
        const float *a = st->g_a.ptr<float>(y), *b = st->g_b.ptr<float>(y);
        float *k = st->k4.ptr<float>(y);
        for (int x = 0; x < sw; x++) {
            const float ab = a[3 * x], ag = a[3 * x + 1], ar = a[3 * x + 2];
            const float kY = 1.164f * (ab + ag + ar), kU = 2.018f * ab - 0.391f * ag, kV = 1.596f * ar - 0.813f * ag;
            k[4 * x] = kY, k[4 * x + 1] = kU, k[4 * x + 2] = kV;
            k[4 * x + 3] = 255.f * b[x] - 16.f * kY - 128.f * (kU + kV);
        }
    }
    const int cw = fw / 2, ch = fh / 2;
    cv::resize(st->k4, st->k4_half, cv::Size(cw, ch), 0, 0, cv::INTER_LINEAR);
    st->mask_uv.create(ch, cw, CV_8UC1);
    for (int y = 0; y < ch; y++) {
        const uint8_t *l = st->yh.ptr<uint8_t>(y), *uv = uv_io.ptr<uint8_t>(y);
        const float *k = st->k4_half.ptr<float>(y);
        uint8_t *m = st->mask_uv.ptr<uint8_t>(y);
        for (int x = 0; x < cw; x++) {
            float v = k[4 * x] * l[x] + k[4 * x + 1] * uv[2 * x] + k[4 * x + 2] * uv[2 * x + 1] + k[4 * x + 3];
            v = v < 0.f ? 0.f : v > 255.f ? 255.f : v;
            m[x] = (uint8_t)(v + 0.5f);
        }
    }
    cv::resize(st->mask_uv, st->mask_y, cv::Size(fw, fh), 0, 0, cv::INTER_LINEAR);
}

/* out = bg + (fg - bg) * m / 256, m 0..255 mapped to 0..256. */
static void blend_y(uint8_t *fg, int fg_stride, const cv::Mat &bg, const cv::Mat &mask, int w, int h) {
    for (int y = 0; y < h; y++) {
        uint8_t *f = fg + (size_t)y * fg_stride;
        const uint8_t *b = bg.ptr<uint8_t>(y), *m = mask.ptr<uint8_t>(y);
        for (int x = 0; x < w; x++) {
            const int a = m[x] + (m[x] >> 7);
            f[x] = (uint8_t)(b[x] + (((f[x] - b[x]) * a) >> 8));
        }
    }
}

static void blend_uv(uint8_t *fg, int fg_stride, const cv::Mat &bg, const cv::Mat &mask, int w2, int h2) {
    for (int y = 0; y < h2; y++) {
        uint8_t *f = fg + (size_t)y * fg_stride;
        const uint8_t *b = bg.ptr<uint8_t>(y), *m = mask.ptr<uint8_t>(y);
        for (int x = 0; x < w2; x++) {
            const int a = m[x] + (m[x] >> 7);
            f[2 * x] = (uint8_t)(b[2 * x] + (((f[2 * x] - b[2 * x]) * a) >> 8));
            f[2 * x + 1] = (uint8_t)(b[2 * x + 1] + (((f[2 * x + 1] - b[2 * x + 1]) * a) >> 8));
        }
    }
}

static GstFlowReturn gst_sp12_blur_transform_frame_ip(GstVideoFilter *filter, GstVideoFrame *frame) {
    GstSp12Blur *self = GST_SP12_BLUR(filter);
    BlurState *st = self->st;
    /* Passthrough (blur off): never touch the frame, which may be mapped
     * read-only then. transform_ip_on_passthrough is off as well. */
    if (gst_base_transform_is_passthrough(GST_BASE_TRANSFORM(filter))) return GST_FLOW_OK;
    if (!ensure_segmenter(self)) return GST_FLOW_OK;
    GST_OBJECT_LOCK(self);
    const double radius = self->strength;
    const int interval = std::max(1, (int)self->interval);
    const bool want_image = self->background == BG_IMAGE;
    GST_OBJECT_UNLOCK(self);

    const int fw = GST_VIDEO_FRAME_WIDTH(frame), fh = GST_VIDEO_FRAME_HEIGHT(frame);
    uint8_t *yp = (uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(frame, 0);
    uint8_t *uvp = (uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(frame, 1);
    const int ys = GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0), uvs = GST_VIDEO_FRAME_PLANE_STRIDE(frame, 1);
    cv::Mat y_io(fh, fw, CV_8UC1, yp, ys);
    cv::Mat uv_io(fh / 2, fw / 2, CV_8UC2, uvp, uvs);

    gint64 t0 = g_get_monotonic_time();
    const bool image = want_image && update_image(self, fw, fh);
    const bool seg_now = !st->have_mask || st->frame_no % interval == 0;
    /* 8x down, bilinear: 0.07 ms against 1.1 ms for INTER_AREA; only the
     * blur uses it. */
    if (!image) {
        cv::resize(y_io, st->ys, cv::Size(std::max(2, fw / 8), std::max(2, fh / 8)), 0, 0, cv::INTER_LINEAR);
        cv::resize(uv_io, st->uvs, cv::Size(std::max(1, fw / 16), std::max(1, fh / 16)), 0, 0, cv::INTER_LINEAR);
    }

    gint64 t1 = g_get_monotonic_time();
    if (seg_now) {
        update_mask(self, y_io, uv_io, fw, fh);
        st->n_seg++;
    }
    gint64 t2 = g_get_monotonic_time();

    if (image) {
        blend_y(yp, ys, st->img_y, st->mask_y, fw, fh);
        blend_uv(uvp, uvs, st->img_uv, st->mask_uv, fw / 2, fh / 2);
    } else {
        /* stackBlur: a Gaussian look at box-blur cost (0.1 ms against 0.5). */
        const int ky = 2 * (int)std::lround(radius) + 1, kuv = 2 * (int)std::lround(radius / 2) + 1;
        cv::stackBlur(st->ys, st->ybg_s, cv::Size(ky, ky));
        cv::stackBlur(st->uvs, st->uvbg_s, cv::Size(kuv, kuv));
        cv::resize(st->ybg_s, st->ybg, cv::Size(fw, fh), 0, 0, cv::INTER_LINEAR);
        cv::resize(st->uvbg_s, st->uvbg, cv::Size(fw / 2, fh / 2), 0, 0, cv::INTER_LINEAR);
        blend_y(yp, ys, st->ybg, st->mask_y, fw, fh);
        blend_uv(uvp, uvs, st->uvbg, st->mask_uv, fw / 2, fh / 2);
    }
    gint64 t3 = g_get_monotonic_time();

    st->t_seg += (t2 - t1) / 1000.0;
    st->t_blur += ((t1 - t0) + (t3 - t2)) / 1000.0;
    if (++st->n_timed == 300) {
        GST_DEBUG_OBJECT(self, "avg per frame: segment %.2f ms (%.2f ms per run, %d runs), %s+blend %.2f ms",
                         st->t_seg / 300, st->n_seg ? st->t_seg / st->n_seg : 0.0, st->n_seg,
                         image ? "image" : "blur", st->t_blur / 300);
        st->t_seg = st->t_blur = 0;
        st->n_timed = st->n_seg = 0;
    }
    return GST_FLOW_OK;
}

static gboolean gst_sp12_blur_stop(GstBaseTransform *trans) {
    GstSp12Blur *self = GST_SP12_BLUR(trans);
    /* Free the NPU context with the camera; the cache makes the reload cheap. */
    self->st->seg.reset();
    self->st->load_failed = false;
    self->st->have_mask = false;
    self->st->img_check = true;
    return TRUE;
}

static void gst_sp12_blur_class_init(GstSp12BlurClass *klass) {
    GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
    GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *trans_class = GST_BASE_TRANSFORM_CLASS(klass);
    GstVideoFilterClass *filter_class = GST_VIDEO_FILTER_CLASS(klass);

    gobject_class->set_property = gst_sp12_blur_set_property;
    gobject_class->get_property = gst_sp12_blur_get_property;
    gobject_class->finalize = gst_sp12_blur_finalize;

    auto flags = (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    g_object_class_install_property(gobject_class, PROP_ENABLE,
        g_param_spec_boolean("enable", "Enable", "Blur the background (false: passthrough)", FALSE, flags));
    g_object_class_install_property(gobject_class, PROP_DEVICE,
        g_param_spec_string("device", "Device", "OpenVINO device for the segmenter (NPU, GPU, CPU); falls back GPU, CPU", DEFAULT_DEVICE, flags));
    g_object_class_install_property(gobject_class, PROP_MODEL,
        g_param_spec_string("model", "Model", "PP-HumanSeg ONNX model path", DEFAULT_MODEL, flags));
    g_object_class_install_property(gobject_class, PROP_STRENGTH,
        g_param_spec_double("strength", "Strength", "Blur radius, in pixels of the frame shrunk 8x (5: about 40 px at 1080p)", 1.0, 20.0, 5.0, flags));
    g_object_class_install_property(gobject_class, PROP_INTERVAL,
        g_param_spec_int("interval", "Interval", "Run the segmenter every N frames", 1, 30, 2, flags));
    g_object_class_install_property(gobject_class, PROP_CONTROL_FILE,
        g_param_spec_string("control-file", "Control file", "File with background=off|blur|image (or blur=on|off) and blur-strength=N, re-read on change (shared with sp12autoframe)", NULL, flags));
    g_object_class_install_property(gobject_class, PROP_BACKGROUND,
        g_param_spec_enum("background", "Background", "What replaces the background when enabled", GST_TYPE_SP12_BLUR_BACKGROUND, BG_BLUR, flags));
    g_object_class_install_property(gobject_class, PROP_IMAGE_FILE,
        g_param_spec_string("image-file", "Image file", "Replacement background: raw NV12 at the video's size and colour (BT.709, limited range), re-read when it changes", DEFAULT_IMAGE_FILE, flags));
    g_object_class_install_property(gobject_class, PROP_CACHE_DIR,
        g_param_spec_string("cache-dir", "Cache directory", "OpenVINO model cache (default: $CACHE_DIRECTORY; empty for none)", NULL, flags));

    gst_element_class_set_static_metadata(element_class, "Surface Pro 12 background blur", "Filter/Effect/Video",
        "Blurs or replaces the background behind the person in NV12 video (PP-HumanSeg on the NPU through OpenVINO)",
        "surface-pro-12-linux");
    gst_element_class_add_static_pad_template(element_class, &sink_template);
    gst_element_class_add_static_pad_template(element_class, &src_template);

    trans_class->before_transform = GST_DEBUG_FUNCPTR(gst_sp12_blur_before_transform);
    trans_class->stop = GST_DEBUG_FUNCPTR(gst_sp12_blur_stop);
    trans_class->passthrough_on_same_caps = FALSE;
    /* The default (TRUE) calls transform_ip in passthrough too: blur off
     * would still blur, into a read-only mapping. */
    trans_class->transform_ip_on_passthrough = FALSE;
    filter_class->transform_frame_ip = GST_DEBUG_FUNCPTR(gst_sp12_blur_transform_frame_ip);
}

static void gst_sp12_blur_init(GstSp12Blur *self) {
    self->enable = FALSE;
    self->device = g_strdup(DEFAULT_DEVICE);
    self->model = g_strdup(DEFAULT_MODEL);
    self->strength = 5.0;
    self->interval = 2;
    self->background = BG_BLUR;
    self->image_file = g_strdup(DEFAULT_IMAGE_FILE);
    self->control_file = NULL;
    self->cache_dir = sp12_default_cache_dir();
    self->st = new BlurState();
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), TRUE);
    gst_base_transform_set_passthrough(GST_BASE_TRANSFORM(self), TRUE);
}

gboolean gst_sp12_blur_register(GstPlugin *plugin) {
    GST_DEBUG_CATEGORY_INIT(gst_sp12_blur_debug, "sp12blur", 0, "Surface Pro 12 background blur");
    return gst_element_register(plugin, "sp12blur", GST_RANK_NONE, gst_sp12_blur_get_type());
}
