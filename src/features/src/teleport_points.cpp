#include "kibo/teleport_points.hpp"
#include <Windows.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace kibo {
namespace {
using Json = nlohmann::json;
using Position = TeleportPoints::Position;
namespace fs = std::filesystem;
constexpr std::uintmax_t maximum_file_size = 4 * 1024 * 1024;
constexpr std::size_t maximum_points = 10000;

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
std::wstring Wide(std::string_view text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) Fail("Text is too long");
    const auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!size) Fail("Text is not valid UTF-8");
    std::wstring result(size, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size) != size)
        Fail("Cannot decode UTF-8 text");
    return result;
}
std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (!size) Fail("Filename is not valid Unicode");
    std::string result(size, '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr) != size)
        Fail("Cannot encode filename");
    return result;
}
std::wstring Lower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) -> wchar_t { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c; });
    return value;
}
bool SamePath(const fs::path& a, const fs::path& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}
bool Reparse(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return false;
        Fail("Cannot inspect point path (" + std::to_string(code) + ")");
    }
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
std::string Trim(std::string value) {
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}
bool ValidPosition(const Position& position) {
    const auto valid = [](double value) { return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max(); };
    return valid(position.x) && valid(position.y) && valid(position.z);
}
struct Point { std::string name; Position position; };
struct PointFile {
    fs::path path;
    std::string id, name, source, format;
    std::vector<Point> points;
};
Json Serialize(const PointFile& file) {
    Json points = Json::array();
    for (const auto& point : file.points) {
        const auto& p = point.position;
        points.push_back({{"name", point.name}, {"x", p.x}, {"y", p.y}, {"z", p.z}, {"scene", p.scene}});
    }
    const bool editable = file.source != "root";
    return {{"id", file.id}, {"name", file.name}, {"custom", editable}, {"deletable", editable},
            {"source", file.source}, {"format", file.format}, {"points", std::move(points)}};
}
double Number(const std::string& text) {
    std::istringstream stream(text); stream.imbue(std::locale::classic());
    double value{}; stream >> value;
    if (!stream || (stream >> std::ws, !stream.eof()) || !std::isfinite(value)) Fail("Invalid point coordinate");
    return value;
}
std::vector<Point> ParseText(const std::string& text, const std::string& name) {
    Position position{}; bool x{}, y{}, z{};
    std::istringstream lines(text); std::string line;
    while (std::getline(lines, line)) {
        line = Trim(std::move(line));
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        const auto key = Trim(line.substr(0, equals)), value = Trim(line.substr(equals + 1));
        if (key == "x") { position.x = Number(value); x = true; }
        else if (key == "y") { position.y = Number(value); y = true; }
        else if (key == "z") { position.z = Number(value); z = true; }
        else if (key == "scene") {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), position.scene);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) Fail("Invalid point scene");
        }
    }
    if (!x || !y || !z || !ValidPosition(position)) Fail("Point file requires finite x, y and z coordinates");
    return {{name, position}};
}
Point ParsePoint(const Json& value, const std::string& fallback) {
    if (!value.is_object()) Fail("JSON point must be an object");
    const Json* coordinates = &value;
    for (const auto* key : {"position", "pos"}) if (value.contains(key)) { coordinates = &value.at(key); break; }
    Position position{};
    if (coordinates->is_array() && coordinates->size() == 3) {
        for (const auto& coordinate : *coordinates) if (!coordinate.is_number()) Fail("JSON point coordinates must be numeric");
        position.x = coordinates->at(0).get<double>(); position.y = coordinates->at(1).get<double>(); position.z = coordinates->at(2).get<double>();
    } else if (coordinates->is_object()) {
        for (const auto* key : {"x", "y", "z"})
            if (!coordinates->contains(key) || !coordinates->at(key).is_number()) Fail("JSON point requires numeric x, y and z");
        position.x = coordinates->at("x").get<double>(); position.y = coordinates->at("y").get<double>(); position.z = coordinates->at("z").get<double>();
    } else Fail("JSON point position must have three coordinates");
    const Json* scene{};
    if (value.contains("scene")) scene = &value.at("scene");
    else if (value.contains("sceneId")) scene = &value.at("sceneId");
    if (scene) {
        if (!scene->is_number_integer()) Fail("JSON point scene must be an integer");
        if (scene->is_number_unsigned()) {
            const auto number = scene->get<std::uint64_t>();
            if (number > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) Fail("JSON point scene is outside int32 range");
            position.scene = static_cast<std::int32_t>(number);
        } else {
            const auto number = scene->get<std::int64_t>();
            if (number < std::numeric_limits<std::int32_t>::min() || number > std::numeric_limits<std::int32_t>::max()) Fail("JSON point scene is outside int32 range");
            position.scene = static_cast<std::int32_t>(number);
        }
    }
    if (!ValidPosition(position)) Fail("JSON point coordinates are outside the finite float range");
    return {value.value("name", fallback), position};
}
std::vector<Point> ParseJson(const std::string& text, std::string& name) {
    const auto document = Json::parse(text);
    const Json* list = &document;
    if (document.is_object()) {
        name = document.value("name", name);
        if (document.contains("points")) list = &document.at("points");
        else return {ParsePoint(document, name)};
    }
    if (!list->is_array()) Fail("JSON point list must be an array");
    if (list->empty() || list->size() > maximum_points) Fail("JSON point list has an invalid number of entries");
    std::vector<Point> points; points.reserve(list->size());
    for (std::size_t index = 0; index < list->size(); ++index)
        points.push_back(ParsePoint(list->at(index), name + " " + std::to_string(index + 1)));
    return points;
}
std::string ReadFile(const fs::path& path) {
    const auto size = fs::file_size(path);
    if (size > maximum_file_size) Fail("Point file exceeds 4 MiB");
    std::ifstream stream(path, std::ios::binary);
    if (!stream) Fail("Cannot open point file");
    std::string text(static_cast<std::size_t>(size), '\0');
    stream.read(text.data(), static_cast<std::streamsize>(size));
    if (!stream || stream.gcount() != static_cast<std::streamsize>(size)) Fail("Cannot read complete point file");
    if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
    return text;
}
void AtomicWrite(const fs::path& path, const std::string& text) {
    static std::atomic<unsigned long> sequence{};
    fs::path staging;
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (unsigned retry = 0; retry < 32; ++retry) {
        staging = path.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence);
        handle = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (handle != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) Fail("Cannot create point staging file (" + std::to_string(GetLastError()) + ")");
    }
    if (handle == INVALID_HANDLE_VALUE) Fail("Cannot allocate point staging file");
    DWORD written{};
    const bool good = WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() && FlushFileBuffers(handle);
    const auto write_error = GetLastError();
    CloseHandle(handle);
    if (!good) { DeleteFileW(staging.c_str()); Fail("Cannot write point file (" + std::to_string(write_error) + ")"); }
    if (!MoveFileExW(staging.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const auto code = GetLastError(); DeleteFileW(staging.c_str()); Fail("Cannot replace point file (" + std::to_string(code) + ")");
    }
}
}

struct TeleportPoints::Impl {
    explicit Impl(fs::path runtime_root) : root(std::move(runtime_root)) {}
    fs::path root, canonical_root;
    mutable std::mutex mutex;
    std::vector<PointFile> files;
    Json snapshot{{"ready", false}, {"error", ""}, {"warnings", Json::array()}, {"files", Json::array()}};

    void Root() {
        if (root.empty()) Fail("Teleport-point runtime directory is empty");
        root = fs::absolute(root).lexically_normal();
        fs::create_directories(root);
        if (!fs::is_directory(root)) Fail("Teleport-point runtime path is not a directory");
        canonical_root = fs::canonical(root);
    }
    fs::path Directory(std::string_view source, bool create) {
        const auto path = root / Wide(source);
        if (Reparse(path)) Fail("Point directories cannot be links or reparse points");
        if (!fs::exists(path)) { if (!create) return {}; fs::create_directory(path); }
        if (!fs::is_directory(path)) Fail("Point path is not a directory");
        const auto resolved = fs::canonical(path);
        if (!SamePath(resolved.parent_path(), canonical_root)) Fail("Point directory leaves the runtime directory");
        return resolved;
    }
    fs::path ValidateFile(const fs::path& path, const fs::path& directory) {
        if (Reparse(path) || !fs::is_regular_file(path)) Fail("Point file must be a regular file without reparse points");
        const auto resolved = fs::canonical(path);
        if (!SamePath(resolved.parent_path(), directory)) Fail("Point file leaves its allowed directory");
        return resolved;
    }
    bool Refresh(std::string& error) {
        error.clear();
        try {
            Root(); const auto tp = Directory("tp", true), custom = Directory("custom", false);
            std::vector<PointFile> found; Json warnings = Json::array();
            const auto scan = [&](const fs::path& directory, const std::string& source) {
                if (directory.empty()) return;
                for (const auto& entry : fs::directory_iterator(directory)) {
                    const auto extension = Lower(entry.path().extension().wstring());
                    if (extension != L".tp" && extension != L".json") continue;
                    try {
                        const auto path = ValidateFile(entry.path(), directory);
                        const auto filename = Utf8(path.filename().wstring());
                        PointFile file{path, source + "/" + filename, Utf8(path.stem().wstring()), source, extension == L".tp" ? "tp" : "json", {}};
                        const auto text = ReadFile(path);
                        file.points = extension == L".tp" ? ParseText(text, file.name) : ParseJson(text, file.name);
                        found.push_back(std::move(file));
                    } catch (const std::exception& failure) {
                        // root also contains settings/catalog JSON unrelated to
                        // teleport points; ignore those instead of alarming UI.
                        if (source != "root") warnings.push_back(Utf8(entry.path().filename().wstring()) + ": " + failure.what());
                    }
                }
            };
            scan(tp, "tp"); scan(custom, "custom"); scan(canonical_root, "root");
            std::sort(found.begin(), found.end(), [](const PointFile& a, const PointFile& b) {
                const auto rank = [](const std::string& source) { return source == "tp" ? 0 : source == "custom" ? 1 : 2; };
                return rank(a.source) != rank(b.source) ? rank(a.source) < rank(b.source) : a.id < b.id;
            });
            Json serialized = Json::array(); for (const auto& file : found) serialized.push_back(Serialize(file));
            files = std::move(found);
            snapshot = {{"ready", true}, {"error", ""}, {"warnings", std::move(warnings)}, {"files", std::move(serialized)}};
            return true;
        } catch (const std::exception& failure) {
            error = failure.what(); snapshot["ready"] = false; snapshot["error"] = error; return false;
        }
    }
};

TeleportPoints::TeleportPoints(fs::path runtime_root) : impl_(std::make_unique<Impl>(std::move(runtime_root))) {}
TeleportPoints::~TeleportPoints() = default;
bool TeleportPoints::Refresh(std::string& error) {
    std::lock_guard lock(impl_->mutex); return impl_->Refresh(error);
}
bool TeleportPoints::SafeName(std::string_view name, std::string& sanitized, std::string& error) {
    sanitized.clear(); error.clear();
    try {
        auto wide = Wide(name);
        for (auto& character : wide)
            if (character < 32 || std::wstring_view(L"<>:\"/\\|?*").find(character) != std::wstring_view::npos) character = L'_';
        while (!wide.empty() && (wide.back() == L'.' || wide.back() == L' ')) wide.pop_back();
        while (!wide.empty() && wide.front() == L' ') wide.erase(wide.begin());
        if (wide.empty()) Fail("Point name cannot be empty");
        if (wide.size() > 120) {
            wide.resize(120);
            if (wide.back() >= 0xD800 && wide.back() <= 0xDBFF) wide.pop_back();
            while (!wide.empty() && (wide.back() == L'.' || wide.back() == L' ')) wide.pop_back();
        }
        auto device = Lower(wide.substr(0, wide.find(L'.')));
        const bool port_digit = device.size() == 4 && ((device.back() >= L'1' && device.back() <= L'9') ||
            device.back() == L'\u00B9' || device.back() == L'\u00B2' || device.back() == L'\u00B3');
        if (device == L"con" || device == L"prn" || device == L"aux" || device == L"nul" || device == L"conin$" || device == L"conout$" ||
            (port_digit && (device.starts_with(L"com") || device.starts_with(L"lpt")))) wide.insert(wide.begin(), L'_');
        sanitized = Utf8(wide); return true;
    } catch (const std::exception& failure) { error = failure.what(); return false; }
}
bool TeleportPoints::Save(std::string_view name, const Position& position, std::string& error, std::string* saved_id) {
    std::lock_guard lock(impl_->mutex); error.clear(); if (saved_id) saved_id->clear();
    try {
        if (!ValidPosition(position)) Fail("Current point coordinates must be finite and fit a world float");
        std::string safe;
        if (!SafeName(name, safe, error)) return false;
        impl_->Root(); const auto directory = impl_->Directory("tp", true);
        const auto path = directory / (Wide(safe) + L".tp");
        if (fs::exists(path)) impl_->ValidateFile(path, directory);
        else if (Reparse(path)) Fail("Point target cannot be a reparse point");
        // Original 0x1800A9280 format, including three decimal places and scene.
        std::ostringstream text; text.imbue(std::locale::classic());
        text << "# Kibo Azur - teleport point\n" << std::fixed << std::setprecision(3)
             << "x=" << position.x << "\ny=" << position.y << "\nz=" << position.z << "\nscene=" << position.scene << '\n';
        AtomicWrite(path, text.str());
        if (saved_id) *saved_id = "tp/" + safe + ".tp";
        return impl_->Refresh(error);
    } catch (const std::exception& failure) { error = failure.what(); return false; }
}
bool TeleportPoints::Delete(std::string_view id, std::string& error) {
    std::lock_guard lock(impl_->mutex); error.clear();
    try {
        const auto found = std::find_if(impl_->files.begin(), impl_->files.end(), [&](const PointFile& file) { return file.id == id; });
        if (found == impl_->files.end()) Fail("Point file is no longer listed; refresh before deleting");
        if (found->source != "tp" && found->source != "custom") Fail("Root point files are read-only");
        if (!SamePath(fs::canonical(impl_->root), impl_->canonical_root)) Fail("Runtime directory changed; refresh before deleting");
        const auto directory = impl_->Directory(found->source, false);
        if (directory.empty()) Fail("Point directory no longer exists");
        const auto path = impl_->ValidateFile(found->path, directory);
        // Delete one verified file only. IDs never become caller-controlled paths.
        if (!DeleteFileW(path.c_str())) Fail("Cannot delete point file (" + std::to_string(GetLastError()) + ")");
        return impl_->Refresh(error);
    } catch (const std::exception& failure) { error = failure.what(); return false; }
}
bool TeleportPoints::Resolve(std::string_view id, std::size_t point, Position& position, std::string& error) const {
    std::lock_guard lock(impl_->mutex); error.clear();
    const auto found = std::find_if(impl_->files.begin(), impl_->files.end(), [&](const PointFile& file) { return file.id == id; });
    if (found == impl_->files.end()) { error = "Point file is no longer listed; refresh before teleporting"; return false; }
    if (point >= found->points.size()) { error = "Point index is outside the cached file"; return false; }
    position = found->points[point].position; return true;
}
Json TeleportPoints::Snapshot() const {
    std::lock_guard lock(impl_->mutex); return impl_->snapshot;
}
}
