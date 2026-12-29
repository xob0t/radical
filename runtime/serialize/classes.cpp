#include "serialize/classes.h"

#include <cstddef>

namespace radical::serialize::unity {

namespace {

#define RF(T, path, kind, member) RADICAL_SER_FIELD(T, path, kind, member)
#define RF_OPT(T, path, kind, member) RADICAL_SER_FIELD_OPT(T, path, kind, member)
#define RF_STRUCT(T, path, member, Sub) RADICAL_SER_STRUCT(T, path, member, &Sub::kFields)
#define RF_ARRAY(T, path, member, ops) RADICAL_SER_ARRAY(T, path, member, &ops)
#define TABLE(T, name, fields) \
    const FieldTable T::kFields = {name, fields, static_cast<uint32_t>(sizeof(fields) / sizeof(fields[0]))}

// Element tables for arrays whose element is the node itself.
const Field kStringElemFields[] = {{"", FieldKind::String, 0}};
const FieldTable kStringElem = {"string", kStringElemFields, 1};
const Field kPPtrElemFields[] = {{"", FieldKind::Struct, 0, &PPtr::kFields}};
const FieldTable kPPtrElem = {"PPtr", kPPtrElemFields, 1};
// GameObject.m_Component elements are ComponentPair { PPtr<Component> component }.
const Field kComponentPairFields[] = {{"component", FieldKind::Struct, 0, &PPtr::kFields}};
const FieldTable kComponentPair = {"ComponentPair", kComponentPairFields, 1};

const ArrayOps kPPtrVec = {&kPPtrElem, vec_resize<std::vector<PPtr>>, vec_at<std::vector<PPtr>>};
const ArrayOps kComponentVec = {&kComponentPair, vec_resize<std::vector<PPtr>>, vec_at<std::vector<PPtr>>};
const ArrayOps kStringVec = {&kStringElem, vec_resize<std::vector<std::string>>, vec_at<std::vector<std::string>>};

}  // namespace

const Field kPPtrFields[] = {RF(PPtr, "m_FileID", I32, file_id), RF(PPtr, "m_PathID", I64, path_id)};
TABLE(PPtr, "PPtr", kPPtrFields);

const Field kVector2Fields[] = {RF(Vector2, "x", F32, x), RF(Vector2, "y", F32, y)};
TABLE(Vector2, "Vector2f", kVector2Fields);
const Field kVector3Fields[] = {RF(Vector3, "x", F32, x), RF(Vector3, "y", F32, y), RF(Vector3, "z", F32, z)};
TABLE(Vector3, "Vector3f", kVector3Fields);
const Field kQuaternionFields[] = {RF(Quaternion, "x", F32, x), RF(Quaternion, "y", F32, y),
                                   RF(Quaternion, "z", F32, z), RF(Quaternion, "w", F32, w)};
TABLE(Quaternion, "Quaternionf", kQuaternionFields);
const Field kColorFields[] = {RF(Color, "r", F32, r), RF(Color, "g", F32, g), RF(Color, "b", F32, b),
                              RF(Color, "a", F32, a)};
TABLE(Color, "ColorRGBA", kColorFields);
const Field kRectFields[] = {RF(Rect, "x", F32, x), RF(Rect, "y", F32, y), RF(Rect, "width", F32, width),
                             RF(Rect, "height", F32, height)};
TABLE(Rect, "Rectf", kRectFields);

const Field kStreamRefFields[] = {
    RF(StreamRef, "path|m_Source", String, path),
    RF(StreamRef, "offset|m_Offset", U64, offset),
    RF(StreamRef, "size|m_Size", U64, size),
};
TABLE(StreamRef, "StreamingInfo", kStreamRefFields);

const Field kGameObjectFields[] = {
    RF_ARRAY(GameObject, "m_Component", components, kComponentVec),
    RF(GameObject, "m_Layer", U32, layer),
    RF(GameObject, "m_Name", String, name),
    RF(GameObject, "m_Tag", U16, tag),
    RF(GameObject, "m_IsActive", Bool, active),
};
TABLE(GameObject, "GameObject", kGameObjectFields);

const Field kTransformFields[] = {
    RF_STRUCT(Transform, "m_GameObject", game_object, PPtr),
    RF_STRUCT(Transform, "m_LocalRotation", local_rotation, Quaternion),
    RF_STRUCT(Transform, "m_LocalPosition", local_position, Vector3),
    RF_STRUCT(Transform, "m_LocalScale", local_scale, Vector3),
    RF_ARRAY(Transform, "m_Children", children, kPPtrVec),
    RF_STRUCT(Transform, "m_Father", father, PPtr),
};
TABLE(Transform, "Transform", kTransformFields);

const Field kRectTransformFields[] = {
    RF_STRUCT(RectTransform, "m_GameObject", game_object, PPtr),
    RF_STRUCT(RectTransform, "m_LocalRotation", local_rotation, Quaternion),
    RF_STRUCT(RectTransform, "m_LocalPosition", local_position, Vector3),
    RF_STRUCT(RectTransform, "m_LocalScale", local_scale, Vector3),
    RF_ARRAY(RectTransform, "m_Children", children, kPPtrVec),
    RF_STRUCT(RectTransform, "m_Father", father, PPtr),
    RF_STRUCT(RectTransform, "m_AnchorMin", anchor_min, Vector2),
    RF_STRUCT(RectTransform, "m_AnchorMax", anchor_max, Vector2),
    RF_STRUCT(RectTransform, "m_AnchoredPosition", anchored_position, Vector2),
    RF_STRUCT(RectTransform, "m_SizeDelta", size_delta, Vector2),
    RF_STRUCT(RectTransform, "m_Pivot", pivot, Vector2),
};
TABLE(RectTransform, "RectTransform", kRectTransformFields);

const Field kDirectorBindingFields[] = {
    RF_STRUCT(PlayableDirector::Binding, "key", key, PPtr),
    RF_STRUCT(PlayableDirector::Binding, "value", value, PPtr),
};
TABLE(PlayableDirector::Binding, "PlayableDirector binding", kDirectorBindingFields);
namespace {
const ArrayOps kDirectorBindingVec = {&PlayableDirector::Binding::kFields,
                                      vec_resize<std::vector<PlayableDirector::Binding>>,
                                      vec_at<std::vector<PlayableDirector::Binding>>};
}
const Field kDirectorExposedFields[] = {
    RF(PlayableDirector::ExposedReference, "first", String, name),
    RF_STRUCT(PlayableDirector::ExposedReference, "second", value, PPtr),
};
TABLE(PlayableDirector::ExposedReference, "PlayableDirector exposed reference", kDirectorExposedFields);

const ArrayOps kDirectorExposedVec = {&PlayableDirector::ExposedReference::kFields,
                                      vec_resize<std::vector<PlayableDirector::ExposedReference>>,
                                      vec_at<std::vector<PlayableDirector::ExposedReference>>};

const Field kDirectorExposedTableFields[] = {
    RF_ARRAY(PlayableDirector::ExposedReferenceTable, "m_References", references, kDirectorExposedVec),
};
TABLE(PlayableDirector::ExposedReferenceTable, "PlayableDirector exposed references", kDirectorExposedTableFields);

const Field kPlayableDirectorFields[] = {
    RF_STRUCT(PlayableDirector, "m_GameObject", game_object, PPtr),
    RF(PlayableDirector, "m_Enabled", Bool, enabled),
    RF_STRUCT(PlayableDirector, "m_PlayableAsset", playable_asset, PPtr),
    RF_OPT(PlayableDirector, "m_InitialState", I32, initial_state),
    RF_OPT(PlayableDirector, "m_WrapMode", I32, wrap_mode),
    RF_OPT(PlayableDirector, "m_DirectorUpdateMode", I32, update_mode),
    RF_OPT(PlayableDirector, "m_InitialTime", F64, initial_time),
    RF_ARRAY(PlayableDirector, "m_SceneBindings", scene_bindings, kDirectorBindingVec),
    Field{"m_ExposedReferences", FieldKind::Struct, static_cast<uint32_t>(offsetof(PlayableDirector, exposed_references)),
          &PlayableDirector::ExposedReferenceTable::kFields, nullptr, true},
};
TABLE(PlayableDirector, "PlayableDirector", kPlayableDirectorFields);

const Field kCameraFields[] = {
    RF_STRUCT(Camera, "m_GameObject", game_object, PPtr),
    RF(Camera, "m_Enabled", Bool, enabled),
    RF(Camera, "m_ClearFlags", U32, clear_flags),
    RF_STRUCT(Camera, "m_BackGroundColor", background_color, Color),
    RF_STRUCT(Camera, "m_NormalizedViewPortRect", viewport_rect, Rect),
    RF(Camera, "near clip plane", F32, near_clip),
    RF(Camera, "far clip plane", F32, far_clip),
    RF(Camera, "field of view", F32, field_of_view),
    RF(Camera, "orthographic", Bool, orthographic),
    RF(Camera, "orthographic size", F32, orthographic_size),
    RF(Camera, "m_Depth", F32, depth),
    RF(Camera, "m_CullingMask.m_Bits", U32, culling_mask),
    RF_STRUCT(Camera, "m_TargetTexture", target_texture, PPtr),
    RF_OPT(Camera, "m_TargetDisplay", I32, target_display),
    RF_OPT(Camera, "m_HDR", Bool, allow_hdr),
    RF_OPT(Camera, "m_RenderingPath", I32, rendering_path),
};
TABLE(Camera, "Camera", kCameraFields);

const Field kMonoBehaviourFields[] = {
    RF_STRUCT(MonoBehaviour, "m_GameObject", game_object, PPtr),
    RF(MonoBehaviour, "m_Enabled", Bool, enabled),
    RF_STRUCT(MonoBehaviour, "m_Script", script, PPtr),
    RF(MonoBehaviour, "m_Name", String, name),
};
TABLE(MonoBehaviour, "MonoBehaviour", kMonoBehaviourFields);

const Field kMonoScriptFields[] = {
    RF(MonoScript, "m_Name", String, name),
    RF_OPT(MonoScript, "m_ExecutionOrder", I32, execution_order),
    RF(MonoScript, "m_ClassName", String, class_name),
    RF(MonoScript, "m_Namespace", String, name_space),
    RF(MonoScript, "m_AssemblyName", String, assembly_name),
};
TABLE(MonoScript, "MonoScript", kMonoScriptFields);

const Field kTextAssetFields[] = {
    RF(TextAsset, "m_Name", String, name),
    RF(TextAsset, "m_Script", String, bytes),
};
TABLE(TextAsset, "TextAsset", kTextAssetFields);

const Field kTexture2DFields[] = {
    RF(Texture2D, "m_Name", String, name),
    RF(Texture2D, "m_Width", I32, width),
    RF(Texture2D, "m_Height", I32, height),
    RF(Texture2D, "m_CompleteImageSize", U32, complete_image_size),
    RF(Texture2D, "m_TextureFormat", I32, texture_format),
    RF(Texture2D, "m_MipCount", I32, mip_count),
    RF(Texture2D, "m_IsReadable", Bool, is_readable),
    RF_OPT(Texture2D, "m_ImageCount", I32, image_count),
    RF_OPT(Texture2D, "m_TextureDimension", I32, texture_dimension),
    RF(Texture2D, "m_TextureSettings.m_FilterMode", I32, filter_mode),
    RF(Texture2D, "m_TextureSettings.m_Aniso", I32, aniso),
    RF(Texture2D, "m_TextureSettings.m_MipBias", F32, mip_bias),
    RF(Texture2D, "m_TextureSettings.m_WrapU|m_TextureSettings.m_WrapMode", I32, wrap_u),
    RF_OPT(Texture2D, "m_TextureSettings.m_WrapV|m_TextureSettings.m_WrapMode", I32, wrap_v),
    RF_OPT(Texture2D, "m_TextureSettings.m_WrapW", I32, wrap_w),
    RF_OPT(Texture2D, "m_ColorSpace", I32, color_space),
    RF(Texture2D, "image data", BlobRef, image_data),
    RF_STRUCT(Texture2D, "m_StreamData", stream_data, StreamRef),
};
TABLE(Texture2D, "Texture2D", kTexture2DFields);
TABLE(Cubemap, "Cubemap", kTexture2DFields);

const Field kShaderFields[] = {
    RF(Shader, "m_ParsedForm.m_Name|m_Name", String, name),
};
TABLE(Shader, "Shader", kShaderFields);

const Field kTexEnvFields[] = {
    RF_STRUCT(TexEnv, "m_Texture", texture, PPtr),
    RF_STRUCT(TexEnv, "m_Scale", scale, Vector2),
    RF_STRUCT(TexEnv, "m_Offset", offset, Vector2),
};
TABLE(TexEnv, "UnityTexEnv", kTexEnvFields);

const Field kTexPropFields[] = {RF(Material::TexProp, "first", String, name),
                                RF_STRUCT(Material::TexProp, "second", value, TexEnv)};
TABLE(Material::TexProp, "TexEnv pair", kTexPropFields);
const Field kIntPropFields[] = {RF(Material::IntProp, "first", String, name), RF(Material::IntProp, "second", I32, value)};
TABLE(Material::IntProp, "int pair", kIntPropFields);
const Field kFloatPropFields[] = {RF(Material::FloatProp, "first", String, name),
                                  RF(Material::FloatProp, "second", F32, value)};
TABLE(Material::FloatProp, "float pair", kFloatPropFields);
const Field kColorPropFields[] = {RF(Material::ColorProp, "first", String, name),
                                  RF_STRUCT(Material::ColorProp, "second", value, Color)};
TABLE(Material::ColorProp, "color pair", kColorPropFields);

namespace {
const ArrayOps kTexPropVec = {&Material::TexProp::kFields, vec_resize<std::vector<Material::TexProp>>,
                              vec_at<std::vector<Material::TexProp>>};
const ArrayOps kIntPropVec = {&Material::IntProp::kFields, vec_resize<std::vector<Material::IntProp>>,
                              vec_at<std::vector<Material::IntProp>>};
const ArrayOps kFloatPropVec = {&Material::FloatProp::kFields, vec_resize<std::vector<Material::FloatProp>>,
                                vec_at<std::vector<Material::FloatProp>>};
const ArrayOps kColorPropVec = {&Material::ColorProp::kFields, vec_resize<std::vector<Material::ColorProp>>,
                                vec_at<std::vector<Material::ColorProp>>};
}  // namespace

const Field kMaterialFields[] = {
    RF(Material, "m_Name", String, name),
    RF_STRUCT(Material, "m_Shader", shader, PPtr),
    Field{"m_ValidKeywords", FieldKind::Array, static_cast<uint32_t>(offsetof(Material, valid_keywords)), nullptr,
          &kStringVec, true},
    RF_OPT(Material, "m_ShaderKeywords", String, shader_keywords),
    RF(Material, "m_CustomRenderQueue", I32, custom_render_queue),
    RF_ARRAY(Material, "m_SavedProperties.m_TexEnvs", tex_envs, kTexPropVec),
    Field{"m_SavedProperties.m_Ints", FieldKind::Array, static_cast<uint32_t>(offsetof(Material, ints)), nullptr,
          &kIntPropVec, true},
    RF_ARRAY(Material, "m_SavedProperties.m_Floats", floats, kFloatPropVec),
    RF_ARRAY(Material, "m_SavedProperties.m_Colors", colors, kColorPropVec),
};
TABLE(Material, "Material", kMaterialFields);

const Field kMeshFields[] = {RF(Mesh, "m_Name", String, name)};
TABLE(Mesh, "Mesh", kMeshFields);

const Field kAudioClipFields[] = {
    RF(AudioClip, "m_Name", String, name),
    RF(AudioClip, "m_LoadType", I32, load_type),
    RF(AudioClip, "m_Channels", I32, channels),
    RF(AudioClip, "m_Frequency", I32, frequency),
    RF(AudioClip, "m_BitsPerSample", I32, bits_per_sample),
    RF(AudioClip, "m_Length", F32, length),
    RF(AudioClip, "m_PreloadAudioData", Bool, preload_audio_data),
    RF(AudioClip, "m_LoadInBackground", Bool, load_in_background),
    RF_STRUCT(AudioClip, "m_Resource", resource, StreamRef),
    RF(AudioClip, "m_CompressionFormat", I32, compression_format),
};
TABLE(AudioClip, "AudioClip", kAudioClipFields);

const Field kPlayerSettingsFields[] = {
    RF(PlayerSettings, "companyName", String, company_name),
    RF(PlayerSettings, "productName", String, product_name),
    RF(PlayerSettings, "defaultScreenWidth", I32, default_screen_width),
    RF(PlayerSettings, "defaultScreenHeight", I32, default_screen_height),
};
TABLE(PlayerSettings, "PlayerSettings", kPlayerSettingsFields);

const Field kTimeManagerFields[] = {
    RF_OPT(TimeManager, "Fixed Timestep.m_Count", I64, fixed_count),
    RF_OPT(TimeManager, "Fixed Timestep.m_Rate.m_Numerator", U32, fixed_rate_numerator),
    RF_OPT(TimeManager, "Fixed Timestep.m_Rate.m_Denominator", U32, fixed_rate_denominator),
    RF_OPT(TimeManager, "Fixed Timestep", F32, fixed_timestep_float),
    RF(TimeManager, "Maximum Allowed Timestep", F32, maximum_timestep),
    RF(TimeManager, "m_TimeScale", F32, time_scale),
    RF_OPT(TimeManager, "Maximum Particle Timestep", F32, maximum_particle_timestep),
};
TABLE(TimeManager, "TimeManager", kTimeManagerFields);

double TimeManager::fixed_timestep() const {
    // RationalTime: m_Count ticks at m_Rate = numerator / denominator ticks per second.
    if (fixed_rate_numerator != 0)
        return static_cast<double>(fixed_count) * fixed_rate_denominator / fixed_rate_numerator;
    return fixed_timestep_float;
}

const Field kQualityLevelFields[] = {
    RF(QualitySettings::Level, "name", String, name),
    RF(QualitySettings::Level, "vSyncCount", I32, vsync_count),
    RF_OPT(QualitySettings::Level, "pixelLightCount", I32, pixel_light_count),
    RF_OPT(QualitySettings::Level, "shadowDistance", F32, shadow_distance),
    RF_OPT(QualitySettings::Level, "anisotropicTextures", I32, anisotropic_textures),
    RF_OPT(QualitySettings::Level, "shadowCascades", I32, cascades.count),
    RF_OPT(QualitySettings::Level, "shadowProjection", I32, cascades.projection),
    RF_OPT(QualitySettings::Level, "shadowResolution", I32, cascades.resolution),
    RF_OPT(QualitySettings::Level, "shadowCascade2Split", F32, cascades.split2),
    RF_OPT(QualitySettings::Level, "shadowCascade4Split.x", F32, cascades.split4.x),
    RF_OPT(QualitySettings::Level, "shadowCascade4Split.y", F32, cascades.split4.y),
    RF_OPT(QualitySettings::Level, "shadowCascade4Split.z", F32, cascades.split4.z),
};
TABLE(QualitySettings::Level, "QualitySetting", kQualityLevelFields);
namespace {
const ArrayOps kQualityLevelVec = {&QualitySettings::Level::kFields, vec_resize<std::vector<QualitySettings::Level>>,
                                   vec_at<std::vector<QualitySettings::Level>>};
}
const Field kQualitySettingsFields[] = {
    RF(QualitySettings, "m_CurrentQuality", I32, current_quality),
    RF_ARRAY(QualitySettings, "m_QualitySettings", levels, kQualityLevelVec),
};
TABLE(QualitySettings, "QualitySettings", kQualitySettingsFields);

int32_t QualitySettings::current_vsync() const {
    if (current_quality >= 0 && static_cast<size_t>(current_quality) < levels.size())
        return levels[static_cast<size_t>(current_quality)].vsync_count;
    return 1;
}

const Field kInputAxisFields[] = {
    RF(InputAxis, "m_Name", String, name),
    RF(InputAxis, "descriptiveName", String, descriptive_name),
    RF(InputAxis, "descriptiveNegativeName", String, descriptive_negative_name),
    RF(InputAxis, "negativeButton", String, negative_button),
    RF(InputAxis, "positiveButton", String, positive_button),
    RF(InputAxis, "altNegativeButton", String, alt_negative_button),
    RF(InputAxis, "altPositiveButton", String, alt_positive_button),
    RF(InputAxis, "gravity", F32, gravity),
    RF(InputAxis, "dead", F32, dead),
    RF(InputAxis, "sensitivity", F32, sensitivity),
    RF(InputAxis, "snap", Bool, snap),
    RF(InputAxis, "invert", Bool, invert),
    RF(InputAxis, "type", I32, type),
    RF(InputAxis, "axis", I32, axis),
    RF(InputAxis, "joyNum", I32, joy_num),
};
TABLE(InputAxis, "InputAxis", kInputAxisFields);
namespace {
const ArrayOps kInputAxisVec = {&InputAxis::kFields, vec_resize<std::vector<InputAxis>>, vec_at<std::vector<InputAxis>>};
}
const Field kInputManagerFields[] = {RF_ARRAY(InputManager, "m_Axes", axes, kInputAxisVec)};
TABLE(InputManager, "InputManager", kInputManagerFields);

const Field kBuildSettingsFields[] = {
    RF_ARRAY(BuildSettings, "scenes|levels", scenes, kStringVec),
    RF_OPT(BuildSettings, "m_Version", String, version),
};
TABLE(BuildSettings, "BuildSettings", kBuildSettingsFields);

const Field kResourceEntryFields[] = {
    RF(ResourceManager::Entry, "first", String, path),
    RF_STRUCT(ResourceManager::Entry, "second", object, PPtr),
};
TABLE(ResourceManager::Entry, "ResourceManager pair", kResourceEntryFields);
namespace {
const ArrayOps kResourceEntryVec = {&ResourceManager::Entry::kFields, vec_resize<std::vector<ResourceManager::Entry>>,
                                    vec_at<std::vector<ResourceManager::Entry>>};
}
const Field kResourceManagerFields[] = {RF_ARRAY(ResourceManager, "m_Container", container, kResourceEntryVec)};
TABLE(ResourceManager, "ResourceManager", kResourceManagerFields);

const Field kAssetBundleAssetInfoFields[] = {
    RF_OPT(AssetBundle::AssetInfo, "preloadIndex", I32, preload_index),
    RF_OPT(AssetBundle::AssetInfo, "preloadSize", I32, preload_size),
    RF_STRUCT(AssetBundle::AssetInfo, "asset", asset, PPtr),
};
TABLE(AssetBundle::AssetInfo, "AssetInfo", kAssetBundleAssetInfoFields);

const Field kAssetBundleContainerEntryFields[] = {
    RF(AssetBundle::ContainerEntry, "first", String, path),
    RF_STRUCT(AssetBundle::ContainerEntry, "second", info, AssetBundle::AssetInfo),
};
TABLE(AssetBundle::ContainerEntry, "AssetBundle container pair", kAssetBundleContainerEntryFields);

const Field kAssetBundleSceneHashEntryFields[] = {
    RF(AssetBundle::SceneHashEntry, "first", String, path),
    RF(AssetBundle::SceneHashEntry, "second", String, hash),
};
TABLE(AssetBundle::SceneHashEntry, "AssetBundle scene hash pair", kAssetBundleSceneHashEntryFields);

namespace {
const ArrayOps kAssetBundleContainerVec = {&AssetBundle::ContainerEntry::kFields,
                                           vec_resize<std::vector<AssetBundle::ContainerEntry>>,
                                           vec_at<std::vector<AssetBundle::ContainerEntry>>};
const ArrayOps kAssetBundleSceneHashVec = {&AssetBundle::SceneHashEntry::kFields,
                                           vec_resize<std::vector<AssetBundle::SceneHashEntry>>,
                                           vec_at<std::vector<AssetBundle::SceneHashEntry>>};
}  // namespace

const Field kAssetBundleFields[] = {
    RF_OPT(AssetBundle, "m_Name", String, name),
    Field{"m_PreloadTable", FieldKind::Array, static_cast<uint32_t>(offsetof(AssetBundle, preload_table)), nullptr,
          &kPPtrVec, true},
    Field{"m_Container", FieldKind::Array, static_cast<uint32_t>(offsetof(AssetBundle, container)), nullptr,
          &kAssetBundleContainerVec, true},
    Field{"m_MainAsset", FieldKind::Struct, static_cast<uint32_t>(offsetof(AssetBundle, main_asset)),
          &AssetBundle::AssetInfo::kFields, nullptr, true},
    RF_OPT(AssetBundle, "m_AssetBundleName", String, asset_bundle_name),
    Field{"m_Dependencies", FieldKind::Array, static_cast<uint32_t>(offsetof(AssetBundle, dependencies)), nullptr,
          &kStringVec, true},
    RF_OPT(AssetBundle, "m_IsStreamedSceneAssetBundle", Bool, is_streamed_scene),
    Field{"m_SceneHashes", FieldKind::Array, static_cast<uint32_t>(offsetof(AssetBundle, scene_hashes)), nullptr,
          &kAssetBundleSceneHashVec, true},
};
TABLE(AssetBundle, "AssetBundle", kAssetBundleFields);

const char* bound_class_name(int32_t class_id) {
    switch (class_id) {
    case GameObject::kClassId: return "GameObject";
    case Transform::kClassId: return "Transform";
    case RectTransform::kClassId: return "RectTransform";
    case PlayableDirector::kClassId: return "PlayableDirector";
    case Camera::kClassId: return "Camera";
    case MonoBehaviour::kClassId: return "MonoBehaviour";
    case MonoScript::kClassId: return "MonoScript";
    case TextAsset::kClassId: return "TextAsset";
    case Texture2D::kClassId: return "Texture2D";
    case Cubemap::kClassId: return "Cubemap";
    case Shader::kClassId: return "Shader";
    case Material::kClassId: return "Material";
    case Mesh::kClassId: return "Mesh";
    case AudioClip::kClassId: return "AudioClip";
    case PlayerSettings::kClassId: return "PlayerSettings";
    case TimeManager::kClassId: return "TimeManager";
    case QualitySettings::kClassId: return "QualitySettings";
    case InputManager::kClassId: return "InputManager";
    case BuildSettings::kClassId: return "BuildSettings";
    case ResourceManager::kClassId: return "ResourceManager";
    case AssetBundle::kClassId: return "AssetBundle";
    default: return nullptr;
    }
}

}  // namespace radical::serialize::unity
