// sp12blur: background blur or replacement for the Surface Pro 12 front
// camera relay, in place on NV12, like Windows Studio Effects' "standard
// blur" (and Teams' background images).
//
// A person segmenter (PP-HumanSeg at 384x224, compact H/4 x W/4 logits) runs
// asynchronously on the NPU while the CPU prepares the colour guided filter
// guide (and, in blur mode, the blurred background) for the same frame. A
// motion-adaptive temporal filter keeps still edges steady while snapping
// immediately on movement, and small disconnected false-positive islands are
// dropped before the guided filter fits a BT.709 linear model at 1/8 size
// (240x135 for 1080p). That model is evaluated and blended in place at full
// 1080p luma resolution with exact tile skipping (pure-foreground blocks stay
// untouched, pure-background blocks copy directly, only edge tiles run the
// linear model). Disabled, the element is in passthrough and costs nothing;
// the segmenter loads the first time a background effect is switched on.
//
// background=image replaces the background with a picture instead: the mask
// mixes the frame with `image-file`, a raw NV12 frame of exactly the video's
// size in the video's colour (BT.709 matrix, limited range at this point of
// the relay, before sp12bt601). `sp12-autoframe --background-image` makes it
// with ffmpeg, so the relay (root) never decodes an image file itself.
// Without a valid image file the element blurs.
//
// Pipeline: ... ! sp12autoframe ! NV12 1920x1080 ! sp12blur ! sp12bt601 ! ...
// Control: the same file as sp12autoframe, keys background=off|blur|image
// (or the older blur=on|off) and blur-strength=N, polled every 5 frames;
// the image file is re-read when its mtime or inode changes.
// SPDX-License-Identifier: MIT
#include <gst/gst.h>
#include <gst/video/gstvideofilter.h>
#include <gst/video/video.h>
#include <opencv2/imgproc.hpp>
#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "ovutil.h"
#include "segmenter.h"

GST_DEBUG_CATEGORY_STATIC(gst_sp12_blur_debug);
#define GST_CAT_DEFAULT gst_sp12_blur_debug

#define DEFAULT_MODEL "/usr/share/sp12/human_segmentation_pphumanseg_2023mar.onnx"
#define DEFAULT_DEVICE "NPU"
/* Segmenter input: 16:9-ish and close to PP-HumanSeg's trained 192-px height
 * so its receptive field keeps arms solid and avoids small background false
 * positives while keeping ears sharp. */
#define SEG_W 384
#define SEG_H 224
/* Fast colour guided filter (He & Sun) at 1/8 frame size (240x135 at 1080p):
 * radius 2 = 5x5 window (~40 px at 1080p). The linear model is then evaluated
 * directly on the full-resolution frame, giving pixel-sharp 1080p edges. */
#define GF_RADIUS 2
#define GF_EPS 5e-4f
/* Post-guided-filter alpha tightening: suppresses residual wall halos and
 * makes person interiors 100% opaque while keeping anti-aliased edges. */
#define POST_LO_IMAGE 0.20f
#define POST_LO_BLUR 0.10f
#define POST_HI 0.85f
/* Motion-adaptive temporal EMA on the compact probability map: steady when
 * still (EMA_MIN), zero-lag snap to 1.0 when pixels move. */
#define EMA_MIN 0.35f
#define EMA_MOTION_LO 0.08f
#define EMA_MOTION_HI 0.25f
#define DEFAULT_IMAGE_FILE "/run/sp12/background.nv12"

enum { BG_BLUR = 0, BG_IMAGE = 1 };

namespace {
struct FileStamp {
    time_t sec = 0;
    long nsec = 0;
    ino_t ino = 0;
    bool valid = false;
    bool matches(const struct stat &sb) const {
        return valid && sec == sb.st_mtim.tv_sec && nsec == sb.st_mtim.tv_nsec && ino == sb.st_ino;
    }
    void set(const struct stat &sb) {
        sec = sb.st_mtim.tv_sec;
        nsec = sb.st_mtim.tv_nsec;
        ino = sb.st_ino;
        valid = true;
    }
    void clear() { valid = false; }
};

struct BlurState {
    std::unique_ptr<sp12::Segmenter> seg;
    bool load_failed = false;
    bool have_mask = false;
    int last_fw = 0, last_fh = 0;
    bool last_image = false;
    /* Downscaled pyramid (exact 2x2 area shrinks, full 4:4:4 chroma) */
    cv::Mat yh, yq, uvq, ygf, uvgf;
    cv::Mat ys_seg, uvs_seg, seg_bgr;
    /* Blur buffers (8x luma = ygf, 16x chroma = uvs) */
    cv::Mat uvs, ybg_s, uvbg_s, ybg, uvbg;
    /* Segmentation & island cleanup at compact output size */
    cv::Mat prob, ema, bin, labels, stats, centroids, kill_mask;
    /* Planar colour guided filter at 1/8 frame size */
    cv::Mat fb, fg, fr;
    cv::Mat bb, bg_c, br, gg, gr, rr;
    cv::Mat mb, mg, mr, mbb, mbg, mbr, mgg, mgr, mrr;
    cv::Mat inv00, inv01, inv02, inv11, inv12, inv22;
    cv::Mat p_gf, bp, gp, rp, mp, mbp, mgp, mrp;
    cv::Mat ab, ag, ar, b_gf;
    cv::Mat kY, kU, kV, k0, cell_cls;
    /* Replacement background image, frame size */
    cv::Mat img_y, img_uv;
    FileStamp img_stamp, ctl_stamp;
    bool img_ok = false, img_check = true, img_warned = false;
    guint64 frame_no = 0;
    double t_seg = 0, t_blend = 0;
    int n_timed = 0, n_seg = 0;
};
}  // namespace

typedef struct _GstSp12Blur {
    GstVideoFilter parent;
    gboolean enable;
    gchar *device;
    gchar *model;
    gdouble strength; /* blur radius in pixels of the 8x-shrunk frame */
    gint interval;
    gint background;  /* BG_BLUR or BG_IMAGE */
    gchar *image_file;
    gchar *control_file;
    gchar *cache_dir;
    BlurState *st;
} GstSp12Blur;

typedef struct _GstSp12BlurClass {
    GstVideoFilterClass parent_class;
} GstSp12BlurClass;

enum {
    PROP_0,
    PROP_ENABLE,
    PROP_DEVICE,
    PROP_MODEL,
    PROP_STRENGTH,
    PROP_INTERVAL,
    PROP_CONTROL_FILE,
    PROP_CACHE_DIR,
    PROP_BACKGROUND,
    PROP_IMAGE_FILE
};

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
        self->st->ctl_stamp.clear();
        break;
    case PROP_CACHE_DIR: g_free(self->cache_dir); self->cache_dir = g_value_dup_string(value); break;
    case PROP_BACKGROUND: self->background = g_value_get_enum(value); self->st->img_check = true; break;
    case PROP_IMAGE_FILE:
        g_free(self->image_file);
        self->image_file = g_value_dup_string(value);
        self->st->img_check = true;
        self->st->img_stamp.clear();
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
 * from the shared control file, when its mtime or inode changes; also
 * re-checks the image file. Other keys belong to sp12autoframe. */
static void poll_control_file(GstSp12Blur *self) {
    GST_OBJECT_LOCK(self);
    gchar *path = g_strdup(self->control_file);
    GST_OBJECT_UNLOCK(self);
    self->st->img_check = true;
    if (!path) return;
    struct stat sb;
    if (stat(path, &sb) != 0 || self->st->ctl_stamp.matches(sb)) {
        g_free(path);
        return;
    }
    self->st->ctl_stamp.set(sb);
    gchar *data = nullptr;
    gboolean on = FALSE; /* a file without background= or blur= means off */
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
    if (st->frame_no++ % 5 == 0) poll_control_file(self);
    GST_OBJECT_LOCK(self);
    const gboolean on = self->enable;
    GST_OBJECT_UNLOCK(self);
    if (gst_base_transform_is_passthrough(trans) == on) {
        gst_base_transform_set_passthrough(trans, !on);
        if (!on) st->have_mask = false; /* start fresh next time */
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
    GST_INFO_OBJECT(self, "segmenter %s (%dx%d -> %dx%d) on %s in %.0f ms, cache %s", model.c_str(),
                    st->seg->width(), st->seg->height(), st->seg->out_width(), st->seg->out_height(),
                    st->seg->device().c_str(), (g_get_monotonic_time() - t0) / 1000.0,
                    cache.empty() ? "off" : cache.c_str());
    return true;
}

/* (Re)loads image-file when asked to and its mtime or inode changed: a raw
 * NV12 frame of exactly fw x fh. Returns whether a valid image is loaded. */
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
        st->img_stamp.clear();
        g_free(path);
        return false;
    }
    if (st->img_ok && st->img_stamp.matches(sb) && st->img_y.cols == fw && st->img_y.rows == fh) {
        g_free(path);
        return true;
    }
    st->img_stamp.set(sb);
    st->img_ok = false;
    gchar *data = nullptr;
    gsize len = 0;
    if ((size_t)sb.st_size != want) {
        GST_WARNING_OBJECT(self, "%s is %lld bytes, not %zu (NV12 %dx%d): blurring", path, (long long)sb.st_size,
                           want, fw, fh);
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

static void shrink2x_u8(const cv::Mat &src, cv::Mat &dst) {
    const int dw = std::max(1, src.cols / 2), dh = std::max(1, src.rows / 2);
    dst.create(dh, dw, CV_8UC1);
    for (int y = 0; y < dh; y++) {
        const uint8_t *__restrict r0 = src.ptr<uint8_t>(2 * y);
        const uint8_t *__restrict r1 = src.ptr<uint8_t>(std::min(2 * y + 1, src.rows - 1));
        uint8_t *__restrict d = dst.ptr<uint8_t>(y);
        for (int x = 0; x < dw; x++) {
            const int x0 = 2 * x, x1 = std::min(x0 + 1, src.cols - 1);
            d[x] = (uint8_t)((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 2) >> 2);
        }
    }
}

static void shrink2x_u8c2(const cv::Mat &src, cv::Mat &dst) {
    const int dw = std::max(1, src.cols / 2), dh = std::max(1, src.rows / 2);
    dst.create(dh, dw, CV_8UC2);
    for (int y = 0; y < dh; y++) {
        const uint8_t *__restrict r0 = src.ptr<uint8_t>(2 * y);
        const uint8_t *__restrict r1 = src.ptr<uint8_t>(std::min(2 * y + 1, src.rows - 1));
        uint8_t *__restrict d = dst.ptr<uint8_t>(y);
        for (int x = 0; x < dw; x++) {
            const int x0 = 2 * x, x1 = std::min(x0 + 1, src.cols - 1);
            d[2 * x + 0] = (uint8_t)((r0[2 * x0 + 0] + r0[2 * x1 + 0] + r1[2 * x0 + 0] + r1[2 * x1 + 0] + 2) >> 2);
            d[2 * x + 1] = (uint8_t)((r0[2 * x0 + 1] + r0[2 * x1 + 1] + r1[2 * x0 + 1] + r1[2 * x1 + 1] + 2) >> 2);
        }
    }
}

/* Limited-range BT.709 4:4:4 Y + interleaved UV -> u8 BGR (segmenter input). */
static void yuv444_to_bgr709_u8(const cv::Mat &ym, const cv::Mat &uvm, cv::Mat &bgr) {
    const int w = ym.cols, h = ym.rows;
    bgr.create(h, w, CV_8UC3);
    for (int y = 0; y < h; y++) {
        const uint8_t *__restrict Y = ym.ptr<uint8_t>(y);
        const uint8_t *__restrict UV = uvm.ptr<uint8_t>(y);
        uint8_t *__restrict out = bgr.ptr<uint8_t>(y);
        for (int x = 0; x < w; x++) {
            const int c = 298 * ((int)Y[x] - 16);
            const int u = (int)UV[2 * x] - 128;
            const int v = (int)UV[2 * x + 1] - 128;
            out[3 * x + 0] = (uint8_t)std::clamp((c + 541 * u + 128) >> 8, 0, 255);
            out[3 * x + 1] = (uint8_t)std::clamp((c - 55 * u - 136 * v + 128) >> 8, 0, 255);
            out[3 * x + 2] = (uint8_t)std::clamp((c + 459 * v + 128) >> 8, 0, 255);
        }
    }
}

/* Limited-range BT.709 4:4:4 Y + UV -> planar float B, G, R in 0..1 (guide). */
static void yuv444_to_bgr709_f32_planar(const cv::Mat &ym, const cv::Mat &uvm, cv::Mat &fb, cv::Mat &fg,
                                        cv::Mat &fr) {
    const int w = ym.cols, h = ym.rows;
    fb.create(h, w, CV_32F);
    fg.create(h, w, CV_32F);
    fr.create(h, w, CV_32F);
    constexpr float s = 1.f / 255.f;
    constexpr float cY = 1.164383f * s, cBU = 2.112402f * s;
    constexpr float cGU = -0.213249f * s, cGV = -0.532909f * s, cRV = 1.792741f * s;
    for (int y = 0; y < h; y++) {
        const uint8_t *__restrict Y = ym.ptr<uint8_t>(y);
        const uint8_t *__restrict UV = uvm.ptr<uint8_t>(y);
        float *__restrict b = fb.ptr<float>(y);
        float *__restrict g = fg.ptr<float>(y);
        float *__restrict r = fr.ptr<float>(y);
        for (int x = 0; x < w; x++) {
            const float yv = cY * ((int)Y[x] - 16);
            const float uv = (float)((int)UV[2 * x] - 128);
            const float vv = (float)((int)UV[2 * x + 1] - 128);
            b[x] = std::clamp(yv + cBU * uv, 0.f, 1.f);
            g[x] = std::clamp(yv + cGU * uv + cGV * vv, 0.f, 1.f);
            r[x] = std::clamp(yv + cRV * vv, 0.f, 1.f);
        }
    }
}

/* Drop tiny disconnected false-positive blobs (chandeliers, ceiling fans) on
 * the compact probability grid, including their soft outer skirt, without
 * touching any kept person region. */
static void remove_small_islands(BlurState *st, cv::Mat &prob) {
    const int h = prob.rows, w = prob.cols, plane = h * w;
    st->bin.create(h, w, CV_8UC1);
    const float *p_in = prob.ptr<float>();
    uint8_t *bin = st->bin.ptr<uint8_t>();
    for (int i = 0; i < plane; i++) bin[i] = p_in[i] >= 0.30f ? 1 : 0;
    const int n = cv::connectedComponentsWithStats(st->bin, st->labels, st->stats, st->centroids, 4, CV_32S);
    if (n <= 2) return;
    const int min_area = std::max(4, (int)(plane * 0.015f));
    int max_area = 0;
    for (int c = 1; c < n; c++) max_area = std::max(max_area, st->stats.at<int>(c, cv::CC_STAT_AREA));
    std::vector<uint8_t> kill(n, 0);
    bool any_kill = false;
    for (int c = 1; c < n; c++) {
        const int area = st->stats.at<int>(c, cv::CC_STAT_AREA);
        if (area < min_area && area < max_area / 4) {
            kill[c] = 1;
            any_kill = true;
        }
    }
    if (!any_kill) return;
    st->kill_mask.create(h, w, CV_8UC1);
    const int *lab = st->labels.ptr<int>();
    uint8_t *km = st->kill_mask.ptr<uint8_t>();
    for (int i = 0; i < plane; i++) km[i] = kill[lab[i]];
    cv::dilate(st->kill_mask, st->kill_mask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
    float *p = prob.ptr<float>();
    for (int i = 0; i < plane; i++) {
        if (km[i] && (lab[i] == 0 || kill[lab[i]])) p[i] = 0.f;
    }
}

static inline void gf_box(const cv::Mat &src, cv::Mat &dst) {
    cv::boxFilter(src, dst, CV_32F, cv::Size(2 * GF_RADIUS + 1, 2 * GF_RADIUS + 1), cv::Point(-1, -1), true,
                  cv::BORDER_REFLECT);
}

/* Guide-only half of the colour guided filter: runs on the CPU while the NPU
 * is evaluating PP-HumanSeg on the same frame. Computes means and the exact
 * 3x3 inverse covariance (Sigma + eps * I)^-1 at 1/8 frame size. */
static void guided_prepare(BlurState *st) {
    yuv444_to_bgr709_f32_planar(st->ygf, st->uvgf, st->fb, st->fg, st->fr);
    const int gw = st->fb.cols, gh = st->fb.rows;
    st->bb.create(gh, gw, CV_32F);
    st->bg_c.create(gh, gw, CV_32F);
    st->br.create(gh, gw, CV_32F);
    st->gg.create(gh, gw, CV_32F);
    st->gr.create(gh, gw, CV_32F);
    st->rr.create(gh, gw, CV_32F);
    for (int y = 0; y < gh; y++) {
        const float *__restrict B = st->fb.ptr<float>(y);
        const float *__restrict G = st->fg.ptr<float>(y);
        const float *__restrict R = st->fr.ptr<float>(y);
        float *__restrict pbb = st->bb.ptr<float>(y), *__restrict pbg = st->bg_c.ptr<float>(y),
                          *__restrict pbr = st->br.ptr<float>(y);
        float *__restrict pgg = st->gg.ptr<float>(y), *__restrict pgr = st->gr.ptr<float>(y),
                          *__restrict prr = st->rr.ptr<float>(y);
        for (int x = 0; x < gw; x++) {
            pbb[x] = B[x] * B[x];
            pbg[x] = B[x] * G[x];
            pbr[x] = B[x] * R[x];
            pgg[x] = G[x] * G[x];
            pgr[x] = G[x] * R[x];
            prr[x] = R[x] * R[x];
        }
    }
    gf_box(st->fb, st->mb);
    gf_box(st->fg, st->mg);
    gf_box(st->fr, st->mr);
    gf_box(st->bb, st->mbb);
    gf_box(st->bg_c, st->mbg);
    gf_box(st->br, st->mbr);
    gf_box(st->gg, st->mgg);
    gf_box(st->gr, st->mgr);
    gf_box(st->rr, st->mrr);

    st->inv00.create(gh, gw, CV_32F);
    st->inv01.create(gh, gw, CV_32F);
    st->inv02.create(gh, gw, CV_32F);
    st->inv11.create(gh, gw, CV_32F);
    st->inv12.create(gh, gw, CV_32F);
    st->inv22.create(gh, gw, CV_32F);
    for (int y = 0; y < gh; y++) {
        const float *__restrict p_mb = st->mb.ptr<float>(y), *__restrict p_mg = st->mg.ptr<float>(y),
                                *__restrict p_mr = st->mr.ptr<float>(y);
        const float *__restrict p_bb = st->mbb.ptr<float>(y), *__restrict p_bg = st->mbg.ptr<float>(y),
                                *__restrict p_br = st->mbr.ptr<float>(y);
        const float *__restrict p_gg = st->mgg.ptr<float>(y), *__restrict p_gr = st->mgr.ptr<float>(y),
                                *__restrict p_rr = st->mrr.ptr<float>(y);
        float *__restrict o00 = st->inv00.ptr<float>(y), *__restrict o01 = st->inv01.ptr<float>(y),
                          *__restrict o02 = st->inv02.ptr<float>(y);
        float *__restrict o11 = st->inv11.ptr<float>(y), *__restrict o12 = st->inv12.ptr<float>(y),
                          *__restrict o22 = st->inv22.ptr<float>(y);
        for (int x = 0; x < gw; x++) {
            const float sbb = p_bb[x] - p_mb[x] * p_mb[x] + GF_EPS;
            const float sbg = p_bg[x] - p_mb[x] * p_mg[x];
            const float sbr = p_br[x] - p_mb[x] * p_mr[x];
            const float sgg = p_gg[x] - p_mg[x] * p_mg[x] + GF_EPS;
            const float sgr = p_gr[x] - p_mg[x] * p_mr[x];
            const float srr = p_rr[x] - p_mr[x] * p_mr[x] + GF_EPS;
            const float c00 = sgg * srr - sgr * sgr;
            const float c01 = sbr * sgr - sbg * srr;
            const float c02 = sbg * sgr - sbr * sgg;
            const float c11 = sbb * srr - sbr * sbr;
            const float c12 = sbg * sbr - sbb * sgr;
            const float c22 = sbb * sgg - sbg * sbg;
            const float inv = 1.f / (sbb * c00 + sbg * c01 + sbr * c02);
            o00[x] = c00 * inv;
            o01[x] = c01 * inv;
            o02[x] = c02 * inv;
            o11[x] = c11 * inv;
            o12[x] = c12 * inv;
            o22[x] = c22 * inv;
        }
    }
}

/* Finishes the guided filter once the NPU returns st->ema: solves a, b,
 * rewrites the linear model directly into limited-range BT.709 NV12
 * coefficients (with post-filter contrast tightening baked in), and classifies
 * each cell as guaranteed background (0), edge (1) or guaranteed person (2). */
static void guided_finish(BlurState *st, bool image_mode) {
    const int gw = st->fb.cols, gh = st->fb.rows;
    cv::resize(st->ema, st->p_gf, cv::Size(gw, gh), 0, 0, cv::INTER_LINEAR);
    st->bp.create(gh, gw, CV_32F);
    st->gp.create(gh, gw, CV_32F);
    st->rp.create(gh, gw, CV_32F);
    for (int y = 0; y < gh; y++) {
        const float *__restrict B = st->fb.ptr<float>(y), *__restrict G = st->fg.ptr<float>(y),
                                *__restrict R = st->fr.ptr<float>(y), *__restrict P = st->p_gf.ptr<float>(y);
        float *__restrict pbp = st->bp.ptr<float>(y), *__restrict pgp = st->gp.ptr<float>(y),
                          *__restrict prp = st->rp.ptr<float>(y);
        for (int x = 0; x < gw; x++) {
            pbp[x] = B[x] * P[x];
            pgp[x] = G[x] * P[x];
            prp[x] = R[x] * P[x];
        }
    }
    gf_box(st->p_gf, st->mp);
    gf_box(st->bp, st->mbp);
    gf_box(st->gp, st->mgp);
    gf_box(st->rp, st->mrp);

    st->ab.create(gh, gw, CV_32F);
    st->ag.create(gh, gw, CV_32F);
    st->ar.create(gh, gw, CV_32F);
    st->b_gf.create(gh, gw, CV_32F);
    for (int y = 0; y < gh; y++) {
        const float *__restrict p_mb = st->mb.ptr<float>(y), *__restrict p_mg = st->mg.ptr<float>(y),
                                *__restrict p_mr = st->mr.ptr<float>(y);
        const float *__restrict p_mp = st->mp.ptr<float>(y), *__restrict p_mbp = st->mbp.ptr<float>(y),
                                *__restrict p_mgp = st->mgp.ptr<float>(y), *__restrict p_mrp = st->mrp.ptr<float>(y);
        const float *__restrict o00 = st->inv00.ptr<float>(y), *__restrict o01 = st->inv01.ptr<float>(y),
                                *__restrict o02 = st->inv02.ptr<float>(y);
        const float *__restrict o11 = st->inv11.ptr<float>(y), *__restrict o12 = st->inv12.ptr<float>(y),
                                *__restrict o22 = st->inv22.ptr<float>(y);
        float *__restrict pab = st->ab.ptr<float>(y), *__restrict pag = st->ag.ptr<float>(y),
                          *__restrict par = st->ar.ptr<float>(y), *__restrict pb = st->b_gf.ptr<float>(y);
        for (int x = 0; x < gw; x++) {
            const float cb = p_mbp[x] - p_mb[x] * p_mp[x];
            const float cg = p_mgp[x] - p_mg[x] * p_mp[x];
            const float cr = p_mrp[x] - p_mr[x] * p_mp[x];
            const float vab = o00[x] * cb + o01[x] * cg + o02[x] * cr;
            const float vag = o01[x] * cb + o11[x] * cg + o12[x] * cr;
            const float var = o02[x] * cb + o12[x] * cg + o22[x] * cr;
            pab[x] = vab;
            pag[x] = vag;
            par[x] = var;
            pb[x] = p_mp[x] - vab * p_mb[x] - vag * p_mg[x] - var * p_mr[x];
        }
    }
    gf_box(st->ab, st->ab);
    gf_box(st->ag, st->ag);
    gf_box(st->ar, st->ar);
    gf_box(st->b_gf, st->b_gf);

    const float post_lo = image_mode ? POST_LO_IMAGE : POST_LO_BLUR;
    const float gain = 256.f / (POST_HI - post_lo);
    const float shift = -post_lo * gain;
    const float kscale = (1.f / 255.f) * gain;
    st->kY.create(gh, gw, CV_32F);
    st->kU.create(gh, gw, CV_32F);
    st->kV.create(gh, gw, CV_32F);
    st->k0.create(gh, gw, CV_32F);
    st->cell_cls.create(gh, gw, CV_8UC1);
    for (int y = 0; y < gh; y++) {
        const float *__restrict pab = st->ab.ptr<float>(y), *__restrict pag = st->ag.ptr<float>(y),
                                *__restrict par = st->ar.ptr<float>(y), *__restrict pb = st->b_gf.ptr<float>(y);
        float *__restrict oy = st->kY.ptr<float>(y), *__restrict ou = st->kU.ptr<float>(y),
                          *__restrict ov = st->kV.ptr<float>(y), *__restrict o0 = st->k0.ptr<float>(y);
        uint8_t *__restrict cls = st->cell_cls.ptr<uint8_t>(y);
        for (int x = 0; x < gw; x++) {
            const float ky = 1.164383f * kscale * (pab[x] + pag[x] + par[x]);
            const float ku = (2.112402f * pab[x] - 0.213249f * pag[x]) * kscale;
            const float kv = (1.792741f * par[x] - 0.532909f * pag[x]) * kscale;
            const float kb = gain * pb[x] + shift - 16.f * ky - 128.f * (ku + kv);
            oy[x] = ky;
            ou[x] = ku;
            ov[x] = kv;
            o0[x] = kb;
            /* Conservative bounds over all valid Y, U, V in [0, 255]. */
            const float lo =
                kb + (ky < 0.f ? 255.f * ky : 0.f) + (ku < 0.f ? 255.f * ku : 0.f) + (kv < 0.f ? 255.f * kv : 0.f);
            const float hi =
                kb + (ky > 0.f ? 255.f * ky : 0.f) + (ku > 0.f ? 255.f * ku : 0.f) + (kv > 0.f ? 255.f * kv : 0.f);
            cls[x] = hi <= 0.f ? 0 : (lo >= 256.f ? 2 : 1);
        }
    }
}

/* Fused full-resolution guided-filter evaluation + in-place NV12 blend.
 * Uses conservative per-cell classification so pure-foreground runs do zero
 * memory traffic, pure-background runs memcpy from bg, and only boundary tiles
 * evaluate the 1080p linear model. Bit-exact with evaluating every pixel. */
static void apply_and_blend(const BlurState *st, uint8_t *yp, int y_stride, uint8_t *uvp, int uv_stride,
                            const cv::Mat &bg_y, const cv::Mat &bg_uv, int fw, int fh) {
    const int gw = st->kY.cols, gh = st->kY.rows;
    const int cw = fw / 2, ch = fh / 2;
    const bool exact4 = (cw == gw * 4 && ch == gh * 4 && gw >= 2);
    const float yscale = (float)gh / ch;

    for (int cy = 0; cy < ch; cy++) {
        const float sy = (cy + 0.5f) * yscale - 0.5f;
        const int iy = (int)std::floor(sy);
        const float fy = sy - iy;
        const int y0 = std::clamp(iy, 0, gh - 1);
        const int y1 = std::clamp(iy + 1, 0, gh - 1);
        const float wy0 = 1.f - fy, wy1 = fy;

        const float *rY0 = st->kY.ptr<float>(y0), *rY1 = st->kY.ptr<float>(y1);
        const float *rU0 = st->kU.ptr<float>(y0), *rU1 = st->kU.ptr<float>(y1);
        const float *rV0 = st->kV.ptr<float>(y0), *rV1 = st->kV.ptr<float>(y1);
        const float *r00 = st->k0.ptr<float>(y0), *r01 = st->k0.ptr<float>(y1);
        const uint8_t *c0 = st->cell_cls.ptr<uint8_t>(y0), *c1 = st->cell_cls.ptr<uint8_t>(y1);

        uint8_t *__restrict fy0 = yp + (size_t)(2 * cy) * y_stride;
        uint8_t *__restrict fy1 = yp + (size_t)(2 * cy + 1) * y_stride;
        const uint8_t *__restrict by0 = bg_y.ptr<uint8_t>(2 * cy);
        const uint8_t *__restrict by1 = bg_y.ptr<uint8_t>(2 * cy + 1);
        uint8_t *__restrict fuv = uvp + (size_t)cy * uv_stride;
        const uint8_t *__restrict buv = bg_uv.ptr<uint8_t>(cy);

        auto blend_edge_px = [&](int cx, float ky, float ku, float kv, float kb) {
            const int u = fuv[2 * cx], v = fuv[2 * cx + 1];
            const float cuv = ku * u + kv * v + kb;
            const int p00 = fy0[2 * cx], p01 = fy0[2 * cx + 1];
            const int p10 = fy1[2 * cx], p11 = fy1[2 * cx + 1];
            const int a00 = (int)(std::clamp(ky * p00 + cuv, 0.f, 256.f) + 0.5f);
            const int a01 = (int)(std::clamp(ky * p01 + cuv, 0.f, 256.f) + 0.5f);
            const int a10 = (int)(std::clamp(ky * p10 + cuv, 0.f, 256.f) + 0.5f);
            const int a11 = (int)(std::clamp(ky * p11 + cuv, 0.f, 256.f) + 0.5f);
            fy0[2 * cx] = (uint8_t)(by0[2 * cx] + (((p00 - by0[2 * cx]) * a00) >> 8));
            fy0[2 * cx + 1] = (uint8_t)(by0[2 * cx + 1] + (((p01 - by0[2 * cx + 1]) * a01) >> 8));
            fy1[2 * cx] = (uint8_t)(by1[2 * cx] + (((p10 - by1[2 * cx]) * a10) >> 8));
            fy1[2 * cx + 1] = (uint8_t)(by1[2 * cx + 1] + (((p11 - by1[2 * cx + 1]) * a11) >> 8));
            const int auv = (a00 + a01 + a10 + a11 + 2) >> 2;
            fuv[2 * cx] = (uint8_t)(buv[2 * cx] + (((u - buv[2 * cx]) * auv) >> 8));
            fuv[2 * cx + 1] = (uint8_t)(buv[2 * cx + 1] + (((v - buv[2 * cx + 1]) * auv) >> 8));
        };

        if (exact4) {
            const uint8_t cl0 = (c0[0] == c1[0]) ? c0[0] : 1;
            if (cl0 == 0) {
                std::memcpy(fy0, by0, 4);
                std::memcpy(fy1, by1, 4);
                std::memcpy(fuv, buv, 4);
            } else if (cl0 == 1) {
                const float ky = wy0 * rY0[0] + wy1 * rY1[0], ku = wy0 * rU0[0] + wy1 * rU1[0];
                const float kv = wy0 * rV0[0] + wy1 * rV1[0], kb = wy0 * r00[0] + wy1 * r01[0];
                blend_edge_px(0, ky, ku, kv, kb);
                blend_edge_px(1, ky, ku, kv, kb);
            }
            int i = 0;
            while (i < gw - 1) {
                const uint8_t a = c0[i], b = c0[i + 1], d = c1[i], e = c1[i + 1];
                if ((a | b | d | e) == 0) {
                    int j = i + 1;
                    while (j < gw - 1 && (c0[j + 1] | c1[j + 1]) == 0) j++;
                    const int cx0 = 4 * i + 2, nbytes = 8 * (j - i);
                    std::memcpy(fy0 + 2 * cx0, by0 + 2 * cx0, (size_t)nbytes);
                    std::memcpy(fy1 + 2 * cx0, by1 + 2 * cx0, (size_t)nbytes);
                    std::memcpy(fuv + 2 * cx0, buv + 2 * cx0, (size_t)nbytes);
                    i = j;
                } else if ((a & b & d & e) == 2) {
                    int j = i + 1;
                    while (j < gw - 1 && (c0[j + 1] & c1[j + 1]) == 2) j++;
                    i = j;
                } else {
                    const float ky0 = wy0 * rY0[i] + wy1 * rY1[i], dky = (wy0 * rY0[i + 1] + wy1 * rY1[i + 1]) - ky0;
                    const float ku0 = wy0 * rU0[i] + wy1 * rU1[i], dku = (wy0 * rU0[i + 1] + wy1 * rU1[i + 1]) - ku0;
                    const float kv0 = wy0 * rV0[i] + wy1 * rV1[i], dkv = (wy0 * rV0[i + 1] + wy1 * rV1[i + 1]) - kv0;
                    const float kb0 = wy0 * r00[i] + wy1 * r01[i], dkb = (wy0 * r00[i + 1] + wy1 * r01[i + 1]) - kb0;
                    constexpr float w[4] = {0.125f, 0.375f, 0.625f, 0.875f};
                    for (int t = 0; t < 4; t++) {
                        blend_edge_px(4 * i + 2 + t, ky0 + w[t] * dky, ku0 + w[t] * dku, kv0 + w[t] * dkv,
                                      kb0 + w[t] * dkb);
                    }
                    i++;
                }
            }
            const uint8_t clr = (c0[gw - 1] == c1[gw - 1]) ? c0[gw - 1] : 1;
            const int cxr = cw - 2;
            if (clr == 0) {
                std::memcpy(fy0 + 2 * cxr, by0 + 2 * cxr, 4);
                std::memcpy(fy1 + 2 * cxr, by1 + 2 * cxr, 4);
                std::memcpy(fuv + 2 * cxr, buv + 2 * cxr, 4);
            } else if (clr == 1) {
                const float ky = wy0 * rY0[gw - 1] + wy1 * rY1[gw - 1], ku = wy0 * rU0[gw - 1] + wy1 * rU1[gw - 1];
                const float kv = wy0 * rV0[gw - 1] + wy1 * rV1[gw - 1], kb = wy0 * r00[gw - 1] + wy1 * r01[gw - 1];
                blend_edge_px(cxr, ky, ku, kv, kb);
                blend_edge_px(cxr + 1, ky, ku, kv, kb);
            }
        } else {
            const float xscale = (float)gw / cw;
            for (int cx = 0; cx < cw; cx++) {
                const float sx = (cx + 0.5f) * xscale - 0.5f;
                const int ix = (int)std::floor(sx);
                const float fx = sx - ix;
                const int x0 = std::clamp(ix, 0, gw - 1), x1 = std::clamp(ix + 1, 0, gw - 1);
                const uint8_t a = c0[x0], b = c0[x1], d = c1[x0], e = c1[x1];
                if ((a | b | d | e) == 0) {
                    fy0[2 * cx] = by0[2 * cx];
                    fy0[2 * cx + 1] = by0[2 * cx + 1];
                    fy1[2 * cx] = by1[2 * cx];
                    fy1[2 * cx + 1] = by1[2 * cx + 1];
                    fuv[2 * cx] = buv[2 * cx];
                    fuv[2 * cx + 1] = buv[2 * cx + 1];
                } else if ((a & b & d & e) != 2) {
                    const float ky = (wy0 * rY0[x0] + wy1 * rY1[x0]) * (1.f - fx) + (wy0 * rY0[x1] + wy1 * rY1[x1]) * fx;
                    const float ku = (wy0 * rU0[x0] + wy1 * rU1[x0]) * (1.f - fx) + (wy0 * rU0[x1] + wy1 * rU1[x1]) * fx;
                    const float kv = (wy0 * rV0[x0] + wy1 * rV1[x0]) * (1.f - fx) + (wy0 * rV0[x1] + wy1 * rV1[x1]) * fx;
                    const float kb = (wy0 * r00[x0] + wy1 * r01[x0]) * (1.f - fx) + (wy0 * r00[x1] + wy1 * r01[x1]) * fx;
                    blend_edge_px(cx, ky, ku, kv, kb);
                }
            }
        }
    }
}

static void build_blur_bg(BlurState *st, double radius, int fw, int fh) {
    /* ygf is already an exact 8x area-averaged luma (no shimmer/aliasing). */
    shrink2x_u8c2(st->uvgf, st->uvs);
    const int ky = 2 * (int)std::lround(radius) + 1;
    const int kuv = 2 * (int)std::lround(radius / 2) + 1;
    cv::stackBlur(st->ygf, st->ybg_s, cv::Size(ky, ky));
    cv::stackBlur(st->uvs, st->uvbg_s, cv::Size(kuv, kuv));
    cv::resize(st->ybg_s, st->ybg, cv::Size(fw, fh), 0, 0, cv::INTER_LINEAR);
    cv::resize(st->uvbg_s, st->uvbg, cv::Size(fw / 2, fh / 2), 0, 0, cv::INTER_LINEAR);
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
    if (fw != st->last_fw || fh != st->last_fh) {
        st->have_mask = false;
        st->last_fw = fw;
        st->last_fh = fh;
    }
    const bool seg_now = !st->have_mask || image != st->last_image || st->frame_no % interval == 0;
    st->last_image = image;

    if (seg_now) {
        /* 1. Build 4:4:4 BT.709 segmenter input and launch NPU asynchronously. */
        shrink2x_u8(y_io, st->yh);
        shrink2x_u8(st->yh, st->yq);
        shrink2x_u8c2(uv_io, st->uvq);
        cv::resize(st->yq, st->ys_seg, cv::Size(SEG_W, SEG_H), 0, 0, cv::INTER_LINEAR);
        cv::resize(st->uvq, st->uvs_seg, cv::Size(SEG_W, SEG_H), 0, 0, cv::INTER_LINEAR);
        yuv444_to_bgr709_u8(st->ys_seg, st->uvs_seg, st->seg_bgr);
        st->seg->start(st->seg_bgr);

        /* 2. Overlap CPU work (1/8 shrink, blur bg if needed, guided-filter guide
         *    and inverse covariance) with NPU execution for the same frame. */
        shrink2x_u8(st->yq, st->ygf);
        shrink2x_u8c2(st->uvq, st->uvgf);
        if (!image) build_blur_bg(st, radius, fw, fh);
        guided_prepare(st);

        /* 3. Wait for NPU, drop small background islands, apply motion-adaptive
         *    temporal smoothing, and finish the guided filter linear model. */
        st->seg->wait(st->prob);
        remove_small_islands(st, st->prob);
        if (!st->have_mask) {
            st->prob.copyTo(st->ema);
            st->have_mask = true;
        } else {
            const int plane = st->prob.rows * st->prob.cols;
            const float *p = st->prob.ptr<float>();
            float *e = st->ema.ptr<float>();
            for (int i = 0; i < plane; i++) {
                const float dp = std::fabs(p[i] - e[i]);
                const float a = EMA_MIN + (1.f - EMA_MIN) * smoothstep(dp, EMA_MOTION_LO, EMA_MOTION_HI);
                e[i] = e[i] + a * (p[i] - e[i]);
            }
        }
        guided_finish(st, image);
        st->n_seg++;
    } else if (!image) {
        /* interval > 1 non-seg frame in blur mode: refresh the blurred bg. */
        cv::resize(y_io, st->ygf, cv::Size(std::max(2, fw / 8), std::max(2, fh / 8)), 0, 0, cv::INTER_LINEAR);
        cv::resize(uv_io, st->uvgf, cv::Size(std::max(2, fw / 8), std::max(2, fh / 8)), 0, 0, cv::INTER_LINEAR);
        build_blur_bg(st, radius, fw, fh);
    }
    gint64 t1 = g_get_monotonic_time();

    apply_and_blend(st, yp, ys, uvp, uvs, image ? st->img_y : st->ybg, image ? st->img_uv : st->uvbg, fw, fh);
    gint64 t2 = g_get_monotonic_time();

    st->t_seg += (t1 - t0) / 1000.0;
    st->t_blend += (t2 - t1) / 1000.0;
    if (++st->n_timed == 300) {
        GST_DEBUG_OBJECT(self, "avg per frame: seg+gf%s %.2f ms (%d runs), apply+blend %.2f ms (total %.2f ms)",
                         image ? "" : "+blur", st->t_seg / 300, st->n_seg, st->t_blend / 300,
                         (st->t_seg + st->t_blend) / 300);
        st->t_seg = st->t_blend = 0;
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
    g_object_class_install_property(
        gobject_class, PROP_ENABLE,
        g_param_spec_boolean("enable", "Enable", "Blur the background (false: passthrough)", FALSE, flags));
    g_object_class_install_property(
        gobject_class, PROP_DEVICE,
        g_param_spec_string("device", "Device", "OpenVINO device for the segmenter (NPU, GPU, CPU); falls back GPU, CPU",
                            DEFAULT_DEVICE, flags));
    g_object_class_install_property(gobject_class, PROP_MODEL,
                                    g_param_spec_string("model", "Model", "PP-HumanSeg ONNX model path", DEFAULT_MODEL,
                                                        flags));
    g_object_class_install_property(
        gobject_class, PROP_STRENGTH,
        g_param_spec_double("strength", "Strength", "Blur radius, in pixels of the frame shrunk 8x (5: about 40 px at 1080p)",
                            1.0, 20.0, 5.0, flags));
    g_object_class_install_property(gobject_class, PROP_INTERVAL,
                                    g_param_spec_int("interval", "Interval", "Run the segmenter every N frames", 1, 30,
                                                     1, flags));
    g_object_class_install_property(
        gobject_class, PROP_CONTROL_FILE,
        g_param_spec_string("control-file", "Control file",
                            "File with background=off|blur|image (or blur=on|off) and blur-strength=N, re-read on change (shared with sp12autoframe)",
                            NULL, flags));
    g_object_class_install_property(gobject_class, PROP_BACKGROUND,
                                    g_param_spec_enum("background", "Background",
                                                      "What replaces the background when enabled",
                                                      GST_TYPE_SP12_BLUR_BACKGROUND, BG_BLUR, flags));
    g_object_class_install_property(
        gobject_class, PROP_IMAGE_FILE,
        g_param_spec_string("image-file", "Image file",
                            "Replacement background: raw NV12 at the video's size and colour (BT.709, limited range), re-read when it changes",
                            DEFAULT_IMAGE_FILE, flags));
    g_object_class_install_property(
        gobject_class, PROP_CACHE_DIR,
        g_param_spec_string("cache-dir", "Cache directory",
                            "OpenVINO model cache (default: $CACHE_DIRECTORY; empty for none)", NULL, flags));

    gst_element_class_set_static_metadata(
        element_class, "Surface Pro 12 background blur", "Filter/Effect/Video",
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
    self->interval = 1;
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
