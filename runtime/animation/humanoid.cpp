#include "animation/humanoid.h"
#include "animation/animator_internal.h"
#include "core/unity_math.h"
#include <cmath>

namespace radical {

void Animator::set_avatar(Object* o) {
    const int32_t id = o && !o->destroyed && !o->destroying ? o->instance_id : 0;
    if (avatar_id == id) return;
    avatar_id = id;
    human.reset();
    bind_cache.reset();
    if (runtime) runtime->bound = false;
    if (timeline) timeline->rt.bound = false;
}

namespace anim {

namespace {
constexpr Quaternion identity{0, 0, 0, 1};
Vector3 add(Vector3 a, Vector3 b) { return {a.x+b.x, a.y+b.y, a.z+b.z}; }
Vector3 sub(Vector3 a, Vector3 b) { return {a.x-b.x, a.y-b.y, a.z-b.z}; }
Vector3 mul(Vector3 a, float s) { return {a.x*s, a.y*s, a.z*s}; }
float dot(Vector3 a, Vector3 b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
Vector3 cross(Vector3 a, Vector3 b) {
    return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
}
float length(Vector3 a) { return std::sqrt(dot(a, a)); }
Vector3 unit(Vector3 a) { float n = length(a); return n > 1e-7f ? mul(a, 1/n) : Vector3{}; }
Quaternion inverse(Quaternion q) { return {-q.x, -q.y, -q.z, q.w}; }
Quaternion normalized(Quaternion q) {
    const float n = std::sqrt(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w);
    if (n < 1e-7f || !std::isfinite(n)) return identity;
    const float f = (q.w < 0 ? -1.f : 1.f) / n;
    return {q.x*f, q.y*f, q.z*f, q.w*f};
}
Quaternion weighted(Quaternion q, float w) {
    q = normalized(q);
    return normalized({q.x*w, q.y*w, q.z*w, 1 + (q.w-1)*w});
}
Quaternion from_to(Vector3 a, Vector3 b) {
    a = unit(a);
    b = unit(b);
    Vector3 v = cross(a, b);
    float w = 1 + dot(a, b);
    if (w < 1e-6f) v = cross(a, std::fabs(a.x) < .8f ? Vector3{1,0,0} : Vector3{0,1,0});
    return normalized({v.x, v.y, v.z, w});
}

// xyz are twist, lateral swing, flexion. HumanTrait lists muscles in a different order.
void muscles(HumanRig& r) {
    auto set = [&](int id, int x, int y, int z) {
        int* m = r.joints[id].muscle;
        m[0] = x; m[1] = y; m[2] = z;
    };
    set(7, 2, 1, 0);
    set(8, 5, 4, 3);
    set(54, 8, 7, 6);
    set(9, 11, 10, 9);
    set(10, 14, 13, 12);
    set(23, -1, 20, 19);
    for (int i = 0; i < 2; ++i) {
        set(21+i, -1, 16+2*i, 15+2*i);
        int leg = 21+i*8, arm = 37+i*9;
        set(1+i, leg+2, leg+1, leg);
        set(3+i, leg+4, -1, leg+3);
        set(5+i, -1, leg+6, leg+5);
        set(19+i, -1, -1, leg+7);
        set(11+i, -1, arm+1, arm);
        set(13+i, arm+4, arm+3, arm+2);
        set(15+i, arm+6, -1, arm+5);
        set(17+i, -1, arm+8, arm+7);
    }
    for (int i = 0; i < 10; ++i) {
        int id = 24+i*3, m = 55+i*4;
        set(id, -1, m+1, m);
        set(id+1, -1, -1, m+2);
        set(id+2, -1, -1, m+3);
    }
}

void map_bones(HumanRig& r, Transform* root, uint32_t owner) {
    std::unordered_map<uint32_t, int32_t> paths, names;
    collect_paths_full(root, 0xffffffffu, false, paths, 0);
    for (auto [hash, id] : paths) {
        auto* t = fast_object_cast<Transform>(find_object(id));
        if (!t || !t->game_object) continue;
        auto name = t->game_object->name.view();
        auto result = names.emplace(crc32(name.data(), name.size()), id);
        if (!result.second) result.first->second = 0; // never guess between duplicate names
    }
    const auto& d = r.avatar->data;
    r.hierarchy = root->subtree_structure_version;
    r.root_id = root->instance_id;
    r.dirty = true;
    r.names = compact_name_any_write_epoch();
    r.id_epoch = instance_id_change_epoch();
    r.epoch = graveyard_flush_epoch();
    r.retire_epoch = anim_retire_epoch();
    r.joints = {};
    muscles(r);
    for (int i = 0; i < 55; ++i) {
        int k = native_bone(i);
        const auto& ids = k < 25 ? d.body : k < 40 ? d.left : d.right;
        if (k >= 25) k -= k < 40 ? 25 : 40;
        if (size_t(k) >= ids.size()) continue;
        const size_t n = size_t(ids[k]);
        if (n >= d.human.nodes.size()) continue;
        const size_t idx = n < d.to_avatar.size() ? size_t(d.to_avatar[n]) : n;
        int32_t id = 0;
        if (idx < d.skeleton.ids.size()) {
            auto it = paths.find(d.skeleton.ids[idx]);
            if (it != paths.end()) id = it->second;
        }
        if (!id && idx < d.names.size()) {
            auto it = names.find(d.names[idx]);
            if (it != names.end()) id = it->second;
        }
        if (!id) continue;
        auto& j = r.joints[i];
        auto* transform = fast_object_cast<Transform>(find_object(id));
        if (!transform || transform->destroyed || transform->destroying) continue;
        j.transform = transform;
        j.id = id;
        j.node = int(n);
        size_t ax = size_t(d.human.nodes[n].axes);
        if (ax < d.human.axes.size()) j.axes = d.human.axes[ax];
        j.rest = normalized(j.axes.pre * inverse(j.axes.post));
        register_bound_target(owner, j.transform, AnimWriteDomain::Transform);
    }
}
} // namespace

// UpperChest was appended to HumanBodyBones, but is between Chest and Neck in AvatarConstant.
int native_bone(int i) { return i < 0 || i >= 55 ? -1 : i == 54 ? 9 : i >= 9 ? i+1 : i; }
int mono_bone(int i) { return i < 0 || i >= 55 ? -1 : i == 9 ? 54 : i > 9 ? i-1 : i; }

float human_default(uint32_t attr) {
    return attr == 8 || (attr < 42 && attr % 7 == 6) ? 1.f : 0.f;
}

HumanRig* human_rig(Animator* a) {
    if (!a || !a->avatar_id || !a->game_object) return nullptr;
    Transform* root = a->game_object->transform();
    if (!root) return nullptr;
    auto& rig = a->human;
    const uint64_t epoch = graveyard_flush_epoch();
    const uint64_t id_epoch = instance_id_change_epoch();
    const uint64_t retire_epoch = anim_retire_epoch();
    bool remap = false;
    if (!rig || rig->epoch != epoch || rig->id_epoch != id_epoch) {
        auto* av = fast_object_cast<Avatar>(a->avatar());
        if (!av || !av->data.is_human()) {
            rig.reset();
            return nullptr;
        }
        if (!rig || rig->avatar != av) {
            rig = std::make_shared<HumanRig>();
            rig->avatar = av;
            for (int i = 0; i < HumanRig::channels; ++i) rig->values[i] = human_default(i);
        }
        rig->epoch = epoch;
        rig->id_epoch = id_epoch;
        for (auto& j : rig->joints) {
            if (j.id && find_object(j.id) != j.transform) {
                j.transform = nullptr;
                remap = true;
            }
        }
    }
    if (rig->avatar->destroyed || rig->avatar->destroying || rig->avatar->instance_id != a->avatar_id) {
        rig.reset();
        return nullptr;
    }
    // Every mapped joint is anim_bound. Retirement advances the animation epoch,
    // and DestroyImmediate marks the root hierarchy before invoking callbacks.
    // ID changes and graveyard flushes were checked by pointer lookup above.
    if (rig->retire_epoch != retire_epoch) {
        rig->retire_epoch = retire_epoch;
        for (const auto& j : rig->joints) {
            auto* t = j.transform;
            if (t && (t->destroyed || t->destroying || t->instance_id != j.id)) {
                remap = true;
                break;
            }
        }
    }
    if (remap || rig->root_id != root->instance_id || rig->hierarchy != root->subtree_structure_version ||
        rig->names != compact_name_any_write_epoch()) map_bones(*rig, root, a->creation);
    return rig.get();
}

Transform* human_bone(Animator* a, int id) {
    auto* r = human_rig(a);
    return r && unsigned(id) < r->joints.size() ? r->joints[id].transform : nullptr;
}


// HumanPoseMask is packed differently from the standalone AvatarMask's 13 part flags.
// Root, 55 body muscles, four goals, two hands, then the 21 translation DOFs.
bool human_active(const Layer& layer, uint32_t attr) {
    if (attr >= HumanRig::channels) return false;
    const uint32_t bit = attr < 14 ? 0 : attr < 42 ? 56 + (attr-14)/7 :
                         attr < 97 ? attr-41 : attr < 137 ? 60 + (attr-97)/20 : 62 + (attr-137)/3;
    return (layer.body_mask[bit/32] & (1u << (bit%32))) != 0;
}

void human_motion(const Contribution& c, float weight, float scale, Vector3& delta, Quaternion& rotation) {
    const auto& d = *c.data;
    const auto& curves = d.motion_curves;
    auto sample = [&](int i, float t) {
        return curves[i] < 0 ? human_default(i) : d.sample_curve(uint32_t(curves[i]), t);
    };
    auto position = [&](float t) { return Vector3{sample(0,t), sample(1,t), sample(2,t)}; };
    auto orientation = [&](float t) {
        return normalized({sample(3,t), sample(4,t), sample(5,t), sample(6,t)});
    };
    float a = c.prev_nt + c.cycle_offset, b = c.nt + c.cycle_offset;
    float loops = 0;
    if (c.loop) {
        loops = std::floor(b) - std::floor(a);
        a -= std::floor(a);
        b -= std::floor(b);
    }
    a = std::clamp(a, 0.f, 1.f) * c.length;
    b = std::clamp(b, 0.f, 1.f) * c.length;
    auto dp = sub(position(b), position(a));
    const Quaternion start = orientation(a);
    Quaternion dq = inverse(start) * orientation(b);
    if (loops != 0) {
        dp = add(dp, mul(sub(position(c.length), position(0)), loops));
        Quaternion cycle = orientation(c.length) * inverse(orientation(0));
        if (loops < 0) cycle = inverse(cycle);
        Quaternion offset = identity;
        for (float n = std::fabs(loops); n >= 1 && std::isfinite(n); n = std::floor(n*.5f)) {
            if (std::fmod(n, 2.f) != 0) offset = normalized(offset * cycle);
            cycle = normalized(cycle * cycle);
        }
        dq = inverse(start) * offset * orientation(b);
    }
    delta = add(delta, mul(rotate(inverse(start), dp), weight * scale));
    rotation = normalized(rotation * weighted(dq, weight));
}

namespace {
Quaternion muscle_rotation(const HumanRig::Joint& j, const float* values, float twist, Quaternion& carry) {
    const auto& a = j.axes;
    auto angle = [&](int axis, float sign, float lo, float hi) {
        const int index = j.muscle[axis];
        const float v = index < 0 ? 0 : values[42+index];
        const float half = .5f * sign * v * (v < 0 ? -lo : hi);
        return std::isfinite(half) ? half : 0.f;
    };
    const float x = angle(0, a.sign.x, a.min.x, a.max.x);
    const float y = angle(1, a.sign.y, a.min.y, a.max.y);
    const float z = angle(2, a.sign.z, a.min.z, a.max.z);
    if (x == 0 && y == 0 && z == 0) {
        const auto incoming = carry;
        carry = identity;
        return incoming.x == 0 && incoming.y == 0 && incoming.z == 0 ? j.rest : normalized(incoming * j.rest);
    }
    // Saturate just below the half-turn pole. Crossing it reverses the direction of swing.
    auto swing_axis = [](float half) {
        constexpr float limit = 1.570795f;
        return half == 0 ? 0.f : detmath::tan(std::clamp(half, -limit, limit));
    };
    const Quaternion swing = normalized({0, swing_axis(y), swing_axis(z), 1});
    const float half = x * twist;
    const auto sc = detmath::sincos(half);
    Quaternion q = swing * Quaternion{sc.s, 0, 0, sc.c};
    q = carry * a.pre * q * inverse(a.post);
    // Leave the endpoint orientation invariant when sharing twist with the next joint.
    carry = identity;
    if (x != half) {
        const auto remaining = detmath::sincos(x-half);
        carry = a.post * Quaternion{remaining.s, 0, 0, remaining.c} * inverse(a.post);
    }
    return normalized(q);
}

void local_rotation(TransformWriteBatch& writes, Transform* t, Quaternion q, float eps) {
    auto& old = t->local_rotation;
    if (std::fabs(old.x-q.x) <= eps && std::fabs(old.y-q.y) <= eps &&
        std::fabs(old.z-q.z) <= eps && std::fabs(old.w-q.w) <= eps) return;
    old = q;
    writes.mark(t);
}
void local_position(TransformWriteBatch& writes, Transform* t, Vector3 p, float eps) {
    auto& old = t->local_position;
    if (std::fabs(old.x-p.x) <= eps && std::fabs(old.y-p.y) <= eps && std::fabs(old.z-p.z) <= eps) return;
    old = p;
    writes.mark(t);
}

// Body axes are defined by the four proximal limb joints, independent of the clip's spine bend.
Quaternion body_rotation(const Vector3* p) {
    const Vector3 up = unit(sub(add(p[13], p[14]), add(p[1], p[2])));
    const Vector3 lateral = unit(add(sub(p[14], p[13]), sub(p[2], p[1])));
    // Both cross products retain the sine of the angle between up and lateral. Normalizing
    // these columns separately changes Unity's body yaw when the shoulders are tilted.
    const Vector3 forward = cross(lateral, up), right = cross(up, forward);
    if (dot(forward, forward) < 1e-8f) return identity;
    const float trace = right.x + up.y + forward.z;
    if (trace > 0)
        return normalized({up.z-forward.y, forward.x-right.z, right.y-up.x, 1+trace});
    if (right.x >= up.y && right.x >= forward.z)
        return normalized({1+right.x-up.y-forward.z, right.y+up.x, right.z+forward.x, up.z-forward.y});
    if (up.y >= forward.z)
        return normalized({right.y+up.x, 1+up.y-right.x-forward.z, up.z+forward.y, forward.x-right.z});
    return normalized({right.z+forward.x, up.z+forward.y, 1+forward.z-right.x-up.y, right.y-up.x});
}

Vector3 body_center(const HumanRig& r, const Vector3* p) {
    const auto& d = r.avatar->data;
    Vector3 center{};
    for (size_t k = 0; k < d.mass.size() && k < 25; ++k) {
        const int i = mono_bone(int(k));
        if (!r.joints[i].transform || !d.mass[k]) continue;
        Vector3 point = p[i];
        int child = -1;
        if (i == 0) {
            if (r.joints[1].transform && r.joints[2].transform && r.joints[7].transform)
                point = mul(add(add(p[1], p[2]), p[7]), 1.f/3);
        } else if (i == 7 || i == 8 || i == 54) {
            if (i == 7 && r.joints[8].transform) child = 8;
            else if (i != 54 && r.joints[54].transform) child = 54;
            else {
                int count = 1;
                for (int j : {9, 11, 12}) if (r.joints[j].transform) {
                    point = add(point, p[j]);
                    ++count;
                }
                point = mul(point, 1.f/count);
            }
        } else if (i == 9) child = 10;
        else if ((i >= 1 && i <= 4) || (i >= 11 && i <= 16)) child = i+2;
        // Unity's left forearm mass spans upper arm to wrist. This asymmetry also appears
        // in the rest center m_RootX on a symmetric T-pose (verified with HumanPoseHandler).
        if (i == 15 && r.joints[13].transform) point = p[13];
        if (child >= 0 && r.joints[child].transform) point = mul(add(point, p[child]), .5f);
        center = add(center, mul(point, d.mass[k]));
    }
    return center;
}

Vector3 track_position(const float* v) { return {v[0], v[1], v[2]}; }
Quaternion track_rotation(const float* v) { return normalized({v[3], v[4], v[5], v[6]}); }
} // namespace

bool HumanPose::write(uint32_t index, uint8_t width, const float* v, bool animated) {
    has_pose = true;
    bool changed = false;
    for (int k = 0; k < width; ++k) {
        const auto i = index + k;
        const float value = std::isfinite(v[k]) ? v[k] : human_default(i);
        changed |= values[i] != value;
        present[i] = animated;
        values[i] = value;
    }
    if (index >= 137) {
        bool& flag = translated[(index-137)/3];
        changed |= !flag;
        flag = true;
    }
    if (changed && index >= 7) dirty = true;
    return changed;
}

static constexpr int translated_joints[] = {7,8,54,9,10, 1,3,5,19, 2,4,6,20, 11,13,15,17, 12,14,16,18};

void sample_joints(const HumanRig& r, const HumanPose& pose, HumanJoints& out) {
    const auto& d = r.avatar->data;
    const auto& joints = r.joints;
    if (d.tdof) {
        for (int i = 0; i < 21; ++i) {
            const auto& j = joints[translated_joints[i]];
            if (!j.transform || size_t(j.node) >= d.human_pose.size() || !pose.translated[i]) continue;
            auto offset = mul(track_position(pose.values + 137 + 3*i), d.scale);
            out.position[i] = add(d.human_pose[j.node].t, rotate(j.axes.pre, offset));
        }
    }
    Quaternion carry[55];
    std::fill_n(carry, 55, identity);
    for (int i = 1; i < 55; ++i) {
        const auto& j = joints[i];
        if (!j.transform || size_t(j.node) >= d.human.nodes.size() ||
            size_t(d.human.nodes[j.node].axes) >= d.human.axes.size()) continue;
        float twist = 1;
        if (i <= 2) twist = d.upper_leg_twist;
        else if (i <= 4) twist = d.leg_twist;
        else if (i == 13 || i == 14) twist = d.arm_twist;
        else if (i == 15 || i == 16) twist = d.forearm_twist;
        Quaternion q = muscle_rotation(j, pose.values, twist, carry[i]);
        if (twist != 1) carry[i+2] = carry[i];
        out.rotation[i] = q;
    }
}

void apply_human(Animator* a, HumanRig& r, float epsilon, const HumanJoints* sampled) {
    const auto& d = r.avatar->data;
    auto& joints = r.joints;
    Transform* root = a->game_object->transform();
    Transform* hips = joints[0].transform;
    if (!root || !hips) return;

    TransformWriteBatch writes(joints.size() * 2);  // at most one translation and rotation per joint
    const uint16_t depth = transform_depth(root);
    bool shared = false;
    auto writable = [&](Transform* t, Kind kind) {
        if (!t->anim_shared) return true;
        shared = true;
        return allow_controller_transform_write(t, kind, depth, true);
    };
    HumanJoints local;
    if (!sampled) {
        sample_joints(r, r, local);
        sampled = &local;
    }
    if (d.tdof) {
        for (int i = 0; i < 21; ++i) {
            const auto& j = joints[translated_joints[i]];
            if (!j.transform || size_t(j.node) >= d.human_pose.size() ||
                !r.translated[i] || !writable(j.transform, Kind::Position)) continue;
            local_position(writes, j.transform, sampled->position[i], epsilon);
        }
    }
    for (int i = 1; i < 55; ++i) {
        const auto& j = joints[i];
        if (!j.transform || size_t(j.node) >= d.human.nodes.size() ||
            size_t(d.human.nodes[j.node].axes) >= d.human.axes.size()) continue;
        if (writable(j.transform, Kind::Rotation)) local_rotation(writes, j.transform, sampled->rotation[i], epsilon);
    }

    // Measure in hips space so this frame never feeds the previous hips transform back into the pose.
    Vector3 p[55]{};
    // Accumulate local offsets before adding any world translation. Subtracting two world
    // positions loses the small limb offsets on characters far from the scene origin.
    auto scaled = [](Vector3 v, Vector3 s) { return Vector3{v.x*s.x, v.y*s.y, v.z*s.z}; };
    for (int i = 1; i < 55; ++i) {
        if (i >= 24 && i != 54) continue;
        auto* t = joints[i].transform;
        if (!t) continue;
        Vector3 offset = t->local_position;
        Transform* parent = t->parent;
        while (parent && parent != hips && parent != root) {
            offset = add(parent->local_position, rotate(parent->local_rotation, scaled(offset, parent->local_scale)));
            parent = parent->parent;
        }
        if (parent == hips) p[i] = scaled(offset, hips->local_scale);
    }
    const bool complete = joints[1].transform && joints[2].transform && joints[13].transform && joints[14].transform;
    const auto body = complete ? body_rotation(p) : identity;
    const Quaternion target = track_rotation(r.values+7);
    const auto world_q = normalized(root->rotation() * target * d.root.q * inverse(body));
    if (writable(hips, Kind::Rotation))
        local_rotation(writes, hips, normalized(hips->local_rotation_from_world(world_q)), epsilon);
    if (!writable(hips, Kind::Position)) {
        r.dirty = true;
        return;
    }
    Vector3 target_p = mul(track_position(r.values+7), d.scale);
    Vector3 center = body_center(r, p);
    if (d.mass.empty() && size_t(joints[0].node) < d.human_pose.size())
        center = sub(d.root.t, d.human_pose[joints[0].node].t);
    if (hips->parent == root) {
        local_position(writes, hips, sub(target_p, rotate(hips->local_rotation, center)), epsilon);
    } else {
        auto local_target = hips->parent ? hips->parent->inverse_transform_point(root->transform_point(target_p))
                                         : root->transform_point(target_p);
        local_position(writes, hips, sub(local_target, rotate(hips->local_rotation, center)), epsilon);
    }
    r.write_epoch = anim_write_epoch(AnimWriteDomain::Transform);
    r.dirty = shared;  // Recheck claims next pass even for a stationary pose.
}

void begin_ik(Animator* a, HumanRig& r) {
    auto* root = a->game_object->transform();
    r.look = {};
    for (int k = 0; k < 4; ++k) {
        auto& g = r.goals[k];
        g = {};
        Transform* end = r.joints[(k < 2 ? 5 : 15)+k].transform;
        if (!end) continue;
        int attr = 14 + k*7;
        const float* v = r.values + attr;
        g.position = r.present[attr] || r.present[attr+1] || r.present[attr+2]
            ? root->transform_point(mul(track_position(v), r.avatar->data.scale)) : end->position();
        g.rotation = r.present[attr+3] || r.present[attr+4] || r.present[attr+5] || r.present[attr+6]
            ? root->rotation() * track_rotation(v) : end->rotation();
    }
}

void solve_ik(HumanRig& r) {
    TransformWriteBatch writes(r.joints.size());
    auto set_world = [&](Transform* t, Quaternion world) {
        if (t->anim_shared) {
            auto* root = fast_object_cast<Transform>(find_object(r.root_id));
            if (!allow_controller_transform_write(t, Kind::Rotation, transform_depth(root), true)) return;
        }
        const auto local = t->local_rotation_from_world(world);
        if (!finite_rotation(local)) return;
        local_rotation(writes, t, normalized(local), 0);
        r.dirty = true;  // Restore the animated pose before the next IK pass.
    };
    auto aim = [&](int bone, float weight) {
        auto* t = r.joints[bone].transform;
        if (!t || !std::isfinite(weight) || weight <= 0) return;
        auto q = t->rotation();
        auto delta = from_to(rotate(q, {0,0,1}), sub(r.look.position, t->position()));
        const float angle = 2 * detmath::acos(std::clamp(delta.w, 0.f, 1.f));
        const float max_angle = 3.14159265f * (1 - std::clamp(r.look.clamp, 0.f, 1.f));
        if (angle > max_angle && angle > 0) weight *= max_angle/angle;
        set_world(t, weighted(delta, std::clamp(weight * r.look.weight, 0.f, 1.f)) * q);
    };
    if (r.look.weight > 0 && std::isfinite(r.look.weight) && std::isfinite(r.look.clamp) &&
        finite_vector(r.look.position)) {
        aim(7, r.look.body);
        aim(10, r.look.head);
        aim(21, r.look.eyes);
        aim(22, r.look.eyes);
    }
    for (int k = 0; k < 4; ++k) {
        const IKGoal& g = r.goals[k];
        const int id = k < 2 ? 1+k : 11+k;
        auto* a = r.joints[id].transform;
        auto* b = r.joints[id+2].transform;
        auto* c = r.joints[id+4].transform;
        if (!a || !b || !c) continue;
        if (g.position_weight > 0 && std::isfinite(g.position_weight) && finite_vector(g.position)) {
            const Vector3 p = a->position(), mid = b->position(), end = c->position();
            const float ab = length(sub(mid,p)), bc = length(sub(end,mid));
            const Vector3 goal = add(end, mul(sub(g.position,end), std::min(1.f, g.position_weight)));
            const Vector3 axis = unit(sub(goal,p));
            float distance = length(sub(goal,p));
            if (distance > 1e-6f && ab > 1e-6f && bc > 1e-6f) {
                distance = std::clamp(distance, std::fabs(ab-bc), ab+bc);
                const float along = (ab*ab - bc*bc + distance*distance) / (2*distance);
                const float height = std::sqrt(std::max(0.f, ab*ab - along*along));
                auto bend = cross(axis, cross(sub(mid,p), sub(end,p)));
                if (length(bend) < 1e-6f) {
                    Vector3 pole = rotate(a->rotation(), {0, 0, k < 2 ? 1.f : -1.f});
                    bend = sub(pole, mul(axis, dot(axis, pole)));
                    if (length(bend) < 1e-6f)
                        bend = cross(axis, std::fabs(axis.x) < .8f ? Vector3{1,0,0} : Vector3{0,1,0});
                }
                const Vector3 joint = add(mul(axis, along), mul(unit(bend), height));
                set_world(a, from_to(sub(mid,p), joint) * a->rotation());
                const Vector3 elbow = b->position();
                set_world(b, from_to(sub(c->position(),elbow), sub(add(p,mul(axis,distance)),elbow)) * b->rotation());
            }
        }
        if (g.rotation_weight > 0 && std::isfinite(g.rotation_weight) && finite_rotation(g.rotation)) {
            auto old = c->rotation();
            set_world(c, weighted(g.rotation * inverse(old), std::min(1.f, g.rotation_weight)) * old);
        }
    }
}

} // namespace anim
} // namespace radical
