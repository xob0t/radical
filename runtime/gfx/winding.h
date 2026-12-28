#pragma once

namespace radical::gfx {

// GL.invertCulling applies to draws submitted while rendering a reflection.
// Keep the cached material and mesh state independent of the current camera.
inline bool invert_culling = false;

inline bool effective_front_ccw(bool front_ccw) {
    return front_ccw != invert_culling;
}

}  // namespace radical::gfx
