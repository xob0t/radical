// Deferred, uncached reads of objects whose scene index may have been released.
#pragma once

#include "serialize/object_handle.h"

namespace radical::serialize {

class AssetDatabase;

// Store only self-contained rows. Keep the identity of the original source so a
// replaced ObjectRef can never read an unrelated object at the saved offset.
class DeferredSourceInfo {
public:
    void remember(ObjectHandle h);

private:
    friend class ScopedSourceRead;
    const SerializedFile* file_ = nullptr;
    ObjectInfo info_;
};

// The handle borrows the saved row or the file's table for the scope of this read.
// Use only with load/load_into. get() retains object table pointers as cache keys.
class ScopedSourceRead {
public:
    ScopedSourceRead(AssetDatabase& db, ObjectRef source, const DeferredSourceInfo& saved);
    ~ScopedSourceRead();
    ScopedSourceRead(const ScopedSourceRead&) = delete;
    ScopedSourceRead& operator=(const ScopedSourceRead&) = delete;

    ObjectHandle handle;

private:
    AssetDatabase& db_;
    SerializedFile* release_ = nullptr;
};

}  // namespace radical::serialize
