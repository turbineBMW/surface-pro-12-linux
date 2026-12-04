// SPDX-License-Identifier: MIT
#include "segmenter.h"
#include <cmath>
#include <openvino/op/constant.hpp>
#include <openvino/op/interpolate.hpp>
#include <openvino/openvino.hpp>
#include "ovutil.h"

namespace sp12 {

// PP-HumanSeg's upsampling (Resize) ops carry fixed output sizes for its
// 192x192 input, so the model cannot be reshaped. Turn each into the same
// scale factor (2x, 4x, 8x): then any input that is a multiple of 32 works,
// such as 448x256 for 16:9 video instead of a squashed square.
static void resize_sizes_to_scales(const std::shared_ptr<ov::Model>& m) {
    using Interp = ov::op::v11::Interpolate;
    using Mode = ov::op::util::InterpolateBase::ShapeCalcMode;
    for (const auto& node : m->get_ordered_ops()) {
        auto ip = std::dynamic_pointer_cast<Interp>(node);
        if (!ip || ip->get_input_size() != 2) continue;
        auto attrs = ip->get_attrs();
        if (attrs.shape_calculation_mode != Mode::SIZES) continue;
        auto sizes = std::dynamic_pointer_cast<ov::op::v0::Constant>(ip->get_input_node_shared_ptr(1));
        const auto& in = ip->get_input_partial_shape(0);
        if (!sizes || in.rank().is_dynamic() || in.rank().get_length() != 4 || in[2].is_dynamic() ||
            in[3].is_dynamic())
            continue;
        const auto sz = sizes->cast_vector<int64_t>();
        if (sz.size() != 4) continue;
        const std::vector<float> scales = {(float)sz[2] / in[2].get_length(), (float)sz[3] / in[3].get_length()};
        attrs.shape_calculation_mode = Mode::SCALES;
        auto n = std::make_shared<Interp>(ip->input_value(0),
                                          ov::op::v0::Constant::create(ov::element::f32, {2}, scales),
                                          ov::op::v0::Constant::create(ov::element::i64, {2}, {2, 3}), attrs);
        n->set_friendly_name(ip->get_friendly_name());
        ov::replace_node(ip, n);
    }
    m->validate_nodes_and_infer_types();
}

struct Segmenter::Impl {
    ov::Core core;
    ov::CompiledModel cm;
    ov::InferRequest req;
};

Segmenter::Segmenter(const std::string& model, const std::string& device, int width, int height,
                     const std::string& cache_dir)
    : impl_(new Impl), w_(width), h_(height) {
    auto m = impl_->core.read_model(model);
    resize_sizes_to_scales(m);
    m->reshape({{m->inputs()[0].get_any_name(), ov::PartialShape{1, 3, height, width}}});
    // PP-HumanSeg: RGB, (x / 255 - 0.5) / 0.5 = (x - 127.5) / 127.5.
    m = u8_bgr_input(m, true, 127.5f, 127.5f);
    impl_->cm = compile_cached(impl_->core, m, device, cache_dir);
    impl_->req = impl_->cm.create_infer_request();
    device_ = device;
}

Segmenter::~Segmenter() = default;

void Segmenter::infer(const cv::Mat& bgr, cv::Mat& prob) {
    CV_Assert(bgr.type() == CV_8UC3 && bgr.cols == w_ && bgr.rows == h_);
    copy_to_tensor(bgr, impl_->req.get_input_tensor());
    impl_->req.infer();
    // [1, 2, h, w] logits: softmax over two classes = sigmoid of the difference.
    const float* l = impl_->req.get_output_tensor(0).data<const float>();
    const int plane = w_ * h_;
    prob.create(h_, w_, CV_32F);
    float* p = prob.ptr<float>();
    for (int i = 0; i < plane; i++) p[i] = 1.f / (1.f + std::exp(l[i] - l[i + plane]));
}

}  // namespace sp12
