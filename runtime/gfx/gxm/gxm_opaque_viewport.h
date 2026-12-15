#pragma once

#include <cstdint>

#include "gfx/device.h"

namespace radical::gfx::gxm {

// A normalized RGBA render target cleared to alpha one stays opaque through masked alpha,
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
        return valid_ && equals(current, requested) && contains(area_, current);
    }

private:
    static bool equals(const Viewport& a, const Viewport& b) {
        return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
    }
    static bool contains(const Viewport& outer, const Viewport& inner) {
        if (inner.width <= 0 || inner.height <= 0 || inner.x < outer.x || inner.y < outer.y) return false;
        return int64_t(inner.x) + inner.width <= int64_t(outer.x) + outer.width &&
               int64_t(inner.y) + inner.height <= int64_t(outer.y) + outer.height;
    }

    Viewport area_{};
    bool valid_ = false;
};

}  // namespace radical::gfx::gxm
