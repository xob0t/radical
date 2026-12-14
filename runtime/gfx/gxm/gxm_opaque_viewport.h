#pragma once

#include "gfx/device.h"

namespace radical::gfx::gxm {

// A normalized backbuffer cleared to alpha one stays opaque through masked alpha,
// additive blending and premultiplied source-over. Never infer coverage from a draw.
class OpaqueViewport {
public:
    void reset() { valid_ = false; }
    void clear(const Viewport& v, int width, int height, float depth, float alpha) {
        // Depth clips the clear triangle even when depth writes are disabled. Use differences
        // after checking the origins, since an invalid viewport's right or bottom can overflow.
        valid_ = alpha == 1.0f && depth >= 0.0f && depth <= 1.0f &&
                 v.x >= 0 && v.y >= 0 && v.x < width && v.y < height &&
                 v.width > 0 && v.height > 0 && v.width <= width - v.x && v.height <= height - v.y;
        if (valid_) area_ = v;
    }
    void draw(const BlendState& effective) {
        if (valid_ && (effective.write_mask & 1))
            valid_ = effective.op_alpha == 0 && effective.src_alpha == 1 &&
                     (effective.dst_alpha == 1 || effective.dst_alpha == 10);
    }
    bool covers(const Viewport& current, const Viewport& requested) const {
        return matches(current) && matches(requested);
    }

private:
    bool matches(const Viewport& v) const {
        return valid_ && area_.x == v.x && area_.y == v.y && area_.width == v.width && area_.height == v.height;
    }

    Viewport area_{};
    bool valid_ = false;
};

}  // namespace radical::gfx::gxm
