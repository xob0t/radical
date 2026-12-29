#pragma once

#include <cstdint>
#include <vector>

namespace radical {
class Camera;
}

namespace radical::render {
class RenderTexture;

// Reference-counting for CommandBuffer handles attached to Cameras so managed GC finalization
// (CommandBuffer.ReleaseBuffer) cannot destroy the native buffer while a Camera still holds it.
bool retain_command_buffer(intptr_t handle);
void release_command_buffer(intptr_t handle);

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
