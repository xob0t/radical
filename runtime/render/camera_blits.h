#pragma once

#include <vector>

namespace radical {
class Camera;
}

namespace radical::render {
class RenderTexture;

// Own the BeforeForwardAlpha pool checkouts until explicit release or the end of transparent draws.
// Shader globals refer to the texture objects independently of those checkouts.
class CameraBlits {
public:
    CameraBlits() = default;
    CameraBlits(const CameraBlits&) = delete;
    CameraBlits& operator=(const CameraBlits&) = delete;
    void execute(Camera* camera, RenderTexture* target);
    ~CameraBlits();

private:
    std::vector<RenderTexture*> textures_;
};
}  // namespace radical::render
