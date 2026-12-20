#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <limits>
#include <math.h>
#include <vector>

#include "../math/ma_math.h"
#include "../utils/ma_nms.h"

#include "ma_model_yolov8.h"

namespace ma::model {

constexpr char TAG[] = "ma::model::yolov8";

YoloV8::YoloV8(Engine* p_engine_) : Detector(p_engine_, "YoloV8", MA_MODEL_TYPE_YOLOV8) {
    MA_ASSERT(p_engine_ != nullptr);

    const auto& input_shape = p_engine_->getInputShape(0);

    for (size_t i = 0; i < 6; ++i) {
        outputs_[i] = p_engine_->getOutput(i);
    }

    int n = input_shape.dims[0], h = input_shape.dims[1], w = input_shape.dims[2], c = input_shape.dims[3];
    bool is_nhwc = c == 3 || c == 1;

    if (!is_nhwc)
        std::swap(h, c);

    // Calculate expected output size based on input
    int s = w >> 5, m = w >> 4, l = w >> 3;

    num_record_ = (s * s + m * m + l * l);
    // Layout checked by isValid(): outputs 0-2 are box, outputs 3-5 are class scores.
    num_class_  = outputs_[3].shape.dims[1];
}

YoloV8::~YoloV8() {}

bool YoloV8::isValid(Engine* engine) {

    const auto inputs_count  = engine->getInputSize();
    const auto outputs_count = engine->getOutputSize();

    if (inputs_count != 1 || outputs_count < 6) {
        return false;
    }
    const auto& input_shape = engine->getInputShape(0);

    // Validate input shape
    if (input_shape.size != 4)
        return false;

    int n = input_shape.dims[0], h = input_shape.dims[1], w = input_shape.dims[2], c = input_shape.dims[3];
    bool is_nhwc = c == 3 || c == 1;

    if (!is_nhwc)
        std::swap(h, c);

    if (n != 1 || h < 32 || h % 32 != 0 || (c != 3 && c != 1))
        return false;

    // Calculate expected output size based on input
    int s = w >> 5, m = w >> 4, l = w >> 3;
    int ibox_len = (s * s + m * m + l * l);

    // Validate output shape
    for (size_t i = 0; i < 3; i += 1) {
        auto box_shape = engine->getOutputShape(i);
        auto cls_shape = engine->getOutputShape(i + 3);
        if (box_shape.size != 4 || box_shape.dims[0] != 1 || box_shape.dims[1] != 64 || box_shape.dims[2] != (w >> (i + 3)) || box_shape.dims[3] != (w >> (i + 3))) {
            return false;
        }
        if (cls_shape.size != 4 || cls_shape.dims[0] != 1 || cls_shape.dims[2] != (w >> (i + 3)) || cls_shape.dims[3] != (w >> (i + 3))) {
            return false;
        }
    }

    return true;
}

static void compute_dfl(float* tensor, int dfl_len, float* box) {
    for (int b = 0; b < 4; b++) {
        float exp_t[dfl_len];
        float exp_sum = 0;
        float acc_sum = 0;
        for (int i = 0; i < dfl_len; i++) {
            exp_t[i] = exp(tensor[i + b * dfl_len]);
            exp_sum += exp_t[i];
        }

        for (int i = 0; i < dfl_len; i++) {
            acc_sum += exp_t[i] / exp_sum * i;
        }
        box[b] = acc_sum;
    }
}
ma_err_t YoloV8::postProcessI8() {

    int dfl_len                             = outputs_[0].shape.dims[1] / 4;
    const auto score_threshold              = threshold_score_;
    const auto iou_threshold                = threshold_nms_;
    const float score_threshold_non_sigmoid = ma::math::inverseSigmoid(score_threshold);

#if (defined(MA_USE_ENGINE_CVI) && MA_USE_ENGINE_CVI) || defined(__linux__)
    constexpr int kTile = 256;
#else
    constexpr int kTile = 128;
#endif
    int8_t max_score[kTile];
    int16_t max_cls[kTile];
    const bool use_tiled = (num_class_ <= std::numeric_limits<int16_t>::max());

    for (int i = 0; i < 3; i++) {
        if (num_class_ <= 0) {
            continue;
        }
        const auto& box_out        = outputs_[i];
        const auto& score_out      = outputs_[i + 3];
        int grid_h                 = box_out.shape.dims[2];
        int grid_w                 = box_out.shape.dims[3];
        if (grid_h <= 0 || grid_w <= 0) {
            continue;
        }
        int grid_l                 = grid_h * grid_w;
        int stride                 = img_.height / grid_h;
        const int8_t* output_score = score_out.data.s8;
        const int8_t* output_box   = box_out.data.s8;
        const float score_scale    = score_out.quant_param.scale;
        const int32_t score_zp     = score_out.quant_param.zero_point;
        const float box_scale      = box_out.quant_param.scale;
        const int32_t box_zp       = box_out.quant_param.zero_point;

        for (int base = 0; base < grid_l; base += kTile) {
            int tile_len = std::min(kTile, grid_l - base);

            if (use_tiled) {
                const int8_t* plane0 = output_score + base;
                for (int t = 0; t < tile_len; ++t) {
                    max_score[t] = plane0[t];
                    max_cls[t]   = 0;
                }

                for (int c = 1; c < num_class_; ++c) {
                    const int8_t* cls_plane = output_score + static_cast<size_t>(c) * grid_l + base;
                    for (int t = 0; t < tile_len; ++t) {
                        int8_t score = cls_plane[t];
                        if (score < max_score[t]) [[likely]] {
                            continue;
                        }
                        max_score[t] = score;
                        max_cls[t]   = static_cast<int16_t>(c);
                    }
                }
            }

            for (int t = 0; t < tile_len; ++t) {
                int idx    = base + t;
                int target = -1;
                int8_t max = -128;
                if (use_tiled) {
                    max    = max_score[t];
                    target = max_cls[t];
                } else {
                    size_t offset = static_cast<size_t>(idx);
                    for (int c = 0; c < num_class_; ++c) {
                        int8_t score = output_score[offset];
                        offset += grid_l;
                        if (score < max) [[likely]] {
                            continue;
                        }
                        max    = score;
                        target = c;
                    }
                }

                if (target < 0)
                    continue;

                float score = ma::math::dequantizeValue(max, score_scale, score_zp);

                if (score > score_threshold_non_sigmoid) {
                    int j = idx / grid_w;
                    int k = idx % grid_w;
                    float rect[4];
                    float before_dfl[dfl_len * 4];
                    size_t offset = static_cast<size_t>(idx);
                    for (int b = 0; b < dfl_len * 4; b++) {
                        before_dfl[b] = ma::math::dequantizeValue(output_box[offset], box_scale, box_zp);
                        offset += grid_l;
                    }
                    compute_dfl(before_dfl, dfl_len, rect);

                    float x1, y1, x2, y2, w, h;
                    x1 = (-rect[0] + k + 0.5) * stride;
                    y1 = (-rect[1] + j + 0.5) * stride;
                    x2 = (rect[2] + k + 0.5) * stride;
                    y2 = (rect[3] + j + 0.5) * stride;
                    w  = x2 - x1;
                    h  = y2 - y1;

                    ma_bbox_t box;
                    box.score  = ma::math::sigmoid(score);
                    box.target = target;
                    box.x      = (x1 + w / 2.0) / img_.width;
                    box.y      = (y1 + h / 2.0) / img_.height;
                    box.w      = w / img_.width;
                    box.h      = h / img_.height;
                    results_.emplace_front(std::move(box));
                }
            }
        }
    }
    return MA_OK;
}
ma_err_t YoloV8::postProcessF32() {

    int dfl_len                             = outputs_[0].shape.dims[1] / 4;
    const auto score_threshold              = threshold_score_;
    const auto iou_threshold                = threshold_nms_;
    const float score_threshold_non_sigmoid = ma::math::inverseSigmoid(score_threshold);

#if (defined(MA_USE_ENGINE_CVI) && MA_USE_ENGINE_CVI) || defined(__linux__)
    constexpr int kTile = 256;
#else
    constexpr int kTile = 128;
#endif
    float max_score[kTile];
    int16_t max_cls[kTile];
    const bool use_tiled = (num_class_ <= std::numeric_limits<int16_t>::max());

    for (int i = 0; i < 3; i++) {
        if (num_class_ <= 0) {
            continue;
        }
        const auto& box_out       = outputs_[i];
        const auto& score_out     = outputs_[i + 3];
        int grid_h                = box_out.shape.dims[2];
        int grid_w                = box_out.shape.dims[3];
        if (grid_h <= 0 || grid_w <= 0) {
            continue;
        }
        int grid_l                = grid_h * grid_w;
        int stride                = img_.height / grid_h;
        const float* output_score = score_out.data.f32;
        const float* output_box   = box_out.data.f32;

        for (int base = 0; base < grid_l; base += kTile) {
            int tile_len = std::min(kTile, grid_l - base);

            if (use_tiled) {
                for (int t = 0; t < tile_len; ++t) {
                    max_score[t] = score_threshold_non_sigmoid;
                    max_cls[t]   = -1;
                }

                for (int c = 0; c < num_class_; ++c) {
                    const float* cls_plane = output_score + static_cast<size_t>(c) * grid_l + base;
                    for (int t = 0; t < tile_len; ++t) {
                        float score = cls_plane[t];
                        if (score < max_score[t]) [[likely]] {
                            continue;
                        }
                        max_score[t] = score;
                        max_cls[t]   = static_cast<int16_t>(c);
                    }
                }
            }

            for (int t = 0; t < tile_len; ++t) {
                int idx    = base + t;
                int target = -1;
                float max  = score_threshold_non_sigmoid;
                if (use_tiled) {
                    max    = max_score[t];
                    target = max_cls[t];
                } else {
                    size_t offset = static_cast<size_t>(idx);
                    for (int c = 0; c < num_class_; ++c) {
                        float score = output_score[offset];
                        offset += grid_l;
                        if (score < max) [[likely]] {
                            continue;
                        }
                        max    = score;
                        target = c;
                    }
                }

                if (target < 0)
                    continue;

                if (max > score_threshold_non_sigmoid) {
                    int j = idx / grid_w;
                    int k = idx % grid_w;
                    float rect[4];
                    float before_dfl[dfl_len * 4];
                    size_t offset = static_cast<size_t>(idx);
                    for (int b = 0; b < dfl_len * 4; b++) {
                        before_dfl[b] = output_box[offset];
                        offset += grid_l;
                    }
                    compute_dfl(before_dfl, dfl_len, rect);

                    float x1, y1, x2, y2, w, h;
                    x1 = (-rect[0] + k + 0.5) * stride;
                    y1 = (-rect[1] + j + 0.5) * stride;
                    x2 = (rect[2] + k + 0.5) * stride;
                    y2 = (rect[3] + j + 0.5) * stride;
                    w  = x2 - x1;
                    h  = y2 - y1;

                    ma_bbox_t box;
                    box.score  = ma::math::sigmoid(max);
                    box.target = target;
                    box.x      = (x1 + w / 2.0) / img_.width;
                    box.y      = (y1 + h / 2.0) / img_.height;
                    box.w      = w / img_.width;
                    box.h      = h / img_.height;
                    results_.emplace_front(std::move(box));
                }
            }
        }
    }

    return MA_OK;
}

ma_err_t YoloV8::postprocess() {
    ma_err_t err = MA_OK;
    results_.clear();

    if (outputs_[0].type == MA_TENSOR_TYPE_F32) {
        err = postProcessF32();
    } else if (outputs_[0].type == MA_TENSOR_TYPE_S8) {
        err = postProcessI8();
    } else {
        return MA_ENOTSUP;
    }

    ma::utils::nms(results_, threshold_nms_, threshold_score_, false, false);

    results_.sort([](const ma_bbox_t& a, const ma_bbox_t& b) { return a.x < b.x; });

    return err;
}
}  // namespace ma::model
