// Small OpenVINO helpers shared by the face detector and the segmenter.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstring>
#include <memory>
#include <string>
#include <opencv2/core.hpp>
#include <openvino/core/preprocess/pre_post_process.hpp>
#include <openvino/openvino.hpp>

namespace sp12 {

// The model's first input takes u8 NHWC BGR; the device converts it to the
// model's float NCHW. rgb: also swap to RGB. mean/scale: (x - mean) / scale
// after the conversion (skipped when scale is 0).
inline std::shared_ptr<ov::Model> u8_bgr_input(std::shared_ptr<ov::Model> m, bool rgb, float mean = 0.f,
                                               float scale = 0.f) {
    ov::preprocess::PrePostProcessor ppp(m);
    auto &in = ppp.input();
    in.tensor().set_element_type(ov::element::u8).set_layout("NHWC").set_color_format(
        ov::preprocess::ColorFormat::BGR);
    in.model().set_layout("NCHW");
    if (rgb) in.preprocess().convert_color(ov::preprocess::ColorFormat::RGB);
    in.preprocess().convert_element_type(ov::element::f32);
    if (scale != 0.f) in.preprocess().mean(mean).scale(scale);
    return ppp.build();
}

// Compiles with a model cache when cache_dir is set: the NPU compile of a
// small model takes about a second, a cached one a few milliseconds.
inline ov::CompiledModel compile_cached(ov::Core &core, const std::shared_ptr<ov::Model> &m,
                                        const std::string &device, const std::string &cache_dir) {
    ov::AnyMap cfg;
    if (!cache_dir.empty()) cfg[ov::cache_dir.name()] = cache_dir;
    return core.compile_model(m, device, cfg);
}

// Copies a CV_8UC3 image into a u8 NHWC tensor of the same size.
inline void copy_to_tensor(const cv::Mat &bgr, ov::Tensor t) {
    uint8_t *dst = t.data<uint8_t>();
    const size_t row = (size_t)bgr.cols * 3;
    if (bgr.isContinuous()) {
        std::memcpy(dst, bgr.data, row * bgr.rows);
        return;
    }
    for (int y = 0; y < bgr.rows; y++) std::memcpy(dst + y * row, bgr.ptr<uint8_t>(y), row);
}

}  // namespace sp12

// systemd's CacheDirectory= exports $CACHE_DIRECTORY to the relay; newly
// allocated (g_free), NULL when unset.
#include <glib.h>
inline gchar *sp12_default_cache_dir() {
    const char *d = g_getenv("CACHE_DIRECTORY");
    if (!d || !*d) return nullptr;
    // A unit may list several directories, colon-separated: take the first.
    const char *colon = std::strchr(d, ':');
    return colon ? g_strndup(d, colon - d) : g_strdup(d);
}
