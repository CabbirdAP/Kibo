#pragma once
#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <map>
#include <vector>

namespace kibo {
struct ManagedObject; // Opaque: all managed access goes through IL2CPP exports.

// A read-only plan. Only matching aliases of one method's effective entry are
// included; a shared interpreter body is never patched for an interpreted method.
struct MethodDispatch {
    void* entry{};
    const void* declaring_class{};
    bool interpreted{};
    std::vector<void**> slots;
};

class Il2cpp final {
public:
    // Bind only resolves exports and is safe on the startup worker.
    bool Bind(HMODULE module, std::string& error);
    bool LoadProfile(const std::filesystem::path& runtime_root, std::string& error);
    // Called from the verified Unity frame callback, before managed operations.
    bool BindGameThread(std::string& error);
    bool IsGameThread() const noexcept;
    // Game callback only: advance cold metadata indexes with a shared per-frame
    // class/time budget. Unregistered classes remain retryable.
    void AdvanceMetadata() const;
    // Domain registration happens after GameAssembly is mapped. A failed early
    // lookup must be retried rather than treated as a permanent incompatibility.
    bool MetadataReady(std::string& error) const;
    // Lifecycle fields only: no gameplay producers, Lua or singleton getters.
    // Positive metadata bindings are cached across title-screen polls.
    bool GameplayReady(std::string& error) const;
    std::string MetadataSummary() const;
    // Follow the recovered resolver's Assembly-CSharp priority. Only positive
    // matches are returned; missing early metadata is never cached as final.
    void* FindClass(std::string_view namespc, std::string_view name) const;
    void* FindClassInImage(std::string_view image, std::string_view namespc, std::string_view name) const;
    // Require uniqueness within the preferred game-image tier, then other images.
    void* FindClassUnique(std::string_view simple_name) const;
    const void* FindMethod(void* klass, std::string_view name,
                           std::span<const std::string_view> parameters,
                           std::string_view return_type, bool is_static) const;
    // Exact managed type names, or @ref / @enum32 / @value / @any.
    // @any is for metadata discovery only: validate the result before invocation.
    std::string TypeName(const void* type) const;
    bool TypeMatches(const void* type, std::string_view expected) const;
    void* FindField(void* klass, std::string_view name,
                    std::string_view expected_type, bool is_static) const;
    ManagedObject* Invoke(const void* method, void* instance, void** arguments,
                          std::string& error) const;
    std::string String(ManagedObject* value) const;
    std::size_t ArrayLength(ManagedObject* value) const;
    ManagedObject* ArrayElement(ManagedObject* value, std::size_t index,
                                std::string& error) const;
    // Uses the layout proved by the loaded profile and verified runtime invoker bytes.
    void* MethodEntry(const void* method, std::string& error) const;
    bool ResolveMethodDispatch(const void* method, MethodDispatch& dispatch, std::string& error) const;
    // Refresh may recognize only this hook's own detour as an alias. A different
    // effective entry is rejected; its ABI must be revalidated by the owner.
    bool ResolveHookDispatch(const void* method, void* original, void* detour,
                             MethodDispatch& dispatch, std::string& error) const;
    void* MethodHookEntry(const void* method, std::string& error) const;
    // Named native ABI evidence, cached by LoadProfile on Worker.
    bool ValidateHookBody(const void* method, std::string_view key, std::string& error,
                          bool* requires_method_info = nullptr) const;
    bool ProfileInteger(std::string_view key, int& value, std::string& error) const;
    std::string MatchedProfileId() const { return matched_profile_id_; }
    std::string MatchedProfileSha256() const { return matched_profile_sha256_; }
    bool IsJapaneseProcess() const noexcept { return japanese_process_; }
    void* Attach() const;
    void Detach(void* thread) const;

    void* (*resolve_icall)(const char*){};
    void* (*domain_get)(){};
    const void** (*domain_get_assemblies)(void*, std::size_t*){};
    const void* (*assembly_get_image)(const void*){};
    const char* (*image_get_name)(const void*){};
    std::size_t (*image_get_class_count)(const void*){};
    void* (*image_get_class)(const void*, std::size_t){};
    void* (*class_from_name)(const void*, const char*, const char*){};
    void* (*class_from_type)(const void*){};
    void* (*class_get_parent)(void*){};
    void* (*class_get_interfaces)(void*, void**){};
    const void* (*class_get_type)(void*){};
    bool (*class_is_valuetype)(void*){};
    bool (*class_is_enum)(void*){};
    int (*class_get_rank)(void*){};
    const void* (*class_enum_basetype)(void*){};
    std::int32_t (*class_value_size)(void*, std::uint32_t*){};
    std::int32_t (*class_instance_size)(void*){};
    const void* (*class_get_methods)(void*, void**){};
    const char* (*method_get_name)(const void*){};
    unsigned (*method_get_param_count)(const void*){};
    const void* (*method_get_param)(const void*, unsigned){};
    const char* (*method_get_param_name)(const void*, unsigned){};
    const void* (*method_get_return_type)(const void*){};
    void* (*method_get_class)(const void*){};
    unsigned (*method_get_flags)(const void*, unsigned*){};
    ManagedObject* (*method_get_object)(const void*, void*){};
    char* (*type_get_name)(const void*){};
    bool (*type_is_byref)(const void*){};
    ManagedObject* (*type_get_object)(const void*){};
    void (*free_memory)(void*){};
    void* (*class_get_fields)(void*, void**){};
    const char* (*field_get_name)(void*){};
    const void* (*field_get_type)(void*){};
    std::size_t (*field_get_offset)(void*){};
    unsigned (*field_get_flags)(void*){};
    void (*field_get_value)(ManagedObject*, void*, void*){};
    // Reference fields take the direct ManagedObject pointer (or nullptr).
    // Numeric/value fields take the address of the stored native value.
    void (*field_set_value)(ManagedObject*, void*, void*){};
    void (*field_static_get_value)(void*, void*){};
    void (*field_static_set_value)(void*, void*){};
    ManagedObject* (*field_get_value_object)(void*, ManagedObject*){};
    void* (*object_get_class)(ManagedObject*){};
    const char* (*class_get_name)(void*){};
    const char* (*class_get_namespace)(void*){};
    void* (*object_unbox)(ManagedObject*){};
    ManagedObject* (*object_new)(void*){};
    const void* (*object_get_virtual_method)(ManagedObject*, const void*){};
    void (*format_exception)(ManagedObject*, char*, int){};
    ManagedObject* (*runtime_invoke)(const void*, void*, void**, ManagedObject**){};
    ManagedObject* (*string_new)(const char*){};
    ManagedObject* (*string_new_len)(const char*, unsigned){};
    std::int32_t (*string_length)(ManagedObject*){};
    const wchar_t* (*string_chars)(ManagedObject*){};
    std::uint32_t (*array_length)(ManagedObject*){};
    ManagedObject* (*array_new)(void*, std::size_t){};
    void* (*gchandle_new)(ManagedObject*, bool){};
    ManagedObject* (*gchandle_get_target)(void*){};
    void (*gchandle_free)(void*){};
    void* (*thread_attach)(void*){};
    void (*thread_detach)(void*){};
private:
    mutable void* readiness_world_{};
    mutable void* readiness_created_{};
    mutable void* readiness_exiting_{};
    mutable void* readiness_instance_{};
    mutable void* readiness_player_{};
    struct IndexedClass { void* klass{}; bool ambiguous{}; };
    struct ClassIndex {
        std::size_t count{}, cursor{};
        std::deque<std::size_t> pending;
        std::map<std::pair<std::string,std::string>,IndexedClass> full;
        std::map<std::string,IndexedClass,std::less<>> simple;
        // Images can contain permanently empty/reserved slots. They do not
        // invalidate the classes already indexed; pending slots stay retryable.
        bool Complete() const { return cursor==count; }
        bool HasWork() const { return !Complete()||!pending.empty(); }
    };
    ClassIndex& IndexFor(const void* image) const;
    void IndexSome(const void* image,ClassIndex& index,std::size_t quota) const;
    void* ImageClass(const void* image,std::string_view namespc,std::string_view name,
                     bool& ambiguous,bool& pending) const;
    mutable std::map<const void*,ClassIndex> class_indexes_;
    mutable std::size_t class_scan_budget_{512}, next_index_image_{};
    mutable ULONGLONG class_scan_deadline_{};
    struct HookBody {
        std::string profile_id;
        std::string source_sha256;
        std::vector<std::uint8_t> bytes;
        bool requires_info{};
    };
    std::map<std::string, std::vector<HookBody>, std::less<>> hook_bodies_;
    std::map<std::string, int, std::less<>> profile_integers_;
    HMODULE module_{};
    bool japanese_process_{};
    bool method_layout_valid_{};
    std::size_t method_pointer_offset_{};
    std::string matched_profile_id_;
    std::string matched_profile_sha256_;
    std::string method_layout_error_{"IL2CPP method entry profile is not loaded"};
    struct DispatchLayout {
        std::size_t flags{}, direct{}, virtual_pointer{}, mirror{}, klass{}, slot{},
            vtable_count{}, vtable{}, stride{}, vtable_method{};
        std::uint8_t interpreted_mask{};
    } dispatch_layout_;
    bool dispatch_layout_valid_{};
    std::string dispatch_layout_error_{"IL2CPP hot dispatch profile is not loaded"};
    std::atomic<DWORD> game_thread_{};
};

// Strong roots for objects retained across IL2CPP calls or frames. Destroy in Game.
class ManagedRoot final {
public:
    ManagedRoot() = default;
    ManagedRoot(const Il2cpp& api, ManagedObject* value, bool pinned = false)
        : api_(&api), handle_(value ? api.gchandle_new(value, pinned) : 0) {}
    ~ManagedRoot() { Reset(); }
    ManagedRoot(const ManagedRoot&) = delete;
    ManagedRoot& operator=(const ManagedRoot&) = delete;
    ManagedObject* Get() const { return handle_ ? api_->gchandle_get_target(handle_) : nullptr; }
    void Reset() { if (handle_) api_->gchandle_free(handle_); handle_ = 0; }
private:
    const Il2cpp* api_{};
    void* handle_{};
};
}


