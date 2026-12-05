#include "kibo/settings.hpp"
#include <Windows.h>
#include <nlohmann/json.hpp>
#include <fstream>

namespace kibo {
bool Settings::Load(const std::filesystem::path& path, SettingValues& values, std::string& error) {
    try {
        error.clear();
        if (!std::filesystem::exists(path)) return true;
        std::ifstream stream(path, std::ios::binary);
        if (!stream) { error = "Cannot open settings file"; return false; }
        const auto document = nlohmann::json::parse(stream);
        if (!document.is_object() || document.value("schemaVersion", 0) != 1 ||
            !document.contains("values") || !document["values"].is_object()) {
            error = "Settings schema does not match version 1";
            return false;
        }
        SettingValues loaded;
        for (const auto& [key, value] : document["values"].items()) {
            if (value.is_boolean()) loaded.emplace(key, value.get<bool>());
            else if (value.is_number()) loaded.emplace(key, value.get<double>());
            else if (value.is_string()) loaded.emplace(key, value.get<std::string>());
        }
        values = std::move(loaded);
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Settings load failed"; return false; }
}

bool Settings::Save(const std::filesystem::path& path, const SettingValues& values, std::string& error) {
    try {
        error.clear();
        nlohmann::json document{{"schemaVersion", 1}, {"values", nlohmann::json::object()}};
        for (const auto& [key, value] : values)
            std::visit([&](const auto& scalar) { document["values"][key] = scalar; }, value);
        const auto text = document.dump(2) + "\n";
        if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
        const auto staging = path.wstring() + L".tmp";
        std::ofstream stream(std::filesystem::path(staging), std::ios::binary | std::ios::trunc);
        if (!stream) { error = "Cannot create settings file"; return false; }
        stream.write(text.data(), static_cast<std::streamsize>(text.size()));
        stream.flush();
        if (!stream.good()) { error = "Cannot write settings file"; return false; }
        stream.close();
        if (!MoveFileExW(staging.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            error = "Cannot replace settings file (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Settings save failed"; return false; }
}
}
