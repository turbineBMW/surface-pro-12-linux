// SPDX-License-Identifier: MIT
#include "segmenter.h"
#include <cmath>
#include <openvino/openvino.hpp>
#include "ovutil.h"

namespace sp12 {

struct Segmenter::Impl {
    ov::Core core;
    ov::CompiledModel cm;
    ov::InferRequest req;
};

Segmenter::Segmenter(const std::string& model, const std::string& device, int width, int height,
                     const std::string& cache_dir)
    : impl_(new Impl), w_(width), h_(height) {
    auto m = impl_->core.read_model(model);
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
