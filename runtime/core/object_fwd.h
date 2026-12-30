// The native object model's names without its definitions (core/object.h): Unity's class ids, the object classes
// declared, and the lookups from an instance id or a managed m_CachedPtr to an Object. A header that only passes
// Object pointers or class ids around includes this one, so a change to the object model doesn't rebuild everything
// that includes it.
#pragma once

#include <cstdint>

namespace radical {

// Unity's persistent class ids, for the types we model. The numbers match Unity's so
// serialized data can be mapped onto them later.
enum class ClassID : int32_t {
    Object = 0,
    GameObject = 1,
    Component = 2,
    Transform = 4,
    Behaviour = 8,
    Camera = 20,
    AnimationClip = 74,
    AudioListener = 81,
    AudioSource = 82,
    AudioClip = 83,
    AudioHighPassFilter = 165,
    AudioReverbZone = 167,
    AudioLowPassFilter = 169,
    AudioDistortionFilter = 170,
    Avatar = 90,
    AvatarMask = 319,
    AnimatorController = 91,
    Animator = 95,
    Animation = 111,
    MonoBehaviour = 114,
    MonoScript = 115,
    AnimatorOverrideController = 221,
    // AudioMixer assets (runtime/audio/audio_mixer.h): the ids a build stores them under.
    AudioMixer = 241,
    AudioMixerGroup = 243,
    AudioMixerSnapshot = 245,
    RectTransform = 224,
    PlayableDirector = 320,
    // Assets (runtime/assets).
    TextAsset = 49,
    AssetBundle = 142,
    // Legacy text (runtime/text).
    Font = 128,
    // Render objects (runtime/render).
    Material = 21,
    MeshRenderer = 23,
    Renderer = 25,
    Texture = 27,
    Texture2D = 28,
    MeshFilter = 33,
    Mesh = 43,
    Shader = 48,
    RenderTexture = 84,
    Cubemap = 89,
    SkinnedMeshRenderer = 137,
    SortingGroup = 210,
    SpriteRenderer = 212,
    Sprite = 213,
    CanvasRenderer = 222,
    Canvas = 223,
    CanvasGroup = 225,
    SpriteMask = 331,
    Grid = 156049354,
    TilemapRenderer = 483693784,
    SpriteShapeRenderer = 1971053207,
    LineRenderer = 120,
    TrailRenderer = 96,
    Tilemap = 1839735485,
    // Physics2D (runtime/physics2d).
    Rigidbody2D = 50,
    CircleCollider2D = 58,
    PolygonCollider2D = 60,
    BoxCollider2D = 61,
    PhysicsMaterial2D = 62,
    CompositeCollider2D = 66,
    EdgeCollider2D = 68,
    CapsuleCollider2D = 70,
    SpringJoint2D = 231,
    HingeJoint2D = 233,
    PlatformEffector2D = 251,
    RelativeJoint2D = 254,
    TargetJoint2D = 257,
    // Lighting (runtime/render/lighting.h).
    Light = 108,
    RenderSettings = 104,
    LightmapSettings = 157,
    // Physics3D.
    Rigidbody = 54,
    MeshCollider = 64,
    BoxCollider = 65,
    ConstantForce = 75,
    PhysicsMaterial = 134,
    SphereCollider = 135,
    CapsuleCollider = 136,
    CharacterController = 143,
    CharacterJoint = 144,
    // Navigation.
    NavMeshAgent = 195,
    NavMeshObstacle = 208,
    // ParticleSystem (runtime/particles).
    ParticleSystem = 198,
    ParticleSystemRenderer = 199,
    // Native objects the spike creates without modelling (RenderTexture, AudioSource, ...).
    Placeholder = -1,
};

const char* class_id_name(ClassID id);

class Object;
class Component;
class Transform;
class RectTransform;
class Behaviour;
class Camera;
class MonoBehaviour;
class PlayableDirector;
class AnimationClip;
class RuntimeAnimatorController;
class Animator;
class Placeholder;
class GameObject;

Object* find_object(int32_t instance_id);
// Gives an object a new instance id (objects loaded from files get positive ones, like Unity's).
// Returns false without changing the object if another live object already owns instance_id.
bool set_instance_id(Object* o, int32_t instance_id);

// Treats a managed m_CachedPtr / _unity_self value as a native object. Returns null for
// zero and for pointers that are not live objects of ours.
Object* object_from_ptr(intptr_t ptr);

// Offset of Object::instance_id inside every native object.
int32_t instance_id_offset();

}  // namespace radical
