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
    const std::string& device() const { return device_; }
    // bgr: CV_8UC3, exactly width x height. prob: CV_32F, same size, the
    // probability that each pixel is a person (0..1).
    void infer(const cv::Mat& bgr, cv::Mat& prob);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int w_, h_;
    std::string device_;
};

}  // namespace sp12
