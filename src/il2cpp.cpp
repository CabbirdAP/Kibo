#include "kibo/il2cpp.hpp"
#include "cabbird/artifact_crypto.hpp"
#include <array>
#include <algorithm>
#include <cstring>
#include <limits>
#include <charconv>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>
#include <nlohmann/json.hpp>

namespace kibo {
namespace {
std::filesystem::path ModuleFilePath(HMODULE module) {
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(
        module, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= static_cast<DWORD>(path.size())) return {};
    return std::filesystem::path(std::wstring(path.data(), static_cast<std::size_t>(length)));
}
bool IsJapaneseGameProcess() {
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(
        nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= static_cast<DWORD>(path.size())) return false;
    const auto executable = std::filesystem::path(
        std::wstring(path.data(), static_cast<std::size_t>(length))).filename().wstring();
    return CompareStringOrdinal(
        executable.c_str(), -1, L"AzurPromiliaJP.exe", -1, TRUE) == CSTR_EQUAL;
}
bool ExecutableInModule(const void* address, HMODULE module) {
    MEMORY_BASIC_INFORMATION memory{};
    return address && VirtualQuery(address, &memory, sizeof(memory)) && memory.State == MEM_COMMIT &&
        memory.AllocationBase == module && !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}
bool ReadBytes(const void* address, void* destination, std::size_t size) {
    SIZE_T read{};
    return ReadProcessMemory(GetCurrentProcess(), address, destination, size, &read) && read == size;
}
std::vector<std::uint8_t> ProfileBytes(const nlohmann::json& value) {
    std::istringstream input(value.get<std::string>());
    std::vector<std::uint8_t> bytes;
    std::string token;
    while (input >> token) {
        unsigned byte{};
        const auto parsed = std::from_chars(token.data(), token.data() + token.size(), byte, 16);
        if (token.size() != 2 || parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() || byte > 255)
            throw std::runtime_error("Invalid IL2CPP profile instruction bytes");
        bytes.push_back(static_cast<std::uint8_t>(byte));
    }
    if (bytes.empty() || bytes.size() > 4096) throw std::runtime_error("Invalid IL2CPP profile instruction block length");
    return bytes;
}
bool Matches(const void* address, HMODULE module, const std::vector<std::uint8_t>& expected) {
    if (!ExecutableInModule(address, module)) return false;
    std::vector<std::uint8_t> actual(expected.size());
    return ReadBytes(address, actual.data(), actual.size()) && actual == expected;
}
const std::uint8_t* RelativeTarget(const std::uint8_t* instruction, std::uint8_t opcode) {
    std::array<std::uint8_t, 5> bytes{};
    if (!ReadBytes(instruction, bytes.data(), bytes.size()) || bytes[0] != opcode) return nullptr;
    std::int32_t displacement{};
    std::memcpy(&displacement, bytes.data() + 1, sizeof(displacement));
    return reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(instruction) + 5 + displacement);
}
// Decode only the instruction proved by this profile: mov rcx, [rcx + disp].
// These are x64 opcode/ModRM rules, not an assumed IL2CPP field position.
bool PointerLoadOffset(const std::vector<std::uint8_t>& bytes, std::size_t position, std::size_t& offset) {
    if (position > bytes.size() || bytes.size() - position < 3 || bytes[position] != 0x48 || bytes[position + 1] != 0x8b)
        return false;
    const auto modrm = bytes[position + 2];
    if ((modrm & 0x3f) != 0x09) return false;
    const auto mode = modrm >> 6;
    std::int32_t displacement{};
    if (mode == 1) {
        if (bytes.size() - position < 4) return false;
        displacement = static_cast<std::int8_t>(bytes[position + 3]);
    } else if (mode == 2) {
        if (bytes.size() - position < 7) return false;
        std::memcpy(&displacement, bytes.data() + position + 3, sizeof(displacement));
    } else if (mode != 0) return false;
    if (displacement < 0) return false;
    offset = static_cast<std::size_t>(displacement);
    return true;
}
void ExpectInstruction(const std::vector<std::uint8_t>& bytes, std::size_t offset,
                       std::initializer_list<std::uint8_t> prefix) {
    if (offset > bytes.size() || bytes.size() - offset < prefix.size() ||
        !std::equal(prefix.begin(), prefix.end(), bytes.begin() + offset))
        throw std::runtime_error("Hot dispatch layout contradicts its instruction evidence");
}
std::size_t InstructionU32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < sizeof(std::uint32_t))
        throw std::runtime_error("Hot dispatch instruction displacement is truncated");
    std::uint32_t value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}
std::vector<std::uint8_t> DispatchProof(HMODULE module, const nlohmann::json& proof) {
    const auto rva_text = proof.at("rva").get<std::string>();
    std::size_t consumed{};
    const auto rva = std::stoull(rva_text, &consumed, 0);
    const auto bytes = ProfileBytes(proof.at("bytes"));
    if (consumed != rva_text.size() || rva > UINT32_MAX ||
        !Matches(reinterpret_cast<const std::uint8_t*>(module) + rva, module, bytes))
        throw std::runtime_error("Hot dispatch runtime instructions do not match the profile");
    return bytes;
}
bool GameplayImage(const char* name) {
    return name && (std::strcmp(name, "Assembly-CSharp") == 0 || std::strcmp(name, "Assembly-CSharp.dll") == 0);
}
bool ImageNameMatches(const char* actual, std::string_view expected) {
    if (!actual) return false;
    std::string_view name(actual);
    if (name.ends_with(".dll")) name.remove_suffix(4);
    if (expected.ends_with(".dll")) expected.remove_suffix(4);
    return name == expected;
}
std::vector<const void*> MetadataImages(const Il2cpp& api) {
    std::vector<const void*> images;
    if (!api.domain_get || !api.domain_get_assemblies || !api.assembly_get_image) return images;
    auto* domain = api.domain_get();
    if (!domain) return images;
    std::size_t count{};
    const auto* assemblies = api.domain_get_assemblies(domain, &count);
    if (!assemblies) return images;
    images.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!assemblies[i]) continue;
        if (const auto* image = api.assembly_get_image(assemblies[i])) images.push_back(image);
    }
    return images;
}
bool MetadataTimeRemaining(ULONGLONG deadline) {
    LARGE_INTEGER current{};
    return !deadline||!QueryPerformanceCounter(&current)||static_cast<ULONGLONG>(current.QuadPart)<deadline;
}
}
Il2cpp::ClassIndex& Il2cpp::IndexFor(const void* image) const {
    auto& index=class_indexes_[image];
    const auto count=image_get_class_count?image_get_class_count(image):0;
    if(count<index.count)index={};
    index.count=count;
    return index;
}
void Il2cpp::IndexSome(const void* image,ClassIndex& index,std::size_t quota) const {
    if(!image_get_class||!class_get_name)return;
    const auto available=index.count-index.cursor+index.pending.size();
    const auto limit=std::min({quota,class_scan_budget_,available});
    for(std::size_t step=0;step<limit;++step){
        if(!MetadataTimeRemaining(class_scan_deadline_))break;
        --class_scan_budget_;
        std::size_t slot{};
        if(index.cursor<index.count)slot=index.cursor++;
        else{slot=index.pending.front();index.pending.pop_front();}
        auto* klass=image_get_class(image,slot);
        const auto* name=klass?class_get_name(klass):nullptr;
        const auto* namespc=klass&&class_get_namespace?class_get_namespace(klass):nullptr;
        if(!name||(class_get_namespace&&!namespc)){index.pending.push_back(slot);continue;}
        const auto insert=[&](IndexedClass& item){
            if(item.klass&&item.klass!=klass)item.ambiguous=true;
            else item.klass=klass;
        };
        insert(index.simple[name]);
        if(namespc)insert(index.full[{namespc,name}]);
    }
}
void Il2cpp::AdvanceMetadata() const {
    if(!IsGameThread())return;
    class_scan_budget_=512;
    LARGE_INTEGER frequency{},current{};
    class_scan_deadline_=QueryPerformanceFrequency(&frequency)&&QueryPerformanceCounter(&current)
        ?static_cast<ULONGLONG>(current.QuadPart+frequency.QuadPart/500):0;
    if(class_indexes_.empty())return;
    auto it=class_indexes_.begin();
    std::advance(it,next_index_image_%class_indexes_.size());
    const auto visits=class_indexes_.size()*4;
    for(std::size_t visit=0;visit<visits&&class_scan_budget_&&MetadataTimeRemaining(class_scan_deadline_);++visit){
        auto& index=IndexFor(it->first);
        if(index.HasWork())IndexSome(it->first,index,128);
        ++next_index_image_;
        if(++it==class_indexes_.end())it=class_indexes_.begin();
    }
}
void* Il2cpp::ImageClass(const void* image,std::string_view namespc,std::string_view name,
                         bool& ambiguous,bool& pending) const {
    const std::string ns(namespc),cls(name);
    if(class_from_name)if(auto* direct=class_from_name(image,ns.c_str(),cls.c_str()))return direct;
    if(!image_get_class_count||!image_get_class||!class_get_name||!class_get_namespace)return nullptr;
    auto& index=IndexFor(image);
    if(index.HasWork())IndexSome(image,index,128);
    pending=!index.Complete();
    if(pending)return nullptr;
    const auto found=index.full.find({ns,cls});
    if(found==index.full.end())return nullptr;
    ambiguous=found->second.ambiguous;
    return ambiguous?nullptr:found->second.klass;
}
bool Il2cpp::Bind(HMODULE module, std::string& error) {
    error.clear();
    if (!module) { error = "GameAssembly.dll is not loaded"; return false; }
    if (game_thread_.load(std::memory_order_acquire)) {
        error = "IL2CPP exports cannot be rebound after Game initialization";
        return false;
    }
#define RESOLVE(member) \
    member = reinterpret_cast<decltype(member)>(GetProcAddress(module, "il2cpp_" #member)); \
    if (!member) { error = "Missing IL2CPP export: il2cpp_" #member; return false; }
    RESOLVE(resolve_icall);
    RESOLVE(domain_get);
    RESOLVE(domain_get_assemblies);
    RESOLVE(assembly_get_image);
    RESOLVE(image_get_name);
    RESOLVE(image_get_class_count);
    RESOLVE(image_get_class);
    RESOLVE(class_from_name);
    RESOLVE(class_from_type);
    RESOLVE(class_get_parent);
    RESOLVE(class_get_interfaces);
    RESOLVE(class_get_type);
    RESOLVE(class_is_valuetype);
    RESOLVE(class_is_enum);
    RESOLVE(class_get_rank);
    RESOLVE(class_enum_basetype);
    RESOLVE(class_value_size);
    RESOLVE(class_instance_size);
    RESOLVE(class_get_methods);
    RESOLVE(method_get_name);
    RESOLVE(method_get_param_count);
    RESOLVE(method_get_param);
    RESOLVE(method_get_param_name);
    RESOLVE(method_get_return_type);
    RESOLVE(method_get_class);
    RESOLVE(method_get_flags);
    RESOLVE(method_get_object);
    RESOLVE(type_get_name);
    RESOLVE(type_is_byref);
    RESOLVE(type_get_object);
    free_memory = reinterpret_cast<decltype(free_memory)>(GetProcAddress(module, "il2cpp_free"));
    if (!free_memory) { error = "Missing IL2CPP export: il2cpp_free"; return false; }
    RESOLVE(class_get_fields);
    RESOLVE(field_get_name);
    RESOLVE(field_get_type);
    RESOLVE(field_get_offset);
    RESOLVE(field_get_flags);
    RESOLVE(field_get_value);
    RESOLVE(field_set_value);
    RESOLVE(field_static_get_value);
    RESOLVE(field_static_set_value);
    RESOLVE(field_get_value_object);
    RESOLVE(object_get_class);
    RESOLVE(class_get_name);
    RESOLVE(class_get_namespace);
    RESOLVE(object_unbox);
    RESOLVE(object_new);
    RESOLVE(object_get_virtual_method);
    RESOLVE(format_exception);
    RESOLVE(runtime_invoke);
    RESOLVE(string_new);
    RESOLVE(string_new_len);
    RESOLVE(string_length);
    RESOLVE(string_chars);
    RESOLVE(array_length);
    RESOLVE(array_new);
    RESOLVE(gchandle_new);
    RESOLVE(gchandle_get_target);
    RESOLVE(gchandle_free);
    RESOLVE(thread_attach);
    RESOLVE(thread_detach);
#undef RESOLVE
    module_ = module;
    return true;
}

bool Il2cpp::LoadProfile(const std::filesystem::path& runtime_root, std::string& error) {
    error.clear();
    if (game_thread_.load(std::memory_order_acquire)) {
        error = "IL2CPP compatibility profile must be loaded before Game initialization";
        return false;
    }
    japanese_process_ = false;
    method_layout_valid_ = false;
    matched_profile_id_.clear();
    matched_profile_sha256_.clear();
    dispatch_layout_valid_ = false;
    dispatch_layout_ = {};
    dispatch_layout_error_ = "IL2CPP hot dispatch profile is missing";
    hook_bodies_.clear();
    profile_integers_.clear();
    try {
        if (!module_) throw std::runtime_error("IL2CPP exports are not bound");
        japanese_process_ = IsJapaneseGameProcess();
        const bool japanese_process = japanese_process_;
        const std::string module_sha256 = japanese_process
            ? cabbird::Sha256FileHex(ModuleFilePath(module_)) : std::string{};
        if (japanese_process && module_sha256.empty())
            throw std::runtime_error("JP GameAssembly.dll SHA-256 is unavailable");
        std::ifstream input(runtime_root / L"profile" / L"il2cpp.compatibility.profile.json");
        if (!input) throw std::runtime_error("IL2CPP method entry profile is missing");
        const auto profile = nlohmann::json::parse(input);
        if (profile.at("schemaVersion").get<unsigned>() != 1 || profile.at("module").get<std::string>() != "GameAssembly.dll")
            throw std::runtime_error("IL2CPP compatibility profile header is invalid");
        if (const auto bodies = profile.find("hookBodies"); bodies != profile.end()) {
            for (auto it = bodies->begin(); it != bodies->end(); ++it) {
                auto& candidates = hook_bodies_[it.key()];
                for (const auto& candidate : it.value())
                    candidates.push_back({
                        candidate.value("id", std::string{}),
                        candidate.value("sourceSha256", std::string{}),
                        ProfileBytes(candidate.at("bytes")),
                        candidate.at("requiresMethodInfo").get<bool>()});
            }
        }
        if (const auto integers = profile.find("integers"); integers != profile.end())
            for (auto it = integers->begin(); it != integers->end(); ++it)
                profile_integers_.emplace(it.key(), it.value().at("value").get<int>());
        const auto& entry = profile.at("methodEntry");
        if (entry.at("export").get<std::string>() != "il2cpp_runtime_invoke")
            throw std::runtime_error("IL2CPP method entry profile uses an unsupported export");
        const auto* exported = reinterpret_cast<const std::uint8_t*>(runtime_invoke);
        for (const auto& candidate : entry.at("candidates")) {
            const auto profile_id = candidate.at("id").get<std::string>();
            if (profile_id.starts_with("jp-") != japanese_process) continue;
            if (japanese_process && !cabbird::ConstantTimeHexEqual(
                    candidate.value("sourceSha256", std::string{}), module_sha256)) continue;
            const auto export_bytes = ProfileBytes(candidate.at("exportBytes"));
            const auto invoke_bytes = ProfileBytes(candidate.at("invokeBodyBytes"));
            const auto dispatch_bytes = ProfileBytes(candidate.at("dispatchBodyBytes"));
            const auto call_offset = candidate.at("dispatchCallOffset").get<std::size_t>();
            const auto load_position = candidate.at("methodPointerLoadOffset").get<std::size_t>();
            const auto configured_offset = candidate.at("methodPointerOffset").get<std::size_t>();
            std::size_t decoded_offset{};
            if (export_bytes.size() != 5 || call_offset > invoke_bytes.size() || invoke_bytes.size() - call_offset < 5 ||
                configured_offset > 512 || configured_offset % alignof(void*) ||
                !PointerLoadOffset(dispatch_bytes, load_position, decoded_offset) || decoded_offset != configured_offset)
                throw std::runtime_error("IL2CPP method entry layout does not match its instruction evidence");
            if (!Matches(exported, module_, export_bytes)) continue;
            const auto* invoke = RelativeTarget(exported, 0xe9);
            if (!Matches(invoke, module_, invoke_bytes)) continue;
            const auto* dispatch = RelativeTarget(invoke + call_offset, 0xe8);
            if (!Matches(dispatch, module_, dispatch_bytes)) continue;
            if (const auto hot = profile.find("hotDispatch"); hot != profile.end()) {
                const auto id = candidate.at("id").get<std::string>();
                const nlohmann::json* selected{};
                for (const auto& layout : hot->at("candidates")) {
                    if (layout.at("id").get<std::string>() != id) continue;
                    if (selected) throw std::runtime_error("Duplicate hot dispatch profile for this runtime");
                    selected = &layout;
                }
                if (!selected) throw std::runtime_error("Hot dispatch profile has no matching runtime");
                if (japanese_process && !cabbird::ConstantTimeHexEqual(
                        selected->value("sourceSha256", std::string{}), module_sha256))
                    throw std::runtime_error("Hot dispatch profile SHA-256 does not match GameAssembly.dll");
                const auto init = DispatchProof(module_, selected->at("initializer"));
                const auto direct = DispatchProof(module_, selected->at("directCall"));
                const auto lookup = DispatchProof(module_, selected->at("virtualLookup"));
                const auto allocation = DispatchProof(module_, selected->at("vtableAllocation"));
                // Decode only the x64 operations observed independently in all
                // supported runtimes. Offsets come from these verified bytes.
                ExpectInstruction(init, 0, {0x80, 0x49}); // or byte [rcx+disp8], mask
                ExpectInstruction(init, 4, {0xe8});
                ExpectInstruction(init, 9, {0x48, 0x89, 0x43}); // mov [rbx+disp8], rax
                ExpectInstruction(init, 16, {0x48, 0x8b, 0x43}); // declaring class
                auto& layout = dispatch_layout_;
                layout.flags = init.at(2);
                layout.interpreted_mask = init.at(3);
                layout.direct = init.at(12);
                layout.klass = init.at(19);
                const auto virtual_store = selected->at("initializer").at("virtualStoreOffset").get<std::size_t>();
                ExpectInstruction(init, virtual_store, {0x48, 0x89, 0x53});
                layout.virtual_pointer = init.at(virtual_store + 3);
                const auto copy = selected->at("initializer").at("pointerCopyOffset").get<std::size_t>();
                ExpectInstruction(init, copy, {0x48, 0x8b, 0x43, static_cast<std::uint8_t>(layout.direct),
                    0x48, 0x89, 0x03, 0x48, 0x89, 0x43});
                layout.mirror = init.at(copy + 10);
                ExpectInstruction(direct, 0, {0xf6, 0x42, static_cast<std::uint8_t>(layout.flags), layout.interpreted_mask, 0x74});
                ExpectInstruction(direct, 6, {0x48, 0x8b, 0x42, static_cast<std::uint8_t>(layout.direct)});
                ExpectInstruction(lookup, 0, {0x0f, 0xb7, 0x4b});
                ExpectInstruction(lookup, 4, {0x49, 0x8b, 0x03, 0x48, 0x83, 0xc1});
                ExpectInstruction(lookup, 11, {0x48, 0x03, 0xc9, 0x48, 0x8b, 0x3c, 0xc8});
                layout.slot = lookup.at(3);
                layout.vtable_method = sizeof(void*);
                ExpectInstruction(allocation, 0, {0x0f, 0xb7, 0x85});
                ExpectInstruction(allocation, 7, {0x48, 0x03, 0xd8, 0x48, 0x8b, 0xd3, 0x48, 0xc1, 0xe2, 0x04,
                    0x48, 0x81, 0xc2});
                layout.vtable_count = InstructionU32(allocation, 3);
                layout.stride = std::size_t{1} << allocation.at(16);
                layout.vtable = InstructionU32(allocation, 20);
                if (configured_offset != 0 || layout.flags >= 128 || !layout.interpreted_mask ||
                    (layout.interpreted_mask & (layout.interpreted_mask - 1)) ||
                    layout.direct >= 128 || layout.direct % alignof(void*) ||
                    layout.virtual_pointer >= 128 || layout.virtual_pointer % alignof(void*) ||
                    layout.mirror != sizeof(void*) || layout.direct == layout.virtual_pointer ||
                    layout.klass % alignof(void*) || layout.slot % alignof(std::uint16_t) ||
                    layout.vtable_count >= 512 || layout.vtable_count % alignof(std::uint16_t) ||
                    layout.vtable >= 512 || layout.vtable % alignof(void*) ||
                    lookup.at(10) * layout.stride != layout.vtable + layout.vtable_method)
                    throw std::runtime_error("Hot dispatch layout failed its field consistency checks");
                dispatch_layout_valid_ = true;
                dispatch_layout_error_.clear();
            }
            if (const auto integers = candidate.find("integers"); integers != candidate.end()) {
                if (!integers->is_object())
                    throw std::runtime_error("IL2CPP candidate profile integers are invalid");
                profile_integers_.clear();
                for (auto it = integers->begin(); it != integers->end(); ++it) {
                    if (!it.value().is_object() || !it.value().contains("value") ||
                        !it.value().at("value").is_number_integer())
                        throw std::runtime_error("IL2CPP candidate profile integer is invalid");
                    profile_integers_.emplace(it.key(), it.value().at("value").get<int>());
                }
            } else if (candidate.at("id").get<std::string>().starts_with("jp-")) {
                // Do not inherit CN/Global object classifiers when an older JP
                // profile has no build-specific integer evidence.
                profile_integers_.clear();
            }
            method_pointer_offset_ = configured_offset;
            matched_profile_id_ = profile_id;
            matched_profile_sha256_ = japanese_process ? module_sha256 : std::string{};
            method_layout_valid_ = true;
            method_layout_error_.clear();
            return true;
        }
        throw std::runtime_error("IL2CPP runtime invoker bytes do not match any supported method entry profile");
    } catch (const std::exception& exception) {
        method_layout_valid_ = false;
        dispatch_layout_valid_ = false;
        method_layout_error_ = exception.what();
        dispatch_layout_error_ = method_layout_error_;
    }
    error = method_layout_error_;
    return false;
}

bool Il2cpp::ValidateHookBody(const void* method, std::string_view key, std::string& error,
                               bool* requires_method_info) const {
    error.clear();
    auto* entry = MethodHookEntry(method, error);
    if (!entry) return false;
    const auto found = hook_bodies_.find(key);
    if (found != hook_bodies_.end()) {
        for (const auto& body : found->second) {
            if (body.profile_id != matched_profile_id_) continue;
            if (matched_profile_id_.starts_with("jp-") && !cabbird::ConstantTimeHexEqual(
                    body.source_sha256, matched_profile_sha256_)) continue;
            if (Matches(entry, module_, body.bytes)) {
                if (requires_method_info) *requires_method_info = body.requires_info;
                return true;
            }
        }
    }
    error = "Native hook body has no matching ABI evidence: " + std::string(key);
    return false;
}
bool Il2cpp::ProfileInteger(std::string_view key, int& value, std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "Profile values require the Game thread"; return false; }
    if (!method_layout_valid_) { error = method_layout_error_; return false; }
    const auto found = profile_integers_.find(key);
    if (found == profile_integers_.end()) { error = "Profile integer is missing: " + std::string(key); return false; }
    value = found->second;
    return true;
}

bool Il2cpp::BindGameThread(std::string& error) {
    error.clear();
    if (!module_) { error = "IL2CPP exports are not bound"; return false; }
    const DWORD current = GetCurrentThreadId();
    const DWORD bound = game_thread_.load(std::memory_order_acquire);
    if (bound) {
        if (bound == current) return true;
        error = "Unity frame callback changed its owning thread";
        return false;
    }
    // Offline CN UnityEngine.Object.CurrentThreadIsMainThread at RVA CFE75F0
    // resolves this exact icall and tail-calls it without managed arguments.
    // Resolving the native icall does not enumerate or invoke managed metadata.
    auto* check = resolve_icall("UnityEngine.Object::CurrentThreadIsMainThread()");
    MEMORY_BASIC_INFORMATION memory{};
    if (!check || !VirtualQuery(check, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
        (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
        error = "Unity main-thread native check is unavailable";
        return false;
    }
    if (!reinterpret_cast<bool(*)()>(check)()) {
        error = "Frame callback is not running on the Unity main thread";
        return false;
    }
    DWORD expected = 0;
    if (!game_thread_.compare_exchange_strong(expected, current, std::memory_order_acq_rel) && expected != current) {
        error = "Unity frame callback changed its owning thread";
        return false;
    }
    return true;
}

bool Il2cpp::IsGameThread() const noexcept {
    return game_thread_.load(std::memory_order_acquire) == GetCurrentThreadId();
}

std::string Il2cpp::MetadataSummary() const {
    if (!IsGameThread()) return "metadata inspection requires the Game thread";
    const auto images = MetadataImages(*this);
    std::string summary = "images=" + std::to_string(images.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        const auto* name = image_get_name ? image_get_name(images[i]) : nullptr;
        if (i >= 12 && !GameplayImage(name)) continue;
        summary += "; ";
        summary += name ? name : "<unnamed>";
        if (image_get_class_count) summary += "=" + std::to_string(image_get_class_count(images[i]));
    }
    return summary;
}

bool Il2cpp::MetadataReady(std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "Metadata initialization requires the Game thread"; return false; }
    for (const auto* image : MetadataImages(*this)) {
        if (!image_get_name || !GameplayImage(image_get_name(image))) continue;
        if (image_get_class_count && image_get_class_count(image) &&
            FindClassInImage("Assembly-CSharp", "Lens.Gameplay.Modules.Azur", "AzurWorld")) return true;
    }
    error = "Gameplay metadata is not ready: " + MetadataSummary();
    return false;
}

bool Il2cpp::GameplayReady(std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "World readiness requires the Game thread"; return false; }
    if (!readiness_world_)
        readiness_world_ = FindClassInImage("Assembly-CSharp", "Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!readiness_world_) { error = "等待游戏世界元数据"; return false; }
    if (!readiness_created_) readiness_created_ = FindField(readiness_world_, "<WorldCreated>k__BackingField", "System.Boolean", true);
    if (!readiness_exiting_) readiness_exiting_ = FindField(readiness_world_, "<IsExiting>k__BackingField", "System.Boolean", true);
    if (!readiness_instance_) readiness_instance_ = FindField(readiness_world_, "m_Instance", "Lens.Gameplay.Modules.Azur.AzurWorld", true);
    if (!readiness_player_) readiness_player_ = FindField(readiness_world_, "<playerMgr>k__BackingField", "Azur.Gameplay.PlayerModule.PlayerManager", true);
    if (!readiness_created_ || !readiness_exiting_ || !readiness_instance_ || !readiness_player_) {
        error = "等待游戏世界生命周期字段"; return false;
    }
    bool created{}, exiting{};
    field_static_get_value(readiness_created_, &created);
    if (!created) { error = "等待进入游戏世界"; return false; }
    field_static_get_value(readiness_exiting_, &exiting);
    if (exiting) { error = "等待游戏世界切换完成"; return false; }
    ManagedObject *instance{}, *player{};
    field_static_get_value(readiness_instance_, &instance);
    field_static_get_value(readiness_player_, &player);
    if (!instance || !player) { error = "等待游戏世界与玩家管理器"; return false; }
    return true;
}

void* Il2cpp::FindClassInImage(std::string_view image_name, std::string_view namespc, std::string_view name) const {
    if (!IsGameThread() || !image_get_name) return nullptr;
    void* match{};
    bool incomplete{};
    for (const auto* image : MetadataImages(*this)) {
        if (!ImageNameMatches(image_get_name(image), image_name)) continue;
        bool ambiguous{},pending{};
        auto* result = ImageClass(image,namespc,name,ambiguous,pending);
        incomplete=incomplete||pending;
        if (ambiguous || (result && match && result != match)) return nullptr;
        if (result) match = result;
    }
    return incomplete?nullptr:match;
}

void* Il2cpp::FindClass(std::string_view namespc, std::string_view name) const {
    if (!IsGameThread()) return nullptr;
    const auto images = MetadataImages(*this);
    // Original 0x180004410 tries Assembly-CSharp before other images. A tool or
    // hot-loader assembly can contain a second class with the same full name.
    // Ambiguity inside the preferred tier still fails closed.
    for (unsigned tier = 0; tier < 2; ++tier) {
        void* match{};
        bool incomplete{};
        for (const auto* image : images) {
            const bool gameplay = image_get_name && GameplayImage(image_get_name(image));
            if (gameplay != (tier == 0)) continue;
            bool ambiguous{},pending{};
            auto* result = ImageClass(image,namespc,name,ambiguous,pending);
            incomplete=incomplete||pending;
            if (ambiguous) return nullptr;
            if (!result) continue;
            if (match && match != result) return nullptr;
            match = result;
        }
        if(incomplete)return nullptr;
        if (match) return match;
    }
    return nullptr;
}

void* Il2cpp::FindClassUnique(std::string_view simple_name) const {
    if (!IsGameThread()) return nullptr;
    if (!image_get_class_count || !image_get_class || !class_get_name) return nullptr;
    const auto images = MetadataImages(*this);
    for (unsigned tier = 0; tier < 2; ++tier) {
        void* match{};
        bool incomplete{};
        for (const auto* image : images) {
            const bool gameplay = image_get_name && GameplayImage(image_get_name(image));
            if (gameplay != (tier == 0)) continue;
            auto& index=IndexFor(image);
            if(index.HasWork())IndexSome(image,index,128);
            if(!index.Complete()){incomplete=true;continue;}
            const auto found=index.simple.find(simple_name);
            if(found==index.simple.end())continue;
            if(found->second.ambiguous||(match&&match!=found->second.klass))return nullptr;
            match=found->second.klass;
        }
        if(incomplete)return nullptr;
        if (match) return match;
    }
    return nullptr;
}

std::string Il2cpp::TypeName(const void* type) const {
    if (!type || !IsGameThread()) return {};
    char* name = type_get_name(type);
    const std::string result = name ? name : "";
    if (name) free_memory(name);
    return result;
}

bool Il2cpp::TypeMatches(const void* type, std::string_view expected) const {
    if (!type || !IsGameThread()) return false;
    if (expected == "@any") return true;
    if (expected != "@ref" && expected != "@enum32" && expected != "@value")
        return TypeName(type) == expected;
    if (type_is_byref(type)) return false;
    auto* klass = class_from_type(type);
    if (!klass) return false;
    if (expected == "@enum32") {
        if (!class_is_enum(klass)) return false;
        const auto base = TypeName(class_enum_basetype(klass));
        return base == "System.Int32" || base == "System.UInt32";
    }
    if (expected == "@value") return class_is_valuetype(klass);
    const auto name = TypeName(type);
    return !class_is_valuetype(klass) && !name.empty() && name.back() != '*';
}

const void* Il2cpp::FindMethod(void* klass, std::string_view name,
                              std::span<const std::string_view> parameters,
                              std::string_view return_type, bool is_static) const {
    if (!IsGameThread()) return nullptr;
    // The nearest declaring class wins; two matching overloads at that level fail.
    for (auto* current = klass; current; current = class_get_parent(current)) {
        const void* match{};
        void* iterator{};
        while (const auto* method = class_get_methods(current, &iterator)) {
            const auto* method_name = method_get_name(method);
            if (!method_name || name != method_name || parameters.size() != method_get_param_count(method)) continue;
            unsigned implementation{};
            if (bool(method_get_flags(method, &implementation) & 0x10u) != is_static) continue;
            if (!TypeMatches(method_get_return_type(method), return_type)) continue;
            bool compatible = true;
            for (unsigned i = 0; i < parameters.size(); ++i) {
                if (!TypeMatches(method_get_param(method, i), parameters[i])) { compatible = false; break; }
            }
            if (!compatible) continue;
            if (match && match != method) return nullptr;
            match = method;
        }
        if (match) return match;
    }
    return nullptr;
}

void* Il2cpp::FindField(void* klass, std::string_view name,
                       std::string_view expected_type, bool is_static) const {
    if (!IsGameThread()) return nullptr;
    for (auto* current = klass; current; current = class_get_parent(current)) {
        void* iterator{};
        while (auto* field = class_get_fields(current, &iterator)) {
            const auto* field_name = field_get_name(field);
            if (!field_name || name != field_name) continue;
            // A hidden field with the wrong shape must not select a base field.
            if (bool(field_get_flags(field) & 0x10u) != is_static ||
                !TypeMatches(field_get_type(field), expected_type)) return nullptr;
            return field;
        }
    }
    return nullptr;
}


ManagedObject* Il2cpp::Invoke(const void* method, void* instance, void** arguments,
                             std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "Managed invocation requires the Game thread"; return nullptr; }
    if (!method) { error = "Managed method is unavailable"; return nullptr; }
    unsigned implementation{};
    const bool is_static = (method_get_flags(method, &implementation) & 0x10u) != 0;
    if (is_static == (instance != nullptr)) { error = "Managed invocation instance does not match method storage"; return nullptr; }
    if (method_get_param_count(method) && !arguments) { error = "Managed invocation arguments are missing"; return nullptr; }
    ManagedObject* exception{};
    auto* value = runtime_invoke(method, instance, arguments, &exception);
    if (exception) {
        ManagedRoot root(*this, exception);
        std::array<char, 4096> message{};
        format_exception(root.Get(), message.data(), static_cast<int>(message.size()));
        message.back() = 0;
        error = message.data();
        if (error.empty()) error = "Managed exception";
        return nullptr;
    }
    return value;
}

std::string Il2cpp::String(ManagedObject* value) const {
    if (!value || !IsGameThread()) return {};
    if (!TypeMatches(class_get_type(object_get_class(value)), "System.String")) return {};
    const auto length = string_length(value);
    if (!length) return {};
    const auto* chars = string_chars(value);
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, chars, length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string output(static_cast<std::size_t>(bytes), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, chars, length, output.data(), bytes, nullptr, nullptr)) return {};
    return output;
}

std::size_t Il2cpp::ArrayLength(ManagedObject* value) const {
    if (!value || !IsGameThread() || class_get_rank(object_get_class(value)) != 1) return 0;
    return array_length(value);
}

ManagedObject* Il2cpp::ArrayElement(ManagedObject* value, std::size_t index, std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "Managed array access requires the Game thread"; return nullptr; }
    if (!value || class_get_rank(object_get_class(value)) != 1 || index >= array_length(value) ||
        index > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
        error = "Managed array index is out of range";
        return nullptr;
    }
    const std::array<std::string_view, 1> parameters{"System.Int32"};
    const auto* method = FindMethod(object_get_class(value), "GetValue", parameters, "System.Object", false);
    std::int32_t element = static_cast<std::int32_t>(index);
    void* args[]{&element};
    return Invoke(method, value, args, error);
}

void* Il2cpp::MethodEntry(const void* method, std::string& error) const {
    error.clear();
    if (!IsGameThread()) { error = "Method entry resolution requires the Game thread"; return nullptr; }
    if (!method) { error = "Managed method is unavailable"; return nullptr; }
    if (!method_layout_valid_) { error = method_layout_error_; return nullptr; }
    void* entry{};
    if (!ReadBytes(static_cast<const std::uint8_t*>(method) + method_pointer_offset_, &entry, sizeof(entry))) {
        error = "Verified method entry field could not be read";
        return nullptr;
    }
    if (!ExecutableInModule(entry, module_)) {
        error = "Method entry is not executable in GameAssembly.dll";
        return nullptr;
    }
    return entry;
}

bool Il2cpp::ResolveMethodDispatch(const void* method, MethodDispatch& dispatch, std::string& error) const {
    return ResolveHookDispatch(method, nullptr, nullptr, dispatch, error);
}

bool Il2cpp::ResolveHookDispatch(const void* method, void* original, void* detour,
                                MethodDispatch& dispatch, std::string& error) const {
    dispatch = {};
    error.clear();
    if (bool(original) != bool(detour)) { error = "Method hook refresh ownership is incomplete"; return false; }
    void* native{};
    if (!detour) native = MethodEntry(method, error);
    else {
        if (!IsGameThread()) { error = "Method dispatch refresh requires the Game thread"; return false; }
        if (!method) { error = "Managed method is unavailable"; return false; }
        if (!method_layout_valid_) { error = method_layout_error_; return false; }
        if (!ExecutableInModule(original, module_) ||
            !ReadBytes(static_cast<const std::uint8_t*>(method) + method_pointer_offset_, &native, sizeof(native)) ||
            (native != detour && !ExecutableInModule(native, module_))) {
            error = "Method dispatch entry no longer belongs to this hook";
            return false;
        }
    }
    if (!native) return false;
    if (!dispatch_layout_valid_) { error = dispatch_layout_error_; return false; }
    const auto* metadata = static_cast<const std::uint8_t*>(method);
    const auto& layout = dispatch_layout_;
    std::uint8_t flags{};
    if (!ReadBytes(metadata + layout.flags, &flags, sizeof(flags))) {
        error = "Verified method dispatch flags could not be read";
        return false;
    }
    if (!(flags & layout.interpreted_mask)) {
        if (detour) { error = "Method dispatch changed from interpreted to AOT"; return false; }
        dispatch.entry = native; return true;
    }
    void* entry{};
    if (!ReadBytes(metadata + layout.direct, &entry, sizeof(entry))) {
        error = "Interpreted method's direct dispatch slot is unreadable";
        return false;
    }
    if (entry == detour && detour) entry = original;
    if (!ExecutableInModule(entry, module_)) {
        error = "Interpreted method's direct dispatch slot is not initialized in GameAssembly.dll";
        return false;
    }
    if (detour && entry != original) {
        error = "Method dispatch effective function changed; owner ABI rebind is required";
        return false;
    }
    dispatch.interpreted = true;
    dispatch.entry = entry;
    auto add = [&](std::size_t offset) {
        void* value{};
        if (!ReadBytes(metadata + offset, &value, sizeof(value))) return false;
        if (value == entry || (detour && value == detour))
            dispatch.slots.push_back(reinterpret_cast<void**>(const_cast<std::uint8_t*>(metadata + offset)));
        return true;
    };
    if (!add(layout.direct) || !add(method_pointer_offset_) || !add(layout.mirror) || !add(layout.virtual_pointer)) {
        dispatch = {};
        error = "Verified method dispatch alias could not be read";
        return false;
    }
    void* klass{};
    std::uint16_t slot{};
    if (!ReadBytes(metadata + layout.klass, &klass, sizeof(klass)) ||
        !ReadBytes(metadata + layout.slot, &slot, sizeof(slot)) || !klass || method_get_class(method) != klass) {
        dispatch = {};
        error = "Method dispatch declaring class or slot did not validate";
        return false;
    }
    dispatch.declaring_class = klass;
    if (slot != UINT16_MAX) {
        const auto* owner = static_cast<const std::uint8_t*>(klass);
        std::uint16_t count{};
        if (!ReadBytes(owner + layout.vtable_count, &count, sizeof(count))) {
            dispatch = {};
            error = "Method dispatch vtable size could not be read";
            return false;
        }
        if (slot < count) {
            auto* address = const_cast<std::uint8_t*>(owner + layout.vtable + slot * layout.stride);
            const void* virtual_method{};
            void* virtual_entry{};
            if (!ReadBytes(address, &virtual_entry, sizeof(virtual_entry)) ||
                !ReadBytes(address + layout.vtable_method, &virtual_method, sizeof(virtual_method))) {
                dispatch = {};
                error = "Method dispatch vtable entry could not be read";
                return false;
            }
            // The index alone is insufficient: never patch a neighbouring or
            // overridden method just because it shares an interpreter thunk.
            if (virtual_method == method && (virtual_entry == entry || (detour && virtual_entry == detour)))
                dispatch.slots.push_back(reinterpret_cast<void**>(address));
        }
    }
    error.clear();
    return true;
}

void* Il2cpp::MethodHookEntry(const void* method, std::string& error) const {
    MethodDispatch dispatch;
    return ResolveMethodDispatch(method, dispatch, error) ? dispatch.entry : nullptr;
}

void* Il2cpp::Attach() const { return module_ ? thread_attach(domain_get()) : nullptr; }
void Il2cpp::Detach(void* thread) const { if (thread && module_) thread_detach(thread); }
}

