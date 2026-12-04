// Person segmentation through OpenVINO (NPU, GPU or CPU): PP-HumanSeg v1
// lite from OpenCV Zoo, two-class logits (background, person). Trained at
// 192x192; runs at any size that is a multiple of 32.
// SPDX-License-Identifier: MIT
#pragma once
#include <memory>
#include <string>
#include <opencv2/core.hpp>

namespace sp12 {

class Segmenter {
public:
    // Throws std::exception on failure (missing model, device not found).
    Segmenter(const std::string& model, const std::string& device, int width, int height,
              const std::string& cache_dir = "");
    ~Segmenter();
    int width() const { return w_; }
    int height() const { return h_; }
    // Output probability map size (H/4 x W/4 when the model's final 4x upscale
    // is cut off so the NPU returns compact logits directly).
    int out_width() const { return out_w_; }
    int out_height() const { return out_h_; }
    const std::string& device() const { return device_; }
    // Asynchronous interface so CPU work (guided-filter guide prep, blur) can
    // overlap with NPU execution on the same frame.
    // bgr: CV_8UC3, exactly width x height.
    void start(const cv::Mat& bgr);
    // Waits for start() and fills prob (CV_32F, out_width x out_height, 0..1).
    void wait(cv::Mat& prob);
    void infer(const cv::Mat& bgr, cv::Mat& prob);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int w_, h_;
    int out_w_, out_h_;
    std::string device_;
};

}  // namespace sp12
