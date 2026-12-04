// SPDX-License-Identifier: MIT
#include "segmenter.h"
#include <cmath>
#include <cstring>
#include <openvino/op/constant.hpp>
#include <openvino/op/interpolate.hpp>
#include <openvino/op/softmax.hpp>
#include <openvino/op/transpose.hpp>
#include <openvino/openvino.hpp>
#include "ovutil.h"

namespace sp12 {

// PP-HumanSeg's upsampling (Resize) ops carry fixed output sizes for its
// 192x192 input, so the model cannot be reshaped. Turn each into the same
// scale factor (2x, 4x, 8x): then any input that is a multiple of 32 works,
// such as 384x224 for 16:9 video instead of a squashed square.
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

// PP-HumanSeg ends with Interpolate(4x) -> Transpose -> Softmax -> Transpose,
// returning already-softmaxed probabilities at full input resolution. Cutting
// right before that final 4x Interpolate drops the four full-res tail ops from
// the NPU, shrinks the output tensor 16x (raw logits at H/4 x W/4), and avoids
// applying softmax twice. Returns true when output is already probabilities.
static bool strip_softmax_tail(std::shared_ptr<ov::Model>& m) {
    if (m->get_results().size() != 1) return false;
    auto node = m->get_results()[0]->get_input_node_shared_ptr(0);
    auto unwrap_transpose = [](std::shared_ptr<ov::Node> n) {
        if (std::dynamic_pointer_cast<ov::op::v1::Transpose>(n)) return n->get_input_node_shared_ptr(0);
        return n;
    };
    auto sm = unwrap_transpose(node);
    const bool is_softmax = std::dynamic_pointer_cast<ov::op::v8::Softmax>(sm) != nullptr ||
                            std::dynamic_pointer_cast<ov::op::v1::Softmax>(sm) != nullptr;
    if (!is_softmax) return false;
    auto pre_sm = unwrap_transpose(sm->get_input_node_shared_ptr(0));
    if (auto ip = std::dynamic_pointer_cast<ov::op::v11::Interpolate>(pre_sm)) {
        const auto& in = ip->get_input_partial_shape(0);
        if (in.rank().is_static() && in.rank().get_length() == 4 && in[1].is_static() && in[1].get_length() == 2) {
            m = std::make_shared<ov::Model>(ov::OutputVector{ip->input_value(0)}, m->get_parameters(),
                                            m->get_friendly_name() + "_logits");
            return false;  // now outputs raw 2-class logits at H/4 x W/4
        }
    }
    return true;  // model already outputs [1, 2, H, W] probabilities
}

struct Segmenter::Impl {
    ov::Core core;
    ov::CompiledModel cm;
    ov::InferRequest req;
    bool output_is_prob = false;
    bool in_flight = false;
};

Segmenter::Segmenter(const std::string& model, const std::string& device, int width, int height,
                     const std::string& cache_dir)
    : impl_(new Impl), w_(width), h_(height), out_w_(width), out_h_(height) {
    auto m = impl_->core.read_model(model);
    impl_->output_is_prob = strip_softmax_tail(m);
    resize_sizes_to_scales(m);
    m->reshape({{m->inputs()[0].get_any_name(), ov::PartialShape{1, 3, height, width}}});
    // PP-HumanSeg: RGB, (x / 255 - 0.5) / 0.5 = (x - 127.5) / 127.5.
    m = u8_bgr_input(m, true, 127.5f, 127.5f);
    impl_->cm = compile_cached(impl_->core, m, device, cache_dir);
    impl_->req = impl_->cm.create_infer_request();
    const auto out_shape = impl_->req.get_output_tensor(0).get_shape();
    if (out_shape.size() == 4) {
        out_h_ = (int)out_shape[2];
        out_w_ = (int)out_shape[3];
    }
    device_ = device;
}

Segmenter::~Segmenter() {
    if (impl_ && impl_->in_flight) {
        try { impl_->req.wait(); } catch (...) {}
    }
}

void Segmenter::start(const cv::Mat& bgr) {
    CV_Assert(bgr.type() == CV_8UC3 && bgr.cols == w_ && bgr.rows == h_);
    copy_to_tensor(bgr, impl_->req.get_input_tensor());
    impl_->req.start_async();
    impl_->in_flight = true;
}

void Segmenter::wait(cv::Mat& prob) {
    if (impl_->in_flight) {
        impl_->req.wait();
        impl_->in_flight = false;
    }
    const float* l = impl_->req.get_output_tensor(0).data<const float>();
    const int plane = out_w_ * out_h_;
    prob.create(out_h_, out_w_, CV_32F);
    float* p = prob.ptr<float>();
    if (impl_->output_is_prob) {
        std::memcpy(p, l + plane, (size_t)plane * sizeof(float));
    } else {
        // [1, 2, out_h, out_w] raw logits: softmax over two classes = sigmoid(person - bg).
        for (int i = 0; i < plane; i++) p[i] = 1.f / (1.f + std::exp(l[i] - l[i + plane]));
    }
}

void Segmenter::infer(const cv::Mat& bgr, cv::Mat& prob) {
    start(bgr);
    wait(prob);
}

}  // namespace sp12
