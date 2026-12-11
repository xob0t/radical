// ObjectHandle and ObjectRef: an object in a SerializedFile, as the asset database resolves it (serialize/asset_db.h).
// Headers that only pass or keep them include this one instead of the whole asset database.
#pragma once

#include <cstdint>

#include "serialize/serialized_file.h"

namespace radical::serialize {

struct ObjectHandle {
    SerializedFile* file = nullptr;
    const ObjectInfo* info = nullptr;
    explicit operator bool() const { return file && info; }
    int64_t path_id() const { return info->path_id; }
    int32_t class_id() const { return file->object_class_id(*info); }
    uint64_t offset() const { return file->object_offset(*info); }
    uint32_t size() const { return file->object_size(*info); }
};

// Stable reference to an object in a SerializedFile that stays valid after release_object_table().
// Callers resolve it back to an ObjectHandle via ensure_object_table() + AssetDatabase::find().
struct ObjectRef {
    SerializedFile* file = nullptr;
    int64_t path_id = 0;
    explicit operator bool() const { return file != nullptr; }
    static ObjectRef from(ObjectHandle h) {
        return h ? ObjectRef{h.file, h.info->path_id} : ObjectRef{};
    }
};

}  // namespace radical::serialize
