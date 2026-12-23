// UnityEngine.JsonUtility: ToJsonInternal / FromJsonInternal (Unity 6 _Injected and Unity 2020 direct).
//
// Serializes and deserializes Unity-serializable managed objects using IL2CPP field reflection:
// - Public instance fields and [SerializeField] private/protected instance fields (excluding
//   static, const/literal, readonly/initonly, and [NonSerialized] fields), bases first.
// - Primitives (bool, char, sbyte/byte, short/ushort, int/uint, long/ulong, float, double),
//   enums (underlying integer), strings (RFC 8259 escaping + \uXXXX surrogate pairs),
//   Unity built-in value types (Vector2/3/4, Quaternion, Color, Color32, Rect, Bounds,
//   Vector2Int, Vector3Int, RectInt, BoundsInt, LayerMask, Matrix4x4), UnityEngine.Object
//   references ({"instanceID":n}), nested [Serializable] classes/structs (depth-limited),
//   single-dimensional arrays T[], and System.Collections.Generic.List<T>.
// - Invokes ISerializationCallbackReceiver.OnBeforeSerialize / OnAfterDeserialize when present.
// - Strict RFC 8259 parsing validates the entire input before mutating objectToOverwrite; malformed
//   JSON logs a warning and returns null without modifying the target or causing UB.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bindings/marshal.h"
#include "core/log.h"
#include "core/math.h"
#include "core/mutex.h"
#include "core/object.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

constexpr int kMaxJsonDepth = 64;
constexpr int kMaxUnityDepth = 10;

// --- RFC 8259 JSON DOM & Parser -----------------------------------------------------------

struct JsonValue {
    enum class Kind : uint8_t { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool bval = false;
    std::string sval;  // String contents, or raw number lexeme for Number (preserves 64-bit ints)
    std::vector<JsonValue> arr;
    std::vector<std::pair<std::string, JsonValue>> obj;

    const JsonValue* find(std::string_view key) const {
        if (kind != Kind::Object) return nullptr;
        // Duplicate keys: last occurrence wins, matching standard JSON / RapidJSON overwrite semantics.
        for (size_t i = obj.size(); i-- > 0;) {
            if (obj[i].first == key) return &obj[i].second;
        }
        return nullptr;
    }

    bool to_double(double& out) const {
        if (kind == Kind::Number) {
            errno = 0;
            char* end = nullptr;
            const double v = std::strtod(sval.c_str(), &end);
            // Reject overflow (ERANGE with |v| > 1 / non-finite), allow harmless underflow to 0.0.
            if (!end || *end != '\0' || !std::isfinite(v) || (errno == ERANGE && std::fabs(v) > 1.0)) return false;
            out = v;
            return true;
        }
        if (kind == Kind::Bool) {
            out = bval ? 1.0 : 0.0;
            return true;
        }
        return false;
    }

    bool to_float(float& out) const {
        double d = 0.0;
        if (!to_double(d)) return false;
        if (std::fabs(d) > double(std::numeric_limits<float>::max())) return false;
        const float f = float(d);
        if (!std::isfinite(f)) return false;
        out = f;
        return true;
    }

    template <class T>
    bool to_signed(T& out) const {
        int64_t iv = 0;
        if (kind == Kind::Number) {
            const bool has_frac = sval.find('.') != std::string::npos || sval.find('e') != std::string::npos ||
                                  sval.find('E') != std::string::npos;
            if (!has_frac) {
                errno = 0;
                char* end = nullptr;
                const long long v = std::strtoll(sval.c_str(), &end, 10);
                if (errno == ERANGE || !end || *end != '\0') return false;
                iv = int64_t(v);
            } else {
                double d = 0.0;
                if (!to_double(d)) return false;
                // Strict upper bound 2^63 (double(INT64_MAX) rounds up to 2^63, which is UB to cast).
                if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) return false;
                iv = int64_t(d);
            }
        } else if (kind == Kind::Bool) {
            iv = bval ? 1 : 0;
        } else {
            return false;
        }
        if (iv < int64_t(std::numeric_limits<T>::min()) || iv > int64_t(std::numeric_limits<T>::max())) return false;
        out = T(iv);
        return true;
    }

    template <class T>
    bool to_unsigned(T& out) const {
        uint64_t uv = 0;
        if (kind == Kind::Number) {
            const bool has_frac = sval.find('.') != std::string::npos || sval.find('e') != std::string::npos ||
                                  sval.find('E') != std::string::npos;
            if (!has_frac) {
                if (!sval.empty() && sval[0] == '-') {
                    if (sval == "-0") {
                        uv = 0;
                    } else {
                        return false;
                    }
                } else {
                    errno = 0;
                    char* end = nullptr;
                    const unsigned long long v = std::strtoull(sval.c_str(), &end, 10);
                    if (errno == ERANGE || !end || *end != '\0') return false;
                    uv = uint64_t(v);
                }
            } else {
                double d = 0.0;
                if (!to_double(d)) return false;
                // Strict upper bound 2^64 (double(UINT64_MAX) rounds up to 2^64, which is UB to cast).
                if (d < 0.0 || d >= 18446744073709551616.0) return false;
                uv = uint64_t(d);
            }
        } else if (kind == Kind::Bool) {
            uv = bval ? 1u : 0u;
        } else {
            return false;
        }
        if (uv > uint64_t(std::numeric_limits<T>::max())) return false;
        out = T(uv);
        return true;
    }
};

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(char(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(char(0xC0u | (cp >> 6)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(char(0xE0u | (cp >> 12)));
        out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(char(0xF0u | (cp >> 18)));
        out.push_back(char(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(char(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view src) : s_(src) {}

    bool parse(JsonValue& root, std::string& err) {
        skip_ws();
        if (!parse_value(root, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            err = "unexpected trailing characters at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') pos_++;
            else break;
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            const char c = s_[pos_ + size_t(i)];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') d = uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = uint32_t(c - 'A' + 10);
            else return false;
            v = (v << 4) | d;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            err = "expected '\"' at offset " + std::to_string(pos_);
            return false;
        }
        pos_++;
        out.clear();
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20u) {
                err = "unescaped control character in string at offset " + std::to_string(pos_ - 1);
                return false;
            }
            if (c != '\\') {
                out.push_back(char(c));
                continue;
            }
            if (pos_ >= s_.size()) {
                err = "unterminated escape sequence in string";
                return false;
            }
            const char e = s_[pos_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) {
                        err = "invalid \\uXXXX escape at offset " + std::to_string(pos_);
                        return false;
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                            err = "unpaired high surrogate in string";
                            return false;
                        }
                        pos_ += 2;
                        uint32_t lo = 0;
                        if (!parse_hex4(lo) || lo < 0xDC00u || lo > 0xDFFFu) {
                            err = "invalid low surrogate in string";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        err = "unpaired low surrogate in string";
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    err = "invalid escape '\\" + std::string(1, e) + "' at offset " + std::to_string(pos_ - 1);
                    return false;
            }
        }
        err = "unterminated string literal";
        return false;
    }

    bool parse_number(JsonValue& out, std::string& err) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') pos_++;
        if (pos_ >= s_.size()) {
            err = "unexpected end of number";
            return false;
        }
        if (s_[pos_] == '0') {
            pos_++;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        } else {
            err = "invalid number at offset " + std::to_string(start);
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            pos_++;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "expected digit after '.' at offset " + std::to_string(pos_);
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            pos_++;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) pos_++;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "expected exponent digit at offset " + std::to_string(pos_);
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') pos_++;
        }
        out.kind = JsonValue::Kind::Number;
        out.sval.assign(s_.data() + start, pos_ - start);
        return true;
    }

    bool parse_array(JsonValue& out, int depth, std::string& err) {
        if (depth >= kMaxJsonDepth) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        pos_++;  // '['
        out.kind = JsonValue::Kind::Array;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            pos_++;
            return true;
        }
        for (;;) {
            skip_ws();
            JsonValue elem;
            if (!parse_value(elem, depth + 1, err)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated array";
                return false;
            }
            if (s_[pos_] == ']') {
                pos_++;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or ']' in array at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
        }
    }

    bool parse_object(JsonValue& out, int depth, std::string& err) {
        if (depth >= kMaxJsonDepth) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        pos_++;  // '{'
        out.kind = JsonValue::Kind::Object;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            pos_++;
            return true;
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                err = "expected ':' after key at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
            skip_ws();
            JsonValue val;
            if (!parse_value(val, depth + 1, err)) return false;
            out.obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated object";
                return false;
            }
            if (s_[pos_] == '}') {
                pos_++;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or '}' in object at offset " + std::to_string(pos_);
                return false;
            }
            pos_++;
        }
    }

    bool parse_value(JsonValue& out, int depth, std::string& err) {
        if (pos_ >= s_.size()) {
            err = "unexpected end of input";
            return false;
        }
        const char c = s_[pos_];
        if (c == '{') return parse_object(out, depth, err);
        if (c == '[') return parse_array(out, depth, err);
        if (c == '"') {
            out.kind = JsonValue::Kind::String;
            return parse_string(out.sval, err);
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
        if (s_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out.kind = JsonValue::Kind::Bool;
            out.bval = true;
            return true;
        }
        if (s_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out.kind = JsonValue::Kind::Bool;
            out.bval = false;
            return true;
        }
        if (s_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out.kind = JsonValue::Kind::Null;
            return true;
        }
        err = "unexpected character '" + std::string(1, c) + "' at offset " + std::to_string(pos_);
        return false;
    }

    std::string_view s_;
    size_t pos_ = 0;
};

// --- JSON Writer --------------------------------------------------------------------------

class JsonWriter {
public:
    explicit JsonWriter(bool pretty) : pretty_(pretty) {}

    std::string take() { return std::move(out_); }

    void write_null() { out_ += "null"; }
    void write_bool(bool v) { out_ += v ? "true" : "false"; }

    void write_i64(int64_t v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%lld", (long long)v);
        out_ += buf;
    }

    void write_u64(uint64_t v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%llu", (unsigned long long)v);
        out_ += buf;
    }

    void write_float(float v) {
        if (!std::isfinite(v)) {
            out_ += "0.0";
            return;
        }
        // Emit exact double representation (matching Unity's RapidJSON writer) so +/-FLT_MAX
        // never rounds above FLT_MAX and round-trips losslessly through FromJson.
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.17g", double(v));
        append_float_buf(buf);
    }

    void write_double(double v) {
        if (!std::isfinite(v)) {
            out_ += "0.0";
            return;
        }
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.17g", v);
        append_float_buf(buf);
    }

    void write_string(std::string_view s) {
        out_.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out_ += "\\\""; break;
                case '\\': out_ += "\\\\"; break;
                case '\b': out_ += "\\b"; break;
                case '\f': out_ += "\\f"; break;
                case '\n': out_ += "\\n"; break;
                case '\r': out_ += "\\r"; break;
                case '\t': out_ += "\\t"; break;
                default:
                    if (c < 0x20u) {
                        char esc[8];
                        std::snprintf(esc, sizeof esc, "\\u%04x", unsigned(c));
                        out_ += esc;
                    } else {
                        out_.push_back(char(c));
                    }
                    break;
            }
        }
        out_.push_back('"');
    }

    void begin_object() {
        out_.push_back('{');
        indent_++;
        first_stack_.push_back(true);
    }

    void write_key(std::string_view key) {
        if (!first_stack_.back()) out_.push_back(',');
        first_stack_.back() = false;
        if (pretty_) {
            out_.push_back('\n');
            write_indent();
        }
        write_string(key);
        out_ += pretty_ ? ": " : ":";
    }

    void end_object() {
        const bool empty = first_stack_.back();
        first_stack_.pop_back();
        indent_--;
        if (pretty_ && !empty) {
            out_.push_back('\n');
            write_indent();
        }
        out_.push_back('}');
    }

    void begin_array() {
        out_.push_back('[');
        indent_++;
        first_stack_.push_back(true);
    }

    void begin_array_elem() {
        if (!first_stack_.back()) out_.push_back(',');
        first_stack_.back() = false;
        if (pretty_) {
            out_.push_back('\n');
            write_indent();
        }
    }

    void end_array() {
        const bool empty = first_stack_.back();
        first_stack_.pop_back();
        indent_--;
        if (pretty_ && !empty) {
            out_.push_back('\n');
            write_indent();
        }
        out_.push_back(']');
    }

private:
    void write_indent() {
        for (int i = 0; i < indent_; i++) out_ += "    ";
    }

    void append_float_buf(char* buf) {
        bool has_dot_or_exp = false;
        for (char* p = buf; *p; p++) {
            if (*p == ',') *p = '.';
            if (*p == '.' || *p == 'e' || *p == 'E') has_dot_or_exp = true;
        }
        out_ += buf;
        if (!has_dot_or_exp) out_ += ".0";
    }

    bool pretty_ = false;
    int indent_ = 0;
    std::vector<bool> first_stack_;
    std::string out_;
};

// --- IL2CPP Reflection Helpers for Unity JsonUtility --------------------------------------

struct JsonReflection {
    platform::Mutex mutex;
    std::atomic<bool> resolved_domain{false};
    Il2CppClass* serialize_field = nullptr;
    Il2CppClass* scriptable_object = nullptr;
    Il2CppClass* mono_behaviour = nullptr;
    Il2CppClass* unity_object = nullptr;
    Il2CppClass* callback_receiver = nullptr;
    uint32_t object_header = uint32_t(2 * sizeof(void*));

    void refresh() {
        if (resolved_domain.load(std::memory_order_acquire)) return;
        std::lock_guard<platform::Mutex> lock(mutex);
        if (resolved_domain.load(std::memory_order_relaxed)) return;
        if (!il2cpp::il2cpp_domain_get || !il2cpp::il2cpp_domain_get()) return;
        serialize_field = managed::find_class("UnityEngine", "SerializeField");
        scriptable_object = managed::find_class("UnityEngine", "ScriptableObject");
        mono_behaviour = managed::find_class("UnityEngine", "MonoBehaviour");
        unity_object = managed::find_class("UnityEngine", "Object");
        callback_receiver = managed::find_class("UnityEngine", "ISerializationCallbackReceiver");
        if (Il2CppClass* obj = managed::find_class("System", "Object")) {
            const int32_t sz = il2cpp::il2cpp_class_instance_size(obj);
            if (sz > 0) object_header = uint32_t(sz);
        }
        resolved_domain.store(true, std::memory_order_release);
    }
};

JsonReflection& jref() {
    static auto* r = new JsonReflection();
    r->refresh();
    return *r;
}

bool safe_cstr_eq(const char* a, const char* b) { return a && b && std::strcmp(a, b) == 0; }

bool is_unity_engine_ns(Il2CppClass* k) {
    return k && safe_cstr_eq(il2cpp::il2cpp_class_get_namespace(k), "UnityEngine");
}

bool is_system_ns_non_serializable(Il2CppClass* k) {
    if (!k) return true;
    const char* ns = il2cpp::il2cpp_class_get_namespace(k);
    if (!ns) return false;
    return std::strcmp(ns, "System") == 0 || std::strncmp(ns, "System.", 7) == 0 ||
           std::strcmp(ns, "Microsoft") == 0 || std::strncmp(ns, "Microsoft.", 10) == 0;
}

bool is_list_class(Il2CppClass* k) {
    if (!k) return false;
    return safe_cstr_eq(il2cpp::il2cpp_class_get_namespace(k), "System.Collections.Generic") &&
           safe_cstr_eq(il2cpp::il2cpp_class_get_name(k), "List`1");
}

Il2CppClass* list_element_class(Il2CppClass* list_cls) {
    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(list_cls, "_items");
    if (!items) return nullptr;
    Il2CppClass* arr_cls = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items));
    return arr_cls ? il2cpp::il2cpp_class_get_element_class(arr_cls) : nullptr;
}

int element_stride(Il2CppClass* elem) {
    if (!elem) return 0;
    if (il2cpp::il2cpp_class_array_element_size) {
        int s = il2cpp::il2cpp_class_array_element_size(elem);
        if (s > 0) return s;
    }
    if (il2cpp::il2cpp_class_is_valuetype(elem)) {
        uint32_t align = 0;
        return il2cpp::il2cpp_class_value_size(elem, &align);
    }
    return int(sizeof(void*));
}

bool is_unity_object_class(Il2CppClass* k) {
    Il2CppClass* uobj = jref().unity_object ? jref().unity_object : managed::classes.object;
    return k && uobj && !il2cpp::il2cpp_class_is_valuetype(k) && managed::is_subclass(k, uobj);
}

enum class BuiltinStruct : uint8_t {
    None,
    Vector2,
    Vector3,
    Vector4,
    Quaternion,
    Color,
    Color32,
    Rect,
    Bounds,
    Vector2Int,
    Vector3Int,
    RectInt,
    BoundsInt,
    LayerMask,
    Matrix4x4,
};

BuiltinStruct classify_builtin_struct(Il2CppClass* k) {
    if (!k || !il2cpp::il2cpp_class_is_valuetype(k) || !is_unity_engine_ns(k)) return BuiltinStruct::None;
    const char* n = il2cpp::il2cpp_class_get_name(k);
    if (!n) return BuiltinStruct::None;
    uint32_t align = 0;
    const int32_t sz = il2cpp::il2cpp_class_value_size(k, &align);
    if (std::strcmp(n, "Vector2") == 0 && sz == 8) return BuiltinStruct::Vector2;
    if (std::strcmp(n, "Vector3") == 0 && sz == 12) return BuiltinStruct::Vector3;
    if (std::strcmp(n, "Vector4") == 0 && sz == 16) return BuiltinStruct::Vector4;
    if (std::strcmp(n, "Quaternion") == 0 && sz == 16) return BuiltinStruct::Quaternion;
    if (std::strcmp(n, "Color") == 0 && sz == 16) return BuiltinStruct::Color;
    if (std::strcmp(n, "Color32") == 0 && sz == 4) return BuiltinStruct::Color32;
    if (std::strcmp(n, "Rect") == 0 && sz == 16) return BuiltinStruct::Rect;
    if (std::strcmp(n, "Bounds") == 0 && sz == 24) return BuiltinStruct::Bounds;
    if (std::strcmp(n, "Vector2Int") == 0 && sz == 8) return BuiltinStruct::Vector2Int;
    if (std::strcmp(n, "Vector3Int") == 0 && sz == 12) return BuiltinStruct::Vector3Int;
    if (std::strcmp(n, "RectInt") == 0 && sz == 16) return BuiltinStruct::RectInt;
    if (std::strcmp(n, "BoundsInt") == 0 && sz == 24) return BuiltinStruct::BoundsInt;
    if (std::strcmp(n, "LayerMask") == 0 && sz == 4) return BuiltinStruct::LayerMask;
    if (std::strcmp(n, "Matrix4x4") == 0 && sz == 64) return BuiltinStruct::Matrix4x4;
    return BuiltinStruct::None;
}

bool is_primitive_type(int t) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN:
        case IL2CPP_TYPE_CHAR:
        case IL2CPP_TYPE_I1:
        case IL2CPP_TYPE_U1:
        case IL2CPP_TYPE_I2:
        case IL2CPP_TYPE_U2:
        case IL2CPP_TYPE_I4:
        case IL2CPP_TYPE_U4:
        case IL2CPP_TYPE_I8:
        case IL2CPP_TYPE_U8:
        case IL2CPP_TYPE_R4:
        case IL2CPP_TYPE_R8:
            return true;
        default:
            return false;
    }
}

bool is_serializable_class(Il2CppClass* k, bool as_element);

bool is_serializable_field_type(const Il2CppType* type, bool as_element) {
    if (!type) return false;
    const int t = il2cpp::il2cpp_type_get_type(type);
    if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING) return true;
    if (t == IL2CPP_TYPE_OBJECT || t == IL2CPP_TYPE_I || t == IL2CPP_TYPE_U || t == IL2CPP_TYPE_PTR ||
        t == IL2CPP_TYPE_FNPTR || t == IL2CPP_TYPE_VAR || t == IL2CPP_TYPE_MVAR || t == IL2CPP_TYPE_ARRAY)
        return false;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
    return is_serializable_class(k, as_element);
}

bool is_serializable_class(Il2CppClass* k, bool as_element) {
    if (!k) return false;
    const Il2CppType* type = il2cpp::il2cpp_class_get_type(k);
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t) || t == IL2CPP_TYPE_STRING) return true;
    if (il2cpp::il2cpp_class_is_valuetype(k) && il2cpp::il2cpp_class_is_enum(k)) return true;
    if (t == IL2CPP_TYPE_SZARRAY) {
        if (as_element) return false;
        return is_serializable_class(il2cpp::il2cpp_class_get_element_class(k), true);
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(k)) {
        if (as_element) return false;
        return is_serializable_class(list_element_class(k), true);
    }
    if (is_unity_object_class(k)) return true;
    if (classify_builtin_struct(k) != BuiltinStruct::None) return true;
    if (is_system_ns_non_serializable(k)) return false;
    const int flags = il2cpp::il2cpp_class_get_flags(k);
    if (!(flags & kTypeSerializable)) return false;
    if (flags & 0x20 /* TYPE_ATTRIBUTE_INTERFACE */) return false;
    if (!il2cpp::il2cpp_class_is_valuetype(k) && il2cpp::il2cpp_class_is_abstract(k)) return false;
    return true;
}

std::vector<FieldInfo*> collect_serializable_fields(Il2CppClass* klass) {
    std::vector<Il2CppClass*> chain;
    const JsonReflection& r = jref();
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (k == r.mono_behaviour || k == r.scriptable_object || k == r.unity_object) break;
        const char* ns = il2cpp::il2cpp_class_get_namespace(k);
        const char* n = il2cpp::il2cpp_class_get_name(k);
        if (safe_cstr_eq(ns, "System") && (safe_cstr_eq(n, "Object") || safe_cstr_eq(n, "ValueType"))) break;
        chain.push_back(k);
    }
    std::reverse(chain.begin(), chain.end());

    std::vector<FieldInfo*> out;
    for (Il2CppClass* k : chain) {
        void* iter = nullptr;
        while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
            const int flags = il2cpp::il2cpp_field_get_flags(f);
            if (flags & (kFieldStatic | kFieldLiteral | kFieldInitOnly | kFieldNotSerialized)) continue;
            const bool is_public = (flags & kFieldAccessMask) == kFieldPublic;
            const bool has_attr = r.serialize_field && il2cpp::il2cpp_field_has_attribute &&
                                  il2cpp::il2cpp_field_has_attribute(f, r.serialize_field);
            if (!is_public && !has_attr) continue;
            if (!is_serializable_field_type(il2cpp::il2cpp_field_get_type(f), false)) continue;
            out.push_back(f);
        }
    }
    return out;
}

void invoke_callback(Il2CppObject* obj, Il2CppClass* klass, const char* iface_name, const char* short_name) {
    if (!obj || !klass || !il2cpp::il2cpp_class_get_method_from_name || !il2cpp::il2cpp_runtime_invoke) return;
    Il2CppClass* cb = jref().callback_receiver;
    if (!cb || !managed::is_subclass(klass, cb)) return;
    const MethodInfo* m = nullptr;
    for (Il2CppClass* k = klass; k && !m; k = il2cpp::il2cpp_class_get_parent(k)) {
        m = il2cpp::il2cpp_class_get_method_from_name(k, iface_name, 0);
        if (!m) m = il2cpp::il2cpp_class_get_method_from_name(k, short_name, 0);
    }
    if (m) managed::invoke(m, obj, nullptr, short_name);
}

Il2CppObject* construct_instance(Il2CppClass* klass) {
    if (!klass || !il2cpp::il2cpp_object_new) return nullptr;
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    if (!il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_get_method_from_name &&
        il2cpp::il2cpp_runtime_invoke) {
        if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0)) {
            if (!il2cpp::radical_method_invokable || il2cpp::radical_method_invokable(ctor)) {
                managed::invoke(ctor, obj, nullptr, "JsonUtility..ctor");
            }
        }
    }
    return obj;
}

// --- Serialization (Managed -> JSON) ------------------------------------------------------

void write_primitive(JsonWriter& w, int t, const uint8_t* slot) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN: w.write_bool(slot[0] != 0); return;
        case IL2CPP_TYPE_CHAR: {
            uint16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I1: {
            int8_t v = 0;
            std::memcpy(&v, slot, 1);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U1: {
            uint8_t v = 0;
            std::memcpy(&v, slot, 1);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I2: {
            int16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U2: {
            uint16_t v = 0;
            std::memcpy(&v, slot, 2);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I4: {
            int32_t v = 0;
            std::memcpy(&v, slot, 4);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U4: {
            uint32_t v = 0;
            std::memcpy(&v, slot, 4);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_I8: {
            int64_t v = 0;
            std::memcpy(&v, slot, 8);
            w.write_i64(v);
            return;
        }
        case IL2CPP_TYPE_U8: {
            uint64_t v = 0;
            std::memcpy(&v, slot, 8);
            w.write_u64(v);
            return;
        }
        case IL2CPP_TYPE_R4: {
            float v = 0.0f;
            std::memcpy(&v, slot, 4);
            w.write_float(v);
            return;
        }
        case IL2CPP_TYPE_R8: {
            double v = 0.0;
            std::memcpy(&v, slot, 8);
            w.write_double(v);
            return;
        }
        default: w.write_null(); return;
    }
}

void write_builtin_struct(JsonWriter& w, BuiltinStruct bs, const uint8_t* slot) {
    auto write_vec3 = [&](const Vector3& v) {
        w.begin_object();
        w.write_key("x"); w.write_float(v.x);
        w.write_key("y"); w.write_float(v.y);
        w.write_key("z"); w.write_float(v.z);
        w.end_object();
    };
    auto write_vec3i = [&](const int32_t v[3]) {
        w.begin_object();
        w.write_key("x"); w.write_i64(v[0]);
        w.write_key("y"); w.write_i64(v[1]);
        w.write_key("z"); w.write_i64(v[2]);
        w.end_object();
    };
    switch (bs) {
        case BuiltinStruct::Vector2: {
            Vector2 v{};
            std::memcpy(&v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_float(v.x);
            w.write_key("y"); w.write_float(v.y);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector3: {
            Vector3 v{};
            std::memcpy(&v, slot, sizeof v);
            write_vec3(v);
            return;
        }
        case BuiltinStruct::Vector4:
        case BuiltinStruct::Quaternion: {
            Vector4 v{};
            std::memcpy(&v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_float(v.x);
            w.write_key("y"); w.write_float(v.y);
            w.write_key("z"); w.write_float(v.z);
            w.write_key("w"); w.write_float(v.w);
            w.end_object();
            return;
        }
        case BuiltinStruct::Color: {
            Color c{};
            std::memcpy(&c, slot, sizeof c);
            w.begin_object();
            w.write_key("r"); w.write_float(c.r);
            w.write_key("g"); w.write_float(c.g);
            w.write_key("b"); w.write_float(c.b);
            w.write_key("a"); w.write_float(c.a);
            w.end_object();
            return;
        }
        case BuiltinStruct::Color32: {
            w.begin_object();
            w.write_key("r"); w.write_u64(slot[0]);
            w.write_key("g"); w.write_u64(slot[1]);
            w.write_key("b"); w.write_u64(slot[2]);
            w.write_key("a"); w.write_u64(slot[3]);
            w.end_object();
            return;
        }
        case BuiltinStruct::Rect: {
            Rect r{};
            std::memcpy(&r, slot, sizeof r);
            w.begin_object();
            w.write_key("x"); w.write_float(r.x);
            w.write_key("y"); w.write_float(r.y);
            w.write_key("width"); w.write_float(r.width);
            w.write_key("height"); w.write_float(r.height);
            w.end_object();
            return;
        }
        case BuiltinStruct::Bounds: {
            bindings::Bounds b{};
            std::memcpy(&b, slot, sizeof b);
            w.begin_object();
            w.write_key("m_Center"); write_vec3(b.center);
            w.write_key("m_Extent"); write_vec3(b.extents);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector2Int: {
            int32_t v[2]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_i64(v[0]);
            w.write_key("y"); w.write_i64(v[1]);
            w.end_object();
            return;
        }
        case BuiltinStruct::Vector3Int: {
            int32_t v[3]{};
            std::memcpy(v, slot, sizeof v);
            write_vec3i(v);
            return;
        }
        case BuiltinStruct::RectInt: {
            int32_t v[4]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("x"); w.write_i64(v[0]);
            w.write_key("y"); w.write_i64(v[1]);
            w.write_key("width"); w.write_i64(v[2]);
            w.write_key("height"); w.write_i64(v[3]);
            w.end_object();
            return;
        }
        case BuiltinStruct::BoundsInt: {
            int32_t v[6]{};
            std::memcpy(v, slot, sizeof v);
            w.begin_object();
            w.write_key("m_Position"); write_vec3i(v);
            w.write_key("m_Size"); write_vec3i(v + 3);
            w.end_object();
            return;
        }
        case BuiltinStruct::LayerMask: {
            int32_t bits = 0;
            std::memcpy(&bits, slot, 4);
            w.begin_object();
            w.write_key("m_Bits"); w.write_i64(bits);
            w.end_object();
            return;
        }
        case BuiltinStruct::Matrix4x4: {
            float m[16]{};
            std::memcpy(m, slot, sizeof m);
            w.begin_object();
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    char key[4] = {'e', char('0' + r), char('0' + c), '\0'};
                    w.write_key(key);
                    w.write_float(m[c * 4 + r]);
                }
            }
            w.end_object();
            return;
        }
        case BuiltinStruct::None:
            return;
    }
}

void write_object_fields(JsonWriter& w, Il2CppClass* klass, const uint8_t* base, int depth);
void write_value(JsonWriter& w, const Il2CppType* type, Il2CppClass* klass, const uint8_t* slot, int depth);

void write_sequence(JsonWriter& w, Il2CppClass* elem_cls, Il2CppArray* arr, size_t count, int depth) {
    w.begin_array();
    if (arr && count > 0 && elem_cls) {
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        const int stride = element_stride(elem_cls);
        const Il2CppType* elem_type = il2cpp::il2cpp_class_get_type(elem_cls);
        if (data && stride > 0) {
            for (size_t i = 0; i < count; i++) {
                w.begin_array_elem();
                write_value(w, elem_type, elem_cls, data + i * size_t(stride), depth);
            }
        }
    }
    w.end_array();
}

void write_value(JsonWriter& w, const Il2CppType* type, Il2CppClass* klass, const uint8_t* slot, int depth) {
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t)) {
        write_primitive(w, t, slot);
        return;
    }
    if (t == IL2CPP_TYPE_STRING) {
        Il2CppString* str = nullptr;
        std::memcpy(&str, slot, sizeof str);
        w.write_string(str ? managed::to_utf8(str) : std::string());
        return;
    }
    if (!klass && type) klass = il2cpp::il2cpp_class_from_type(type);
    if (!klass) {
        w.write_null();
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_enum(klass)) {
        const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype ? il2cpp::il2cpp_class_enum_basetype(klass) : nullptr;
        write_primitive(w, bt ? il2cpp::il2cpp_type_get_type(bt) : IL2CPP_TYPE_I4, slot);
        return;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        Il2CppArray* arr = nullptr;
        std::memcpy(&arr, slot, sizeof arr);
        const size_t n = arr ? size_t(il2cpp::il2cpp_array_length(arr)) : 0u;
        write_sequence(w, il2cpp::il2cpp_class_get_element_class(klass), arr, n, depth);
        return;
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(klass)) {
        Il2CppObject* list = nullptr;
        std::memcpy(&list, slot, sizeof list);
        Il2CppArray* items = nullptr;
        int32_t size = 0;
        if (list) {
            if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(klass, "_items"))
                std::memcpy(&items, reinterpret_cast<const uint8_t*>(list) + il2cpp::il2cpp_field_get_offset(fi),
                            sizeof items);
            if (FieldInfo* fs = il2cpp::il2cpp_class_get_field_from_name(klass, "_size"))
                std::memcpy(&size, reinterpret_cast<const uint8_t*>(list) + il2cpp::il2cpp_field_get_offset(fs),
                            sizeof size);
        }
        const size_t cap = items ? size_t(il2cpp::il2cpp_array_length(items)) : 0u;
        const size_t n = (size > 0 && size_t(size) <= cap) ? size_t(size) : (size > 0 ? cap : 0u);
        write_sequence(w, list_element_class(klass), items, n, depth);
        return;
    }
    if (is_unity_object_class(klass)) {
        Il2CppObject* ref = nullptr;
        std::memcpy(&ref, slot, sizeof ref);
        int32_t id = 0;
        if (ref) {
            if (Object* o = object_from_ptr(managed::cached_ptr(ref))) id = o->instance_id;
        }
        w.begin_object();
        w.write_key("instanceID");
        w.write_i64(id);
        w.end_object();
        return;
    }
    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        write_builtin_struct(w, bs, slot);
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass)) {
        if (depth >= kMaxUnityDepth) {
            w.begin_object();
            w.end_object();
            return;
        }
        write_object_fields(w, klass, slot - jref().object_header, depth + 1);
        return;
    }
    // Nested [Serializable] reference type.
    if (depth >= kMaxUnityDepth) {
        w.begin_object();
        w.end_object();
        return;
    }
    Il2CppObject* nested = nullptr;
    std::memcpy(&nested, slot, sizeof nested);
    if (!nested) {
        // Unity emits an empty/default object for null serializable class fields rather than "null".
        w.begin_object();
        w.end_object();
        return;
    }
    Il2CppClass* actual = il2cpp::il2cpp_object_get_class(nested);
    Il2CppClass* use_cls = actual ? actual : klass;
    invoke_callback(nested, use_cls, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize",
                    "OnBeforeSerialize");
    write_object_fields(w, use_cls, reinterpret_cast<const uint8_t*>(nested), depth + 1);
}

void write_object_fields(JsonWriter& w, Il2CppClass* klass, const uint8_t* base, int depth) {
    w.begin_object();
    const std::vector<FieldInfo*> fields = collect_serializable_fields(klass);
    for (FieldInfo* f : fields) {
        const char* name = il2cpp::il2cpp_field_get_name(f);
        if (!name) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        const size_t off = il2cpp::il2cpp_field_get_offset(f);
        w.write_key(name);
        write_value(w, ft, nullptr, base + off, depth);
    }
    w.end_object();
}

// --- Deserialization (JSON -> Managed) ----------------------------------------------------

void read_primitive(const JsonValue& jv, int t, uint8_t* slot) {
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN: {
            if (jv.kind == JsonValue::Kind::Bool) {
                slot[0] = jv.bval ? 1 : 0;
            } else if (jv.kind == JsonValue::Kind::Number) {
                double d = 0.0;
                if (jv.to_double(d)) slot[0] = (d != 0.0) ? 1 : 0;
            }
            return;
        }
        case IL2CPP_TYPE_CHAR: {
            uint16_t v = 0;
            if (jv.to_unsigned(v)) {
                std::memcpy(slot, &v, 2);
            } else if (jv.kind == JsonValue::Kind::String && !jv.sval.empty()) {
                std::u16string u16 = managed::utf8_to_utf16(jv.sval);
                if (!u16.empty()) {
                    v = uint16_t(u16[0]);
                    std::memcpy(slot, &v, 2);
                }
            }
            return;
        }
        case IL2CPP_TYPE_I1: {
            int8_t v = 0;
            if (jv.to_signed(v)) std::memcpy(slot, &v, 1);
            return;
        }
        case IL2CPP_TYPE_U1: {
            uint8_t v = 0;
            if (jv.to_unsigned(v)) std::memcpy(slot, &v, 1);
            return;
        }
        case IL2CPP_TYPE_I2: {
            int16_t v = 0;
            if (jv.to_signed(v)) std::memcpy(slot, &v, 2);
            return;
        }
        case IL2CPP_TYPE_U2: {
            uint16_t v = 0;
            if (jv.to_unsigned(v)) std::memcpy(slot, &v, 2);
            return;
        }
        case IL2CPP_TYPE_I4: {
            int32_t v = 0;
            if (jv.to_signed(v)) std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_U4: {
            uint32_t v = 0;
            if (jv.to_unsigned(v)) std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_I8: {
            int64_t v = 0;
            if (jv.to_signed(v)) std::memcpy(slot, &v, 8);
            return;
        }
        case IL2CPP_TYPE_U8: {
            uint64_t v = 0;
            if (jv.to_unsigned(v)) std::memcpy(slot, &v, 8);
            return;
        }
        case IL2CPP_TYPE_R4: {
            float v = 0.0f;
            if (jv.to_float(v)) std::memcpy(slot, &v, 4);
            return;
        }
        case IL2CPP_TYPE_R8: {
            double d = 0.0;
            if (jv.to_double(d)) std::memcpy(slot, &d, 8);
            return;
        }
        default:
            return;
    }
}

void read_f32_field(const JsonValue& obj, std::string_view k1, std::string_view k2, float& dst) {
    const JsonValue* v = obj.find(k1);
    if (!v && !k2.empty()) v = obj.find(k2);
    float f = 0.0f;
    if (v && v->to_float(f)) dst = f;
}

void read_i32_field(const JsonValue& obj, std::string_view k1, std::string_view k2, int32_t& dst) {
    const JsonValue* v = obj.find(k1);
    if (!v && !k2.empty()) v = obj.find(k2);
    int32_t iv = 0;
    if (v && v->to_signed(iv)) dst = iv;
}

void read_u8_field(const JsonValue& obj, std::string_view k, uint8_t& dst) {
    const JsonValue* v = obj.find(k);
    uint8_t uv = 0;
    if (v && v->to_unsigned(uv)) dst = uv;
}

void read_builtin_struct(const JsonValue& jv, BuiltinStruct bs, uint8_t* slot) {
    if (jv.kind != JsonValue::Kind::Object) return;
    auto read_vec3 = [&](const JsonValue& o, Vector3& v) {
        if (o.kind != JsonValue::Kind::Object) return;
        read_f32_field(o, "x", "", v.x);
        read_f32_field(o, "y", "", v.y);
        read_f32_field(o, "z", "", v.z);
    };
    auto read_vec3i = [&](const JsonValue& o, int32_t v[3]) {
        if (o.kind != JsonValue::Kind::Object) return;
        read_i32_field(o, "x", "m_X", v[0]);
        read_i32_field(o, "y", "m_Y", v[1]);
        read_i32_field(o, "z", "m_Z", v[2]);
    };
    switch (bs) {
        case BuiltinStruct::Vector2: {
            Vector2 v{};
            std::memcpy(&v, slot, sizeof v);
            read_f32_field(jv, "x", "", v.x);
            read_f32_field(jv, "y", "", v.y);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector3: {
            Vector3 v{};
            std::memcpy(&v, slot, sizeof v);
            read_vec3(jv, v);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector4:
        case BuiltinStruct::Quaternion: {
            Vector4 v{};
            std::memcpy(&v, slot, sizeof v);
            read_f32_field(jv, "x", "", v.x);
            read_f32_field(jv, "y", "", v.y);
            read_f32_field(jv, "z", "", v.z);
            read_f32_field(jv, "w", "", v.w);
            std::memcpy(slot, &v, sizeof v);
            return;
        }
        case BuiltinStruct::Color: {
            Color c{};
            std::memcpy(&c, slot, sizeof c);
            read_f32_field(jv, "r", "", c.r);
            read_f32_field(jv, "g", "", c.g);
            read_f32_field(jv, "b", "", c.b);
            read_f32_field(jv, "a", "", c.a);
            std::memcpy(slot, &c, sizeof c);
            return;
        }
        case BuiltinStruct::Color32: {
            read_u8_field(jv, "r", slot[0]);
            read_u8_field(jv, "g", slot[1]);
            read_u8_field(jv, "b", slot[2]);
            read_u8_field(jv, "a", slot[3]);
            return;
        }
        case BuiltinStruct::Rect: {
            Rect r{};
            std::memcpy(&r, slot, sizeof r);
            read_f32_field(jv, "x", "m_XMin", r.x);
            read_f32_field(jv, "y", "m_YMin", r.y);
            read_f32_field(jv, "width", "m_Width", r.width);
            read_f32_field(jv, "height", "m_Height", r.height);
            std::memcpy(slot, &r, sizeof r);
            return;
        }
        case BuiltinStruct::Bounds: {
            bindings::Bounds b{};
            std::memcpy(&b, slot, sizeof b);
            if (const JsonValue* c = jv.find("m_Center"); c) read_vec3(*c, b.center);
            else if (const JsonValue* c2 = jv.find("center"); c2) read_vec3(*c2, b.center);
            if (const JsonValue* e = jv.find("m_Extent"); e) read_vec3(*e, b.extents);
            else if (const JsonValue* e2 = jv.find("extents"); e2) read_vec3(*e2, b.extents);
            std::memcpy(slot, &b, sizeof b);
            return;
        }
        case BuiltinStruct::Vector2Int: {
            int32_t v[2]{};
            std::memcpy(v, slot, sizeof v);
            read_i32_field(jv, "x", "m_X", v[0]);
            read_i32_field(jv, "y", "m_Y", v[1]);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::Vector3Int: {
            int32_t v[3]{};
            std::memcpy(v, slot, sizeof v);
            read_vec3i(jv, v);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::RectInt: {
            int32_t v[4]{};
            std::memcpy(v, slot, sizeof v);
            read_i32_field(jv, "x", "m_XMin", v[0]);
            read_i32_field(jv, "y", "m_YMin", v[1]);
            read_i32_field(jv, "width", "m_Width", v[2]);
            read_i32_field(jv, "height", "m_Height", v[3]);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::BoundsInt: {
            int32_t v[6]{};
            std::memcpy(v, slot, sizeof v);
            if (const JsonValue* p = jv.find("m_Position"); p) read_vec3i(*p, v);
            else if (const JsonValue* p2 = jv.find("position"); p2) read_vec3i(*p2, v);
            if (const JsonValue* s = jv.find("m_Size"); s) read_vec3i(*s, v + 3);
            else if (const JsonValue* s2 = jv.find("size"); s2) read_vec3i(*s2, v + 3);
            std::memcpy(slot, v, sizeof v);
            return;
        }
        case BuiltinStruct::LayerMask: {
            int32_t bits = 0;
            std::memcpy(&bits, slot, 4);
            read_i32_field(jv, "m_Bits", "m_Mask", bits);
            if (const JsonValue* val = jv.find("value"); val) {
                int32_t iv = 0;
                if (val->to_signed(iv)) bits = iv;
            }
            std::memcpy(slot, &bits, 4);
            return;
        }
        case BuiltinStruct::Matrix4x4: {
            float m[16]{};
            std::memcpy(m, slot, sizeof m);
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    char ke[4] = {'e', char('0' + r), char('0' + c), '\0'};
                    char km[4] = {'m', char('0' + r), char('0' + c), '\0'};
                    read_f32_field(jv, ke, km, m[c * 4 + r]);
                }
            }
            std::memcpy(slot, m, sizeof m);
            return;
        }
        case BuiltinStruct::None:
            return;
    }
}

void read_object_fields(const JsonValue& jv, Il2CppClass* klass, uint8_t* base, Il2CppObject* holder, int depth);
void read_value(const JsonValue& jv, const Il2CppType* type, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder,
                int depth);

Il2CppArray* read_array_elements(const JsonValue& jv, Il2CppClass* elem_cls, int depth) {
    if (!elem_cls || !il2cpp::il2cpp_array_new) return nullptr;
    const size_t n = (jv.kind == JsonValue::Kind::Array) ? jv.arr.size() : 0u;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem_cls, n);
    if (!arr || n == 0) return arr;
    auto* data = static_cast<uint8_t*>(managed::array_data(arr));
    const int stride = element_stride(elem_cls);
    const Il2CppType* elem_type = il2cpp::il2cpp_class_get_type(elem_cls);
    if (data && stride > 0) {
        auto* holder = reinterpret_cast<Il2CppObject*>(arr);
        for (size_t i = 0; i < n; i++) {
            read_value(jv.arr[i], elem_type, elem_cls, data + i * size_t(stride), holder, depth);
        }
    }
    return arr;
}

void read_value(const JsonValue& jv, const Il2CppType* type, Il2CppClass* klass, uint8_t* slot, Il2CppObject* holder,
                int depth) {
    const int t = type ? il2cpp::il2cpp_type_get_type(type) : IL2CPP_TYPE_CLASS;
    if (is_primitive_type(t)) {
        read_primitive(jv, t, slot);
        return;
    }
    if (t == IL2CPP_TYPE_STRING) {
        if (jv.kind == JsonValue::Kind::String) {
            Il2CppString* s = il2cpp::il2cpp_string_new_len(jv.sval.data(), uint32_t(jv.sval.size()));
            managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(s));
        } else if (jv.kind == JsonValue::Kind::Null) {
            Il2CppString* s = il2cpp::il2cpp_string_new_len("", 0);
            managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(s));
        }
        return;
    }
    if (!klass && type) klass = il2cpp::il2cpp_class_from_type(type);
    if (!klass) return;

    if (il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_enum(klass)) {
        const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype ? il2cpp::il2cpp_class_enum_basetype(klass) : nullptr;
        read_primitive(jv, bt ? il2cpp::il2cpp_type_get_type(bt) : IL2CPP_TYPE_I4, slot);
        return;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        if (jv.kind != JsonValue::Kind::Array && jv.kind != JsonValue::Kind::Null) return;
        Il2CppArray* arr = read_array_elements(jv, il2cpp::il2cpp_class_get_element_class(klass), depth);
        managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(arr));
        return;
    }
    if (t == IL2CPP_TYPE_GENERICINST && is_list_class(klass)) {
        if (jv.kind != JsonValue::Kind::Array && jv.kind != JsonValue::Kind::Null) return;
        Il2CppClass* elem_cls = list_element_class(klass);
        if (!elem_cls) return;
        Il2CppObject* list = nullptr;
        std::memcpy(&list, slot, sizeof list);
        if (!list) {
            list = construct_instance(klass);
            if (!list) return;
        }
        Il2CppArray* arr = read_array_elements(jv, elem_cls, depth);
        const int32_t count = (jv.kind == JsonValue::Kind::Array) ? int32_t(jv.arr.size()) : 0;
        auto* lb = reinterpret_cast<uint8_t*>(list);
        if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(klass, "_items")) {
            managed::store_ref(list, lb + il2cpp::il2cpp_field_get_offset(fi), reinterpret_cast<Il2CppObject*>(arr));
        }
        if (FieldInfo* fs = il2cpp::il2cpp_class_get_field_from_name(klass, "_size")) {
            std::memcpy(lb + il2cpp::il2cpp_field_get_offset(fs), &count, sizeof count);
        }
        if (FieldInfo* fv = il2cpp::il2cpp_class_get_field_from_name(klass, "_version")) {
            int32_t ver = 0;
            const size_t off = il2cpp::il2cpp_field_get_offset(fv);
            std::memcpy(&ver, lb + off, sizeof ver);
            ver++;
            std::memcpy(lb + off, &ver, sizeof ver);
        }
        managed::store_ref(holder, slot, list);
        return;
    }
    if (is_unity_object_class(klass)) {
        Il2CppObject* resolved = nullptr;
        if (jv.kind == JsonValue::Kind::Object) {
            int32_t id = 0;
            read_i32_field(jv, "instanceID", "", id);
            if (id != 0) {
                if (Object* o = find_object(id)) {
                    Il2CppObject* w = managed::wrapper_of(o);
                    if (w) {
                        Il2CppClass* wk = il2cpp::il2cpp_object_get_class(w);
                        if (!wk || wk == klass || managed::is_subclass(wk, klass)) resolved = w;
                    }
                }
            }
        }
        managed::store_ref(holder, slot, resolved);
        return;
    }
    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        read_builtin_struct(jv, bs, slot);
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(klass)) {
        if (jv.kind != JsonValue::Kind::Object || depth >= kMaxUnityDepth) return;
        read_object_fields(jv, klass, slot - jref().object_header, holder, depth + 1);
        return;
    }
    // Nested [Serializable] reference type.
    if (depth >= kMaxUnityDepth) return;
    if (jv.kind == JsonValue::Kind::Null) {
        managed::store_ref(holder, slot, nullptr);
        return;
    }
    if (jv.kind != JsonValue::Kind::Object) return;
    Il2CppObject* nested = nullptr;
    std::memcpy(&nested, slot, sizeof nested);
    if (!nested) {
        nested = construct_instance(klass);
        if (!nested) return;
        managed::store_ref(holder, slot, nested);
    }
    Il2CppClass* actual = il2cpp::il2cpp_object_get_class(nested);
    Il2CppClass* use_cls = actual ? actual : klass;
    read_object_fields(jv, use_cls, reinterpret_cast<uint8_t*>(nested), nested, depth + 1);
    invoke_callback(nested, use_cls, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
                    "OnAfterDeserialize");
}

void read_object_fields(const JsonValue& jv, Il2CppClass* klass, uint8_t* base, Il2CppObject* holder, int depth) {
    if (jv.kind != JsonValue::Kind::Object) return;
    const std::vector<FieldInfo*> fields = collect_serializable_fields(klass);
    for (FieldInfo* f : fields) {
        const char* name = il2cpp::il2cpp_field_get_name(f);
        if (!name) continue;
        const JsonValue* fv = jv.find(name);
        if (!fv) continue;
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        const size_t off = il2cpp::il2cpp_field_get_offset(f);
        read_value(*fv, ft, nullptr, base + off, holder, depth);
    }
}

// --- Core ToJson / FromJson Entrypoints ---------------------------------------------------

std::string to_json_utf8(Il2CppObject* obj, bool pretty_print) {
    if (!obj) return {};
    Il2CppClass* klass = il2cpp::il2cpp_object_get_class(obj);
    if (!klass) return {};
    JsonWriter w(pretty_print);
    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        write_builtin_struct(w, bs, reinterpret_cast<const uint8_t*>(obj) + jref().object_header);
        return w.take();
    }
    invoke_callback(obj, klass, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize", "OnBeforeSerialize");
    write_object_fields(w, klass, reinterpret_cast<const uint8_t*>(obj), 0);
    return w.take();
}

Il2CppObject* from_json_utf8(std::string_view json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type) {
    // Trim check: empty / whitespace-only JSON is a no-op for overwrite and null for new object.
    size_t non_ws = 0;
    while (non_ws < json.size() &&
           (json[non_ws] == ' ' || json[non_ws] == '\t' || json[non_ws] == '\r' || json[non_ws] == '\n'))
        non_ws++;
    if (non_ws == json.size()) return object_to_overwrite;

    JsonValue root;
    std::string err;
    JsonParser parser(json);
    if (!parser.parse(root, err)) {
        RWARN("json", "JsonUtility.FromJson: %s", err.c_str());
        return nullptr;
    }
    if (root.kind != JsonValue::Kind::Object) {
        RWARN("json", "JsonUtility.FromJson: root JSON value must be an object");
        return nullptr;
    }

    Il2CppClass* klass = nullptr;
    if (object_to_overwrite) {
        klass = il2cpp::il2cpp_object_get_class(object_to_overwrite);
    }
    if (!klass && type) {
        klass = il2cpp::il2cpp_class_from_system_type(type);
    }
    if (!klass) return nullptr;

    Il2CppObject* target = object_to_overwrite;
    if (!target) {
        const int flags = il2cpp::il2cpp_class_get_flags(klass);
        if ((flags & 0x20 /* interface */) ||
            (!il2cpp::il2cpp_class_is_valuetype(klass) && il2cpp::il2cpp_class_is_abstract(klass))) {
            RWARN("json", "JsonUtility.FromJson: cannot instantiate abstract/interface type %s",
                  managed::class_full_name(klass).c_str());
            return nullptr;
        }
        target = construct_instance(klass);
        if (!target) return nullptr;
    }

    if (const BuiltinStruct bs = classify_builtin_struct(klass); bs != BuiltinStruct::None) {
        read_builtin_struct(root, bs, reinterpret_cast<uint8_t*>(target) + jref().object_header);
        return target;
    }
    read_object_fields(root, klass, reinterpret_cast<uint8_t*>(target), target, 0);
    invoke_callback(target, klass, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
                    "OnAfterDeserialize");
    return target;
}

}  // namespace

// --- Unity 6 _Injected icalls -------------------------------------------------------------

RADICAL_ICALL("UnityEngine.JsonUtility::ToJsonInternal_Injected(System.Object,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, json_utility_to_json_injected, (Il2CppObject* obj, bool pretty_print, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, to_json_utf8(obj, pretty_print));
}

RADICAL_ICALL("UnityEngine.JsonUtility::FromJsonInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,System.Type)",
              Il2CppObject*, json_utility_from_json_injected,
              (ManagedSpanWrapper* json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type)) {
    const std::string utf8 = managed::to_utf8(json);
    return from_json_utf8(utf8, object_to_overwrite, type);
}

// --- Unity 2020/2021/2022 direct icalls ---------------------------------------------------

RADICAL_ICALL("UnityEngine.JsonUtility::ToJsonInternal(System.Object,System.Boolean)", Il2CppString*,
              json_utility_to_json_direct, (Il2CppObject* obj, bool pretty_print)) {
    const std::string utf8 = to_json_utf8(obj, pretty_print);
    return il2cpp::il2cpp_string_new_len(utf8.data(), uint32_t(utf8.size()));
}

RADICAL_ICALL("UnityEngine.JsonUtility::FromJsonInternal(System.String,System.Object,System.Type)", Il2CppObject*,
              json_utility_from_json_direct,
              (Il2CppString* json, Il2CppObject* object_to_overwrite, Il2CppReflectionType* type)) {
    const std::string utf8 = managed::to_utf8(json);
    return from_json_utf8(utf8, object_to_overwrite, type);
}
