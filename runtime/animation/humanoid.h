#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#include "animation/objects.h"

namespace radical {

namespace serialize { struct FieldTable; }

namespace anim {

struct BonePose {
    Vector3 t{};
    Quaternion q{0, 0, 0, 1};
    Vector3 s{1, 1, 1};
};
struct BoneAxes {
    Quaternion pre{0, 0, 0, 1}, post{0, 0, 0, 1};
    Vector3 sign{1, 1, 1}, min{}, max{};
    float length = 0;
    uint32_t type = 0;
};
struct SkeletonNode {
    int32_t parent = -1, axes = -1;
};
struct Skeleton {
    std::vector<SkeletonNode> nodes;
    std::vector<uint32_t> ids;
    std::vector<BoneAxes> axes;
};
struct AvatarData {
    static const serialize::FieldTable fields;
    Skeleton skeleton, human;
    std::vector<BonePose> pose, defaults, human_pose;
    std::vector<uint32_t> names;
    std::vector<int32_t> to_avatar, to_human, body, left, right;
    std::vector<float> mass;
    BonePose root, motion;
    int32_t motion_index = -1;
    float scale = 1;
    float arm_twist = .5f, forearm_twist = .5f, upper_leg_twist = .5f, leg_twist = .5f;
    float arm_stretch = .05f, leg_stretch = .05f, feet_spacing = 0;
    bool has_left = false, has_right = false, tdof = false;
    bool is_human() const {
        return !body.empty() && size_t(body[0]) < human.nodes.size() && std::isfinite(scale) && scale > 0.f;
    }
};

} // namespace anim

class Avatar final : public Object {
public:
    ~Avatar() override { begin_destroy(); }
    Avatar() : Object(ClassID::Avatar, DeferRegister{}) { register_object(); }
    anim::AvatarData data;
    std::vector<std::pair<uint32_t, std::string>> paths;
};
class AvatarMask final : public Object {
public:
    ~AvatarMask() override { begin_destroy(); }
    AvatarMask() : Object(ClassID::AvatarMask, DeferRegister{}) { register_object(); }
    struct Element {
        std::string path;
        float weight = 0;
    };
    std::vector<uint32_t> mask;
    std::vector<Element> elements;
};
RADICAL_OBJECT_CAST_CLASS_ID(Avatar, ClassID::Avatar);
RADICAL_OBJECT_CAST_CLASS_ID(AvatarMask, ClassID::AvatarMask);

namespace anim {

inline bool finite_vector(Vector3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline bool finite_rotation(Quaternion q) { return finite_vector({q.x, q.y, q.z}) && std::isfinite(q.w); }

struct IKGoal {
    Vector3 position{};
    Quaternion rotation{0, 0, 0, 1};
    float position_weight = 0, rotation_weight = 0;
};
struct LookAt {
    Vector3 position{};
    float weight = 0, body = 0, head = 1, eyes = 0, clamp = .5f;
};
struct HumanPose {
    bool has_pose = false, dirty = true;
    static constexpr int channels = 137 + 3 * 21;
    float values[channels]{};
    bool present[channels]{};  // Authored this evaluation, excluding Write Defaults and held values.
    bool translated[21]{};     // A default write also restores a translation DOF.
    void begin_pose() {
        has_pose = false;
        std::fill_n(present, channels, false);
    }
    bool write(uint32_t index, uint8_t width, const float* v, bool animated);
};

struct HumanJoints {
    Quaternion rotation[55];
    Vector3 position[21];
    Quaternion body_rot{0, 0, 0, 1};
    Vector3 body_center{};
    uint64_t pre_tver_sig = 0;
    uint64_t avatar_body_sig = 0;
    float solve_epsilon = -1.0f;
    bool has_body_solve = false;
};

struct HumanRig : HumanPose {
    struct Joint {
        Transform* transform = nullptr;
        int32_t id = 0;
        BoneAxes axes;
        Quaternion rest{0, 0, 0, 1};
        int muscle[3] = {-1, -1, -1};
        int node = -1;
    };
    struct BodyChainStep {
        Transform* transform = nullptr;
        int8_t joint_index = -1;
        int8_t tdof_index = -1;
    };
    struct BodyBoneChain {
        uint16_t start = 0;
        uint8_t count = 0;
        int8_t tdof_index = -1;
        bool reaches_hips = false;
    };
    std::array<Joint, 55> joints{};
    std::array<BodyBoneChain, 55> body_chains{};
    std::vector<BodyChainStep> body_chain_steps;
    std::vector<Transform*> body_chain_unique;
    uint64_t body_chains_avatar_sig = 0;
    Avatar* avatar = nullptr;
    uint64_t epoch = 0;
    int32_t root_id = 0;
    uint32_t hierarchy = 0;
    uint64_t names = 0, id_epoch = 0, retire_epoch = 0;
    uint64_t write_epoch = 0;
    uint64_t applied_avatar_sig = 0;
    Transform* pose_root = nullptr;
    Transform* pose_root_animator = nullptr;
    int32_t pose_root_id = 0;
    uint32_t pose_root_hierarchy = 0;
    uint64_t pose_root_names = 0;
    uint64_t pose_root_retire = 0;
    uint64_t pose_root_id_epoch = 0;
    uint64_t pose_root_reparent_gen = 0;
    uint64_t pose_root_avatar_sig = 0;
    IKGoal goals[4];
    LookAt look;
    bool in_ik = false;
};

struct Layer;
HumanRig* human_rig(Animator* a);
Transform* human_bone(Animator* a, int id);
int native_bone(int mono);
int mono_bone(int native);
struct Contribution;
void human_motion(const Contribution& c, float weight, float scale, Vector3& delta, Quaternion& rotation);
bool human_active(const Layer& layer, uint32_t attr);
float human_default(uint32_t attr);
inline bool human_quaternion(uint32_t attr) { return attr >= 10 && attr < 42 && attr % 7 >= 3; }
void sample_joints(const HumanRig& rig, const HumanPose& pose, HumanJoints& out,
                   bool compute_body_solve = false, float epsilon = 0.0f);
void apply_human(Animator* a, HumanRig& rig, float epsilon = 0, const HumanJoints* sampled = nullptr);
void begin_ik(Animator* a, HumanRig& rig);
void solve_ik(HumanRig& rig);
uint64_t human_avatar_solve_sig(const HumanRig& r) noexcept;
uint64_t human_pose_root_recomputes_for_test();
uint64_t human_worker_body_solves_for_test();

} // namespace anim
} // namespace radical
