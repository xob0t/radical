// UnityEngine.Gradient's native side: color/alpha keys, mode, colorSpace, and evaluation (core/object.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/math.h"

namespace radical {

// UnityEngine.GradientColorKey layout (Color + float time = 20 bytes).
struct GradientColorKey {
    Color color{1, 1, 1, 1};
    float time = 0.0f;
};
static_assert(sizeof(GradientColorKey) == 20, "UnityEngine.GradientColorKey layout");

// UnityEngine.GradientAlphaKey layout (float alpha + float time = 8 bytes).
struct GradientAlphaKey {
    float alpha = 1.0f;
    float time = 0.0f;
};
static_assert(sizeof(GradientAlphaKey) == 8, "UnityEngine.GradientAlphaKey layout");

// Native backing for UnityEngine.Gradient (referenced via managed m_Ptr generational handle).
// Up to 8 color keys and 8 alpha keys; mode: 0 Blend, 1 Fixed, 2 PerceptualBlend;
// color_space: -1 Uninitialized, 0 Gamma, 1 Linear.
struct NativeGradient {
    Color colors[8]{};
    float color_times[8]{};
    float alphas[8]{};
    float alpha_times[8]{};
    uint8_t color_count = 2;
    uint8_t alpha_count = 2;
    int32_t mode = 0;
    int32_t color_space = -1;

    NativeGradient();

    Color evaluate(float t) const;
    void set_color_keys(const GradientColorKey* keys, size_t count);
    void set_alpha_keys(const GradientAlphaKey* keys, size_t count);
    void get_color_keys(std::vector<GradientColorKey>& out) const;
    void get_alpha_keys(std::vector<GradientAlphaKey>& out) const;
    bool equals(const NativeGradient& other) const;
};

intptr_t create_gradient();
intptr_t create_gradient(const NativeGradient& copy);
NativeGradient* gradient_from_ptr(intptr_t handle);
Color evaluate_gradient(intptr_t handle, float t);
bool copy_gradient(intptr_t handle, NativeGradient& out);
bool update_gradient(intptr_t handle, const NativeGradient& value);
bool gradients_equal(intptr_t a, intptr_t b);
void destroy_gradient(intptr_t handle);
size_t gradient_live_count_for_test();
size_t gradient_graveyard_size_for_test();

}  // namespace radical
