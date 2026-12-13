#pragma once

#include <cabbird/sdk/cpp.hpp>
#include <cabbird/sdk/il2cpp.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace gather_egg::rt {

using Object = CabbirdIl2CppObjectV1;
using ClassInfo = CabbirdIl2CppClassV1;
using MethodInfo = CabbirdMethodInfoV1;
using FieldInfo = CabbirdFieldInfoV1;
using TypeInfo = CabbirdIl2CppTypeV1;

struct Vec3 {
    float x{};
    float y{};
    float z{};
};
static_assert(sizeof(Vec3) == 12);

inline void Require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

inline std::string Canonical(std::string_view name) {
    std::string result(name);
    for (char& ch : result) {
        if (ch == '+' || ch == '/') ch = '.';
    }
    return result;
}

template <class T>
constexpr std::string_view ScalarName() {
    if constexpr (std::is_same_v<T, bool>) return "System.Boolean";
    else if constexpr (std::is_same_v<T, std::int8_t>) return "System.SByte";
    else if constexpr (std::is_same_v<T, std::uint8_t>) return "System.Byte";
    else if constexpr (std::is_same_v<T, std::int16_t>) return "System.Int16";
    else if constexpr (std::is_same_v<T, std::uint16_t>) return "System.UInt16";
    else if constexpr (std::is_same_v<T, std::int32_t>) return "System.Int32";
    else if constexpr (std::is_same_v<T, std::uint32_t>) return "System.UInt32";
    else if constexpr (std::is_same_v<T, std::int64_t>) return "System.Int64";
    else if constexpr (std::is_same_v<T, std::uint64_t>) return "System.UInt64";
    else if constexpr (std::is_same_v<T, float>) return "System.Single";
    else if constexpr (std::is_same_v<T, double>) return "System.Double";
    else return {};
}

struct FieldShape {
    ClassInfo* owner{};
    std::string name;
    std::size_t size{};
    bool reference{};
    bool is_static{};
};

// Runtime-owned metadata cache only. Never stores managed object pointers.
struct Cache {
    std::map<std::string, ClassInfo*, std::less<>> classes;
    std::map<std::tuple<ClassInfo*, std::string, std::string, std::vector<std::string>, bool>, const MethodInfo*> methods;
    std::map<std::tuple<ClassInfo*, std::string, std::string, bool>, FieldInfo*> fields;
    std::map<FieldInfo*, FieldShape> field_shapes;

    void Clear() {
        classes.clear();
        methods.clear();
        fields.clear();
        field_shapes.clear();
    }
};

// Borrowed strictly inside a single synchronous Game-domain with_runtime_v2 callback.
class Runtime final {
public:
    explicit Runtime(const CabbirdIl2CppApiV2& api, Cache* cache = nullptr)
        : api_(api), cache_(cache ? *cache : local_cache_) {
        Require(api.struct_size >= sizeof(api) && api.api_version == 2u &&
                    api.v1.struct_size >= sizeof(api.v1) && api.v1.api_version == 1u,
                "IL2CPP API v2 is unavailable");
        const auto& v = api.v1;
        Require(v.il2cpp_domain_get && v.il2cpp_domain_get_assemblies && v.il2cpp_assembly_get_image &&
                    v.il2cpp_class_from_name && v.il2cpp_class_get_parent && v.il2cpp_class_get_type &&
                    v.il2cpp_class_get_field_from_name && v.il2cpp_class_is_assignable_from &&
                    v.il2cpp_field_get_type && v.il2cpp_field_get_value && v.il2cpp_field_static_get_value &&
                    v.il2cpp_field_get_flags && v.il2cpp_class_get_methods && v.il2cpp_method_get_name &&
                    v.il2cpp_method_get_param && v.il2cpp_method_get_param_count &&
                    v.il2cpp_method_get_return_type && v.il2cpp_method_get_flags && v.il2cpp_type_get_name &&
                    v.il2cpp_type_get_object && v.il2cpp_object_get_class && v.il2cpp_runtime_invoke &&
                    v.il2cpp_object_unbox && v.il2cpp_gchandle_new && v.il2cpp_gchandle_get_target &&
                    v.il2cpp_gchandle_free && v.il2cpp_free && api.il2cpp_object_new &&
                    api.il2cpp_field_set_value && api.il2cpp_array_new && api.il2cpp_class_is_valuetype &&
                    api.il2cpp_class_is_enum && api.il2cpp_class_value_size && api.il2cpp_class_instance_size &&
                    api.il2cpp_class_from_type && api.il2cpp_field_get_offset && api.il2cpp_method_get_class &&
                    api.il2cpp_type_is_byref && api.il2cpp_object_get_virtual_method,
                "IL2CPP API v2 function table is incomplete");
    }

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    ~Runtime() {
        for (auto handle : owned_) {
            api_.v1.il2cpp_gchandle_free(handle);
        }
    }

    [[nodiscard]] const CabbirdIl2CppApiV2& Api() const noexcept { return api_; }
    [[nodiscard]] cabbird::sdk::il2cpp::Context View() const { return cabbird::sdk::il2cpp::Context(api_.v1); }

    [[nodiscard]] std::string TypeName(const TypeInfo* type) const { return View().TypeName(type); }
    [[nodiscard]] std::string TypeName(Object* object) const {
        return object ? TypeName(api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(object)))
                      : std::string{};
    }

    [[nodiscard]] std::optional<std::string> ReadString(Object* object) const {
        if (!object || TypeName(object) != "System.String") return std::nullopt;
        return View().ReadString(object);
    }

    [[nodiscard]] ClassInfo* ClassOf(Object* object) const {
        return object ? api_.v1.il2cpp_object_get_class(object) : nullptr;
    }

    [[nodiscard]] bool Is(Object* object, ClassInfo* type) const {
        return object && type &&
               api_.v1.il2cpp_class_is_assignable_from(type, api_.v1.il2cpp_object_get_class(object));
    }

    Object* Keep(Object* object) {
        if (!object) return nullptr;
        const auto handle = api_.v1.il2cpp_gchandle_new(object, false);
        Require(handle != nullptr, "Managed GC handle allocation failed");
        try {
            owned_.push_back(handle);
        } catch (...) {
            api_.v1.il2cpp_gchandle_free(handle);
            throw;
        }
        return object;
    }

    ClassInfo* TryClass(std::string_view full) {
        const auto key = Canonical(full);
        if (auto found = cache_.classes.find(key); found != cache_.classes.end()) return found->second;
        std::size_t count{};
        auto* domain = api_.v1.il2cpp_domain_get();
        if (!domain) return nullptr;
        const auto** assemblies = api_.v1.il2cpp_domain_get_assemblies(domain, &count);
        if (!assemblies || count > 4096u) return nullptr;

        const auto dot = full.rfind('.');
        const std::string ns(dot == full.npos ? "" : full.substr(0, dot));
        const std::string name(full.substr(dot == full.npos ? 0 : dot + 1));

        ClassInfo* selected{};
        for (std::size_t i{}; i < count; ++i) {
            const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
            if (!image) continue;
            auto* candidate = api_.v1.il2cpp_class_from_name(image, ns.c_str(), name.c_str());
            if (!candidate) continue;
            if (Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
            Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
            selected = candidate;
        }
        if (!selected && api_.il2cpp_image_get_class_count && api_.il2cpp_image_get_class) {
            for (std::size_t i{}; i < count; ++i) {
                const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
                if (!image) continue;
                const auto classes = api_.il2cpp_image_get_class_count(image);
                if (classes > 1000000u) continue;
                for (std::size_t j{}; j < classes; ++j) {
                    auto* candidate = api_.il2cpp_image_get_class(image, j);
                    if (!candidate) continue;
                    if (Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
                    Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
                    selected = candidate;
                }
            }
        }
        if (selected) cache_.classes.emplace(key, selected);
        return selected;
    }

    ClassInfo* Class(std::string_view full) {
        auto* cls = TryClass(full);
        Require(cls != nullptr, "Managed type unavailable: " + Canonical(full));
        return cls;
    }

    bool Matches(const TypeInfo* type, std::string_view expected) const {
        if (!type) return false;
        if (expected == "@ref" || expected == "@value" || expected == "@enum32") {
            if (api_.il2cpp_type_is_byref(type)) return false;
            auto* cls = api_.il2cpp_class_from_type(type);
            if (!cls) return false;
            if (expected == "@ref") return !api_.il2cpp_class_is_valuetype(cls);
            if (expected == "@value") return api_.il2cpp_class_is_valuetype(cls);
            if (!api_.il2cpp_class_is_enum(cls)) return false;
            auto* underlying = api_.v1.il2cpp_class_get_field_from_name(cls, "value__");
            return underlying && TypeName(api_.v1.il2cpp_field_get_type(underlying)) == "System.Int32";
        }
        return Canonical(TypeName(type)) == Canonical(expected) &&
               api_.il2cpp_type_is_byref(type) == expected.ends_with('&');
    }

    const MethodInfo* TryMethod(ClassInfo* cls, std::string_view name, std::string_view result,
                                std::initializer_list<std::string_view> parameters = {},
                                bool is_static = false) {
        if (!cls) return nullptr;
        std::vector<std::string> args;
        args.reserve(parameters.size());
        for (auto type : parameters) args.emplace_back(type);
        const auto key = std::make_tuple(cls, std::string(name), std::string(result), args, is_static);
        if (auto found = cache_.methods.find(key); found != cache_.methods.end()) return found->second;

        const MethodInfo* selected{};
        for (auto* owner = cls; owner && !selected;
             owner = (name == ".ctor" || name == ".cctor") ? nullptr : api_.v1.il2cpp_class_get_parent(owner)) {
            void* iterator{};
            while (const auto* method = api_.v1.il2cpp_class_get_methods(owner, &iterator)) {
                const char* actual = api_.v1.il2cpp_method_get_name(method);
                if (!actual || actual != name ||
                    api_.v1.il2cpp_method_get_param_count(method) != args.size() ||
                    !Matches(api_.v1.il2cpp_method_get_return_type(method), result)) {
                    continue;
                }
                std::uint32_t impl{};
                if (bool(api_.v1.il2cpp_method_get_flags(method, &impl) & 0x10u) != is_static) continue;
                bool match = true;
                for (std::uint32_t i{}; i < static_cast<std::uint32_t>(args.size()); ++i) {
                    if (!Matches(api_.v1.il2cpp_method_get_param(method, i), args[i])) {
                        match = false;
                        break;
                    }
                }
                if (!match) continue;
                Require(!selected, "Managed method is ambiguous: " + std::string(name));
                selected = method;
            }
        }
        if (selected) cache_.methods.emplace(key, selected);
        return selected;
    }

    const MethodInfo* TryMethod(std::string_view type, std::string_view name, std::string_view result,
                                std::initializer_list<std::string_view> parameters = {},
                                bool is_static = false) {
        auto* cls = TryClass(type);
        return cls ? TryMethod(cls, name, result, parameters, is_static) : nullptr;
    }

    const MethodInfo* Method(ClassInfo* cls, std::string_view name, std::string_view result,
                             std::initializer_list<std::string_view> parameters = {},
                             bool is_static = false) {
        const auto* method = TryMethod(cls, name, result, parameters, is_static);
        Require(method != nullptr, "Managed method unavailable: " + std::string(name));
        return method;
    }

    const MethodInfo* Method(std::string_view type, std::string_view name, std::string_view result,
                             std::initializer_list<std::string_view> parameters = {},
                             bool is_static = false) {
        return Method(Class(type), name, result, parameters, is_static);
    }

    FieldInfo* TryField(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        if (!cls) return nullptr;
        const auto key = std::make_tuple(cls, std::string(name), std::string(type), is_static);
        if (auto found = cache_.fields.find(key); found != cache_.fields.end()) return found->second;
        const std::string owned(name);
        for (auto* owner = cls; owner; owner = api_.v1.il2cpp_class_get_parent(owner)) {
            auto* field = api_.v1.il2cpp_class_get_field_from_name(owner, owned.c_str());
            if (!field) continue;
            if (bool(api_.v1.il2cpp_field_get_flags(field) & 0x10u) != is_static ||
                !Matches(api_.v1.il2cpp_field_get_type(field), type)) {
                return nullptr;
            }
            auto* declaring = owner;
            while (auto* parent = api_.v1.il2cpp_class_get_parent(declaring)) {
                if (api_.v1.il2cpp_class_get_field_from_name(parent, owned.c_str()) != field) break;
                declaring = parent;
            }
            auto* value_class = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
            if (!value_class || api_.il2cpp_type_is_byref(api_.v1.il2cpp_field_get_type(field))) return nullptr;
            const bool reference = !api_.il2cpp_class_is_valuetype(value_class);
            std::uint32_t alignment{};
            const auto value_size =
                reference ? sizeof(void*)
                          : static_cast<std::size_t>(api_.il2cpp_class_value_size(value_class, &alignment));
            if (value_size == 0u || value_size > 1024u * 1024u) return nullptr;
            if (!is_static) {
                const auto instance_size = api_.il2cpp_class_instance_size(declaring);
                const auto offset = api_.il2cpp_field_get_offset(field);
                if (instance_size <= 0 || offset > static_cast<std::size_t>(instance_size) ||
                    value_size > static_cast<std::size_t>(instance_size) - offset) {
                    return nullptr;
                }
            }
            cache_.field_shapes[field] = {declaring, owned, value_size, reference, is_static};
            cache_.fields.emplace(key, field);
            return field;
        }
        return nullptr;
    }

    FieldInfo* TryField(std::string_view owner, std::string_view name, std::string_view type,
                        bool is_static = false) {
        auto* cls = TryClass(owner);
        return cls ? TryField(cls, name, type, is_static) : nullptr;
    }

    FieldInfo* Field(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        auto* field = TryField(cls, name, type, is_static);
        Require(field != nullptr, "Managed field unavailable: " + std::string(name));
        return field;
    }

    FieldInfo* Field(std::string_view owner, std::string_view name, std::string_view type,
                     bool is_static = false) {
        return Field(Class(owner), name, type, is_static);
    }

    void* Payload(Object* boxed, std::size_t expected_size = 0u) const {
        Require(boxed != nullptr, "Managed value is null");
        auto* cls = api_.v1.il2cpp_object_get_class(boxed);
        Require(cls && api_.il2cpp_class_is_valuetype(cls), "Managed object is not a value type");
        std::uint32_t alignment{};
        const auto size = api_.il2cpp_class_value_size(cls, &alignment);
        auto* payload = api_.v1.il2cpp_object_unbox(boxed);
        Require(size > 0 && alignment != 0u && payload != nullptr &&
                    (reinterpret_cast<std::uintptr_t>(payload) % alignment) == 0u &&
                    (expected_size == 0u || static_cast<std::size_t>(size) == expected_size),
                "Managed value storage mismatch");
        return payload;
    }

    template <class T>
    T Value(Object* boxed, std::string_view expected = ScalarName<T>()) const {
        static_assert(std::is_trivially_copyable_v<T>);
        Require(!expected.empty() && boxed != nullptr &&
                    ScalarCompatible<T>(
                        api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(boxed)), expected),
                "Managed scalar type mismatch");
        T result{};
        std::memcpy(&result, Payload(boxed, sizeof(T)), sizeof(T));
        return result;
    }

    Object* Invoke(const MethodInfo* method, Object* object, std::span<void* const> arguments) {
        Require(method != nullptr && api_.v1.il2cpp_method_get_param_count(method) == arguments.size(),
                "Managed invocation argument count mismatch");
        std::uint32_t impl{};
        const auto flags = api_.v1.il2cpp_method_get_flags(method, &impl);
        const auto method_name = [&] {
            return TypeName(api_.v1.il2cpp_class_get_type(api_.il2cpp_method_get_class(method))) + "." +
                   api_.v1.il2cpp_method_get_name(method);
        };
        void* receiver = object;
        if ((flags & 0x10u) == 0u) {
            if (!object) throw std::runtime_error("Managed receiver is null: " + method_name());
            auto* declaring = api_.il2cpp_method_get_class(method);
            if (!declaring || !Is(object, declaring)) {
                throw std::runtime_error("Managed receiver mismatch: " + method_name());
            }
            if ((flags & 0x40u) != 0u) {
                method = api_.il2cpp_object_get_virtual_method(object, method);
                Require(method != nullptr, "Managed virtual implementation unavailable");
                declaring = api_.il2cpp_method_get_class(method);
            }
            if (api_.il2cpp_class_is_valuetype(declaring)) receiver = Payload(object);
        }
        Object* result{};
        Object* exception{};
        const bool ok = View().Invoke(method, static_cast<Object*>(receiver),
                                      arguments.empty() ? nullptr : const_cast<void**>(arguments.data()),
                                      &result, &exception);
        if (!ok) {
            auto detail = "Managed invocation failed: " + method_name();
            if (exception) {
                Keep(exception);
                detail += " (" + TypeName(exception) + ")";
                try {
                    if (auto* field = TryField(ClassOf(exception), "_message", "System.String")) {
                        if (auto msg = View().ReadString(Read<Object*>(exception, field)); msg && !msg->empty()) {
                            detail += ": " + *msg;
                        }
                    }
                } catch (...) {}
            }
            throw std::runtime_error(detail);
        }
        return Keep(result);
    }

    Object* Invoke(const MethodInfo* method, Object* object = nullptr,
                   std::initializer_list<void*> arguments = {}) {
        return Invoke(method, object, std::span<void* const>(arguments.begin(), arguments.size()));
    }

    template <class T>
    T Read(Object* object, FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && Is(object, shape.owner) && shape.size == sizeof(T) &&
                    shape.reference == std::is_same_v<T, Object*>,
                "Managed field read mismatch");
        if constexpr (!std::is_same_v<T, Object*>) {
            Require(ScalarName<T>().empty() ||
                        ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()),
                    "Managed field scalar mismatch");
        }
        T value{};
        api_.v1.il2cpp_field_get_value(object, field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }

    template <class T>
    T Read(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed field owner is null");
        return Read<T>(object, Field(ClassOf(object), name, type));
    }

    template <class T>
    T Static(FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(shape.is_static && shape.size == sizeof(T) && shape.reference == std::is_same_v<T, Object*>,
                "Managed static field read mismatch");
        if constexpr (!std::is_same_v<T, Object*>) {
            Require(ScalarName<T>().empty() ||
                        ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()),
                    "Managed static scalar mismatch");
        }
        T value{};
        api_.v1.il2cpp_field_static_get_value(field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }

    Object* Ref(Object* owner, std::string_view name, std::string_view type = "@ref") {
        return Read<Object*>(owner, name, type);
    }

    Object* FieldBox(Object* object, FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(shape.is_static || (object && Is(object, shape.owner)), "Managed field boxing mismatch");
        return Invoke(Method("System.Reflection.FieldInfo", "GetValue", "System.Object", {"System.Object"}),
                      ReflectionField(field), {shape.is_static ? nullptr : object});
    }

    Object* FieldBox(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed field boxing owner is null");
        return FieldBox(object, Field(ClassOf(object), name, type));
    }

    std::int32_t Enum(std::string_view type, std::string_view name) {
        auto* cls = Class(type);
        Require(Matches(api_.v1.il2cpp_class_get_type(cls), "@enum32"), "Managed enum is not Int32");
        return Static<std::int32_t>(Field(cls, name, type, true));
    }

    std::optional<std::int32_t> TryEnum(std::string_view type, std::string_view name) {
        auto* cls = TryClass(type);
        if (!cls || !Matches(api_.v1.il2cpp_class_get_type(cls), "@enum32")) return std::nullopt;
        auto* field = TryField(cls, name, type, true);
        if (!field) return std::nullopt;
        return Static<std::int32_t>(field);
    }

    Object* New(ClassInfo* cls, bool construct = true) {
        Require(cls != nullptr, "Managed allocation class is null");
        auto* object = Keep(api_.il2cpp_object_new(cls));
        Require(object != nullptr, "Managed allocation failed");
        if (construct) Invoke(Method(cls, ".ctor", "System.Void"), object);
        return object;
    }

    Object* New(std::string_view type, bool construct = true) { return New(Class(type), construct); }

    Object* String(std::string_view value) {
        Require(api_.il2cpp_string_new_len != nullptr && value.size() <= UINT32_MAX,
                "Managed string API unavailable");
        auto* result = Keep(api_.il2cpp_string_new_len(value.data(), static_cast<std::uint32_t>(value.size())));
        Require(result != nullptr, "Managed string allocation failed");
        return result;
    }

    Object* SystemType(ClassInfo* type) {
        Require(type != nullptr, "Managed reflection class is null");
        auto* result = Keep(api_.v1.il2cpp_type_get_object(api_.v1.il2cpp_class_get_type(type)));
        Require(result != nullptr, "Managed reflection type unavailable");
        return result;
    }

    Object* SystemType(std::string_view type) { return SystemType(Class(type)); }

    Object* Array(ClassInfo* element, std::size_t count) {
        Require(element != nullptr && count <= 1000000u, "Managed array size is invalid");
        auto* value = Keep(api_.il2cpp_array_new(element, count));
        Require(value != nullptr, "Managed array allocation failed");
        return value;
    }

    void ArraySet(Object* array, std::size_t index, Object* value) {
        Require(array && api_.v1.il2cpp_array_length && index < api_.v1.il2cpp_array_length(array) &&
                    index <= static_cast<std::size_t>(INT32_MAX),
                "Managed array index is invalid");
        auto i = static_cast<std::int32_t>(index);
        Invoke(Method("System.Array", "SetValue", "System.Void", {"System.Object", "System.Int32"}), array,
               {value, &i});
    }

    Object* ArrayGet(Object* array, std::size_t index) {
        Require(array && api_.v1.il2cpp_array_length && index < api_.v1.il2cpp_array_length(array) &&
                    index <= static_cast<std::size_t>(INT32_MAX),
                "Managed array index is invalid");
        auto i = static_cast<std::int32_t>(index);
        return Invoke(Method("System.Array", "GetValue", "System.Object", {"System.Int32"}), array, {&i});
    }

    Object* GenericType(std::string_view open_type, std::initializer_list<std::string_view> arguments) {
        auto* open = Invoke(Method("System.Type", "GetType", "System.Type", {"System.String"}, true), nullptr,
                            {String(open_type)});
        Require(open != nullptr, "Managed generic definition unavailable: " + std::string(open_type));
        auto* parameters = Array(Class("System.Type"), arguments.size());
        std::size_t index{};
        for (auto argument : arguments) ArraySet(parameters, index++, SystemType(argument));
        auto* result = Invoke(Method("System.Type", "MakeGenericType", "System.Type", {"System.Type[]"}), open,
                              {parameters});
        Require(result != nullptr, "Managed generic type construction failed");
        return result;
    }

    Object* NewGeneric(std::string_view open_type, std::initializer_list<std::string_view> arguments) {
        auto* result = Invoke(Method("System.Activator", "CreateInstance", "System.Object", {"System.Type"}, true),
                              nullptr, {GenericType(open_type, arguments)});
        Require(result != nullptr, "Managed generic allocation failed");
        return result;
    }

    Object* GetProperty(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed property receiver is null");
        return Invoke(Method(ClassOf(object), "get_" + std::string(name), type), object);
    }

    template <class T>
    T PropertyValue(Object* object, std::string_view name, std::string_view type = ScalarName<T>()) {
        return Value<T>(GetProperty(object, name, type), type);
    }

    std::vector<Object*> Items(Object* collection, std::size_t maximum = 100000u) {
        std::vector<Object*> result;
        if (!collection) return result;
        Keep(collection);
        auto* cls = ClassOf(collection);
        const auto name = TypeName(collection);
        if (name.ends_with("[]")) {
            Require(api_.v1.il2cpp_array_length != nullptr, "Managed array API unavailable");
            const auto count = api_.v1.il2cpp_array_length(collection);
            Require(count <= maximum, "Managed array exceeds limit");
            result.reserve(count);
            for (std::uint32_t i{}; i < count; ++i) result.push_back(ArrayGet(collection, i));
            return result;
        }
        if (const auto* values = TryMethod(cls, "get_Values", "@ref")) {
            return Items(Invoke(values, collection), maximum);
        }
        auto* iterator = Invoke(
            Method("System.Collections.IEnumerable", "GetEnumerator", "System.Collections.IEnumerator"),
            collection);
        Require(iterator != nullptr, "Managed enumerator is null");
        const auto* next = Method("System.Collections.IEnumerator", "MoveNext", "System.Boolean");
        const auto* current = Method("System.Collections.IEnumerator", "get_Current", "System.Object");
        const auto* dispose = Is(iterator, Class("System.IDisposable"))
                                  ? Method("System.IDisposable", "Dispose", "System.Void")
                                  : nullptr;
        try {
            while (Value<bool>(Invoke(next, iterator))) {
                Require(result.size() < maximum, "Managed enumeration exceeds limit");
                result.push_back(Invoke(current, iterator));
            }
        } catch (...) {
            if (dispose) {
                try {
                    Invoke(dispose, iterator);
                } catch (...) {}
            }
            throw;
        }
        if (dispose) Invoke(dispose, iterator);
        return result;
    }

    std::vector<Object*> Keys(Object* dictionary, std::size_t maximum = 100000u) {
        if (!dictionary) return {};
        return Items(Invoke(Method(ClassOf(dictionary), "get_Keys", "@ref"), dictionary), maximum);
    }

    std::vector<std::int32_t> Ints(Object* collection, std::size_t maximum = 100000u) {
        std::vector<std::int32_t> result;
        for (auto* value : Items(collection, maximum)) {
            if (value) result.push_back(Value<std::int32_t>(value));
        }
        return result;
    }

    std::vector<float> Floats(Object* collection, std::size_t maximum = 64u) {
        std::vector<float> result;
        for (auto* value : Items(collection, maximum)) {
            if (value) result.push_back(Value<float>(value));
        }
        return result;
    }

private:
    template <class T>
    bool ScalarCompatible(const TypeInfo* type, std::string_view expected) const {
        return Matches(type, expected) ||
               (std::is_same_v<T, std::int32_t> && expected == "System.Int32" && Matches(type, "@enum32"));
    }

    Object* ReflectionField(FieldInfo* field) {
        const auto& shape = Shape(field);
        auto* type = Keep(api_.v1.il2cpp_type_get_object(api_.v1.il2cpp_class_get_type(shape.owner)));
        Require(type != nullptr, "Managed reflection declaring type unavailable");
        auto flags = Enum("System.Reflection.BindingFlags", "DeclaredOnly") |
                     Enum("System.Reflection.BindingFlags", "Public") |
                     Enum("System.Reflection.BindingFlags", "NonPublic") |
                     Enum("System.Reflection.BindingFlags", shape.is_static ? "Static" : "Instance");
        auto* result = Invoke(
            Method("System.Type", "GetField", "System.Reflection.FieldInfo",
                   {"System.String", "System.Reflection.BindingFlags"}),
            type, {String(shape.name), &flags});
        Require(result != nullptr, "Managed reflected field unavailable: " + shape.name);
        return result;
    }

    const FieldShape& Shape(FieldInfo* field) const {
        const auto found = cache_.field_shapes.find(field);
        Require(found != cache_.field_shapes.end(), "Managed field was not resolved by this runtime cache");
        return found->second;
    }

    const CabbirdIl2CppApiV2& api_;
    Cache local_cache_;
    Cache& cache_;
    std::vector<CabbirdIl2CppGCHandleV1> owned_;
};

struct Reply {
    std::int32_t code{};
    Object* payload{};
};

// Managed delegate inbox backed by ConcurrentDictionary<int, object>.set_Item.
// Network callbacks never invoke C++ directly, making hot reload safe.
class ReplyInbox final {
public:
    ReplyInbox() = default;
    ReplyInbox(const ReplyInbox&) = delete;
    ReplyInbox& operator=(const ReplyInbox&) = delete;
    ReplyInbox(ReplyInbox&& other) noexcept
        : dictionary_(std::exchange(other.dictionary_, nullptr)),
          callback_(std::exchange(other.callback_, nullptr)) {}
    ReplyInbox& operator=(ReplyInbox&&) = delete;

    [[nodiscard]] bool Active() const noexcept { return dictionary_ != nullptr; }

    void Create(Runtime& runtime, std::string_view callback_type = "Azur.Gameplay.Core.Net.OnNetMsgCallback") {
        Require(!Active() && !callback_, "Reply inbox already active");
        const auto& api = runtime.Api();
        auto* callback_class = runtime.Class(callback_type);
        runtime.Method(callback_class, "Invoke", "System.Void", {"System.Int32", "System.Object"});
        auto* callback_type_obj =
            runtime.Keep(api.v1.il2cpp_type_get_object(api.v1.il2cpp_class_get_type(callback_class)));
        Require(callback_type_obj != nullptr, "Managed callback type object unavailable");

        auto* dict = runtime.NewGeneric("System.Collections.Concurrent.ConcurrentDictionary`2, mscorlib",
                                        {"System.Int32", "System.Object"});
        Require(dict != nullptr, "Managed reply dictionary allocation failed");
        auto* dict_class = api.v1.il2cpp_object_get_class(dict);
        runtime.Method(dict_class, "set_Item", "System.Void", {"System.Int32", "System.Object"});
        auto* delegate = runtime.Invoke(
            runtime.Method("System.Delegate", "CreateDelegate", "System.Delegate",
                           {"System.Type", "System.Object", "System.String"}, true),
            nullptr, {callback_type_obj, dict, runtime.String("set_Item")});
        Require(runtime.Is(delegate, callback_class), "Managed reply delegate creation failed");

        const auto dict_handle = api.v1.il2cpp_gchandle_new(dict, false);
        Require(dict_handle != nullptr, "Reply dictionary GC handle unavailable");
        const auto cb_handle = api.v1.il2cpp_gchandle_new(delegate, false);
        if (!cb_handle) {
            api.v1.il2cpp_gchandle_free(dict_handle);
            throw std::runtime_error("Reply callback GC handle unavailable");
        }
        dictionary_ = dict_handle;
        callback_ = cb_handle;
    }

    Object* Callback(Runtime& runtime) const {
        Require(callback_ != nullptr, "Reply callback not created");
        auto* target = runtime.Api().v1.il2cpp_gchandle_get_target(callback_);
        Require(target != nullptr, "Reply callback target was released");
        return target;
    }

    std::optional<Reply> Poll(Runtime& runtime) const {
        if (!dictionary_) return std::nullopt;
        auto* dict = runtime.Api().v1.il2cpp_gchandle_get_target(dictionary_);
        Require(dict != nullptr, "Reply dictionary target was released");
        auto* cls = runtime.ClassOf(dict);
        const auto count =
            runtime.Value<std::int32_t>(runtime.Invoke(runtime.Method(cls, "get_Count", "System.Int32"), dict));
        if (count == 0) return std::nullopt;
        const auto keys = runtime.Keys(dict, 4u);
        if (keys.empty()) return std::nullopt;
        const auto code = runtime.Value<std::int32_t>(keys.front());
        auto key = code;
        auto* value = runtime.Invoke(runtime.Method(cls, "get_Item", "System.Object", {"System.Int32"}), dict,
                                     {&key});
        return Reply{code, value};
    }

    void Reset(Runtime& runtime) noexcept {
        const auto& api = runtime.Api().v1;
        if (callback_) api.il2cpp_gchandle_free(std::exchange(callback_, nullptr));
        if (dictionary_) api.il2cpp_gchandle_free(std::exchange(dictionary_, nullptr));
    }

    bool Release(const CabbirdIl2CppServiceV2* service) noexcept {
        std::array<CabbirdIl2CppGCHandleV1, 2> handles{};
        std::size_t count{};
        if (callback_) handles[count++] = callback_;
        if (dictionary_) handles[count++] = dictionary_;
        if (count == 0u) return true;
        if (!service || !service->release_handles ||
            !cabbird::sdk::Succeeded(service->release_handles(service->user, handles.data(), count))) {
            return false;
        }
        callback_ = nullptr;
        dictionary_ = nullptr;
        return true;
    }

private:
    CabbirdIl2CppGCHandleV1 dictionary_{};
    CabbirdIl2CppGCHandleV1 callback_{};
};

} // namespace gather_egg::rt
