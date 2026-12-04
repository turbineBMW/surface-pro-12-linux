// sp12blur: background blur for the Surface Pro 12 front camera relay, in
// place on NV12, like Windows Studio Effects' "standard blur".
//
// A person segmenter (PP-HumanSeg, 192x192) runs on the NPU every
// `interval` frames and gives a soft person mask. The background is the frame
// shrunk 8x, stack-blurred and scaled back up: the same look as a full-size
// blur for a fraction of the work. Each pixel is then mixed between the frame
// and that background by the mask. Measured per 1080p frame, single thread,
// power-saver: shrink 0.1 ms, blur 0.15, scale up 1.6, blend 0.8, plus the
// mask (1.6 ms every second frame) and the segmenter (about 2.3 ms with its
// input, every second frame). INTER_AREA and GaussianBlur at quarter size
// cost 6 ms; the heavy blur hides the shrink's aliasing anyway. Disabled,
// the element is in passthrough and costs nothing; the segmenter loads the
// first time blur is switched on.
//
// Pipeline: ... ! sp12autoframe ! NV12 1920x1080 ! sp12blur ! sp12bt601 ! ...
// Control: the same file as sp12autoframe, keys blur=on|off and
// blur-strength=N, re-read about once a second.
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
#define SEG_SIZE 192
/* PP-HumanSeg's person probability is poorly calibrated: plain background
 * sits around 0.3, clutter near a person up to 0.5, the person above 0.8.
 * smoothstep(LO, HI) maps that to a clean 0..1 mask. */
#define MASK_LO 0.45f
#define MASK_HI 0.75f
/* Weight of the newest mask against the running one: steadier edges. */
#define MASK_EMA 0.6f

namespace {
struct BlurState {
    std::unique_ptr<sp12::Segmenter> seg;
    bool load_failed = false;
    bool have_mask = false;
    cv::Mat ys, uvs;               /* frame shrunk 8x (Y, interleaved UV) */
    cv::Mat ybg_s, uvbg_s;         /* the same, blurred */
    cv::Mat ybg, uvbg;             /* blurred background at full size */
    cv::Mat seg_nv12, seg_uv, seg_bgr, prob, ema, mask8;
    cv::Mat mask_y, mask_uv;       /* person mask at full Y and UV size, 0..255 */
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
    gchar *control_file;
    gchar *cache_dir;
    BlurState *st;
} GstSp12Blur;

typedef struct _GstSp12BlurClass {
    GstVideoFilterClass parent_class;
} GstSp12BlurClass;

enum { PROP_0, PROP_ENABLE, PROP_DEVICE, PROP_MODEL, PROP_STRENGTH, PROP_INTERVAL, PROP_CONTROL_FILE, PROP_CACHE_DIR };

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
    G_OBJECT_CLASS(gst_sp12_blur_parent_class)->finalize(object);
}

/* blur=on|off and blur-strength=N from the shared control file, when its
 * mtime changes. Other keys belong to sp12autoframe. */
static void poll_control_file(GstSp12Blur *self) {
    GST_OBJECT_LOCK(self);
    gchar *path = g_strdup(self->control_file);
    GST_OBJECT_UNLOCK(self);
    if (!path) return;
    struct stat sb;
    if (stat(path, &sb) != 0 || sb.st_mtime == self->st->ctl_mtime) {
        g_free(path);
        return;
    }
    self->st->ctl_mtime = sb.st_mtime;
    gchar *data = nullptr;
    gboolean on = FALSE;  /* a file without blur= means off */
    if (g_file_get_contents(path, &data, nullptr, nullptr)) {
        gchar **lines = g_strsplit(data, "\n", -1);
        for (gchar **l = lines; *l; l++) {
            gchar *line = g_strstrip(*l);
            if (g_str_has_prefix(line, "blur="))
                on = g_strcmp0(line + 5, "on") == 0 || g_strcmp0(line + 5, "1") == 0;
            else if (g_str_has_prefix(line, "blur-strength="))
                g_object_set(self, "strength", std::clamp(g_ascii_strtod(line + 14, nullptr), 1.0, 20.0), NULL);
        }
        g_strfreev(lines);
        g_free(data);
    }
    GST_INFO_OBJECT(self, "control file: blur=%s", on ? "on" : "off");
    g_object_set(self, "enable", on, NULL);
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
        GST_INFO_OBJECT(self, "background blur %s", on ? "on" : "off");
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
            st->seg.reset(new sp12::Segmenter(model, dev, SEG_SIZE, SEG_SIZE, cache));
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

static inline float smoothstep(float x) {
    x = std::clamp((x - MASK_LO) / (MASK_HI - MASK_LO), 0.f, 1.f);
    return x * x * (3.f - 2.f * x);
}

/* New person mask from the 8x-shrunk frame; updates mask_y and mask_uv. */
static void update_mask(GstSp12Blur *self, int fw, int fh) {
    BlurState *st = self->st;
    const int n = SEG_SIZE;
    if (st->seg_nv12.empty()) st->seg_nv12.create(n * 3 / 2, n, CV_8UC1);
    cv::Mat ydst = st->seg_nv12(cv::Rect(0, 0, n, n));
    cv::resize(st->ys, ydst, ydst.size(), 0, 0, cv::INTER_LINEAR);
    cv::resize(st->uvs, st->seg_uv, cv::Size(n / 2, n / 2), 0, 0, cv::INTER_LINEAR);
    st->seg_uv.reshape(1, n / 2).copyTo(st->seg_nv12(cv::Rect(0, n, n, n / 2)));
    cv::cvtColor(st->seg_nv12, st->seg_bgr, cv::COLOR_YUV2BGR_NV12);
    st->seg->infer(st->seg_bgr, st->prob);

    if (!st->have_mask) st->prob.copyTo(st->ema);
    else cv::addWeighted(st->prob, MASK_EMA, st->ema, 1.f - MASK_EMA, 0, st->ema);
    st->have_mask = true;

    st->mask8.create(n, n, CV_8UC1);
    for (int y = 0; y < n; y++) {
        const float *p = st->ema.ptr<float>(y);
        uint8_t *m = st->mask8.ptr<uint8_t>(y);
        for (int x = 0; x < n; x++) m[x] = (uint8_t)std::lround(smoothstep(p[x]) * 255.f);
    }
    /* Feather the edge a little: hair and shoulders blend instead of cutting. */
    cv::GaussianBlur(st->mask8, st->mask8, cv::Size(0, 0), 1.2);
    cv::resize(st->mask8, st->mask_y, cv::Size(fw, fh), 0, 0, cv::INTER_LINEAR);
    cv::resize(st->mask8, st->mask_uv, cv::Size(fw / 2, fh / 2), 0, 0, cv::INTER_LINEAR);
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
    GST_OBJECT_UNLOCK(self);

    const int fw = GST_VIDEO_FRAME_WIDTH(frame), fh = GST_VIDEO_FRAME_HEIGHT(frame);
    uint8_t *yp = (uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(frame, 0);
    uint8_t *uvp = (uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(frame, 1);
    const int ys = GST_VIDEO_FRAME_PLANE_STRIDE(frame, 0), uvs = GST_VIDEO_FRAME_PLANE_STRIDE(frame, 1);
    cv::Mat y_io(fh, fw, CV_8UC1, yp, ys);
    cv::Mat uv_io(fh / 2, fw / 2, CV_8UC2, uvp, uvs);

    gint64 t0 = g_get_monotonic_time();
    /* 8x down, bilinear: 0.07 ms against 1.1 ms for INTER_AREA. */
    cv::resize(y_io, st->ys, cv::Size(std::max(2, fw / 8), std::max(2, fh / 8)), 0, 0, cv::INTER_LINEAR);
    cv::resize(uv_io, st->uvs, cv::Size(std::max(1, fw / 16), std::max(1, fh / 16)), 0, 0, cv::INTER_LINEAR);

    gint64 t1 = g_get_monotonic_time();
    bool seg_now = !st->have_mask || st->frame_no % interval == 0;
    if (seg_now) {
        update_mask(self, fw, fh);
        st->n_seg++;
    }
    gint64 t2 = g_get_monotonic_time();

    /* stackBlur: a Gaussian look at box-blur cost (0.1 ms against 0.5). */
    const int ky = 2 * (int)std::lround(radius) + 1, kuv = 2 * (int)std::lround(radius / 2) + 1;
    cv::stackBlur(st->ys, st->ybg_s, cv::Size(ky, ky));
    cv::stackBlur(st->uvs, st->uvbg_s, cv::Size(kuv, kuv));
    cv::resize(st->ybg_s, st->ybg, cv::Size(fw, fh), 0, 0, cv::INTER_LINEAR);
    cv::resize(st->uvbg_s, st->uvbg, cv::Size(fw / 2, fh / 2), 0, 0, cv::INTER_LINEAR);
    blend_y(yp, ys, st->ybg, st->mask_y, fw, fh);
    blend_uv(uvp, uvs, st->uvbg, st->mask_uv, fw / 2, fh / 2);
    gint64 t3 = g_get_monotonic_time();

    st->t_seg += (t2 - t1) / 1000.0;
    st->t_blur += ((t1 - t0) + (t3 - t2)) / 1000.0;
    if (++st->n_timed == 300) {
        GST_DEBUG_OBJECT(self, "avg per frame: segment %.2f ms (%.2f ms per run, %d runs), blur+blend %.2f ms",
                         st->t_seg / 300, st->n_seg ? st->t_seg / st->n_seg : 0.0, st->n_seg, st->t_blur / 300);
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
        g_param_spec_string("control-file", "Control file", "File with blur=on|off and blur-strength=N, re-read on change (shared with sp12autoframe)", NULL, flags));
    g_object_class_install_property(gobject_class, PROP_CACHE_DIR,
        g_param_spec_string("cache-dir", "Cache directory", "OpenVINO model cache (default: $CACHE_DIRECTORY; empty for none)", NULL, flags));

    gst_element_class_set_static_metadata(element_class, "Surface Pro 12 background blur", "Filter/Effect/Video",
        "Blurs the background behind the person in NV12 video (PP-HumanSeg on the NPU through OpenVINO)",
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
