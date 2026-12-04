#include "cabbird/launcher/configuration.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using cabbird::launcher::AzurPromiliaClient;
using cabbird::launcher::DiscoverLauncherConfiguration;
using cabbird::launcher::GameExecutableName;
using cabbird::launcher::IsAzurPromiliaGameDirectory;
using cabbird::launcher::IsAzurPromiliaLauncherExecutable;
using cabbird::launcher::LauncherConfiguration;
using cabbird::launcher::LauncherDiscoveryOptions;
using cabbird::launcher::LauncherExecutableName;
using cabbird::launcher::LoadLauncherConfiguration;
using cabbird::launcher::SaveLauncherConfiguration;
using Json = nlohmann::json;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("kibo-launcher-japan-test-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void Expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void WriteJson(const std::filesystem::path& path, const Json& value) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("could not create launcher test document");
    output << value.dump(2) << '\n';
    if (!output) throw std::runtime_error("could not write launcher test document");
}

void WriteExecutable(const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("could not create launcher test executable");
    output << "test";
}

void Run(const char* name, void (*test)(), unsigned& failures) {
    try {
        test();
        std::cout << "PASS " << name << '\n';
    } catch (const std::exception& error) {
        ++failures;
        std::cerr << "FAIL " << name << ": " << error.what() << '\n';
    }
}

TemporaryDirectory test_directory;

void TestSchemaV1RemainsReadable() {
    const auto path = test_directory.Path() / "schema-v1.json";
    WriteJson(path, Json{
        {"schemaVersion", 1},
        {"proxy", {{"gameDirectory", "C:/AzurPromilia_Game"}}},
        {"attach", {{"launcherExecutable", "C:/launcher.exe"}}},
    });

    const auto loaded = LoadLauncherConfiguration(path);
    Expect(loaded.loaded, "schema v1 did not load");
    Expect(loaded.configuration.mainland_china.game_directory ==
        std::filesystem::path(L"C:/AzurPromilia_Game"), "schema v1 game path changed");
    Expect(loaded.configuration.mainland_china.launcher_executable ==
        std::filesystem::path(L"C:/launcher.exe"), "schema v1 launcher path changed");
}

void TestSchemaV2WithoutJapanRemainsReadable() {
    const auto path = test_directory.Path() / "schema-v2-without-japan.json";
    WriteJson(path, Json{
        {"schemaVersion", 2},
        {"selectedClient", "global"},
        {"clients", {
            {"mainlandChina", {{"gameDirectory", "C:/CN"}, {"launcherExecutable", "C:/CN/launcher.exe"}}},
            {"global", {{"gameDirectory", "C:/Global"}, {"launcherExecutable", "C:/Global/launcher.exe"}}},
        }},
    });

    const auto loaded = LoadLauncherConfiguration(path);
    Expect(loaded.loaded, "schema v2 without Japan did not load");
    Expect(loaded.configuration.selected_client == AzurPromiliaClient::Global,
        "schema v2 selected client changed");
    Expect(loaded.configuration.global.game_directory ==
        std::filesystem::path(L"C:/Global"), "schema v2 Global path changed");
    Expect(loaded.configuration.japan.game_directory.empty(),
        "schema v2 unexpectedly invented a Japan path");
}

void TestJapanConfigurationRoundTrips() {
    const auto path = test_directory.Path() / "schema-v2-japan.json";
    LauncherConfiguration configuration;
    configuration.selected_client = AzurPromiliaClient::Japan;
    configuration.mainland_china = {
        L"C:/CN/AzurPromilia_Game", L"C:/CN/launcher.exe"};
    configuration.global = {
        L"C:/Global/AzurPromilia_TC_game", L"C:/Global/launcher.exe"};
    configuration.japan = {
        L"D:/YostarGames/AZUPRO_JP",
        L"D:/YostarGames/AZUPRO_JP_Gamelauncher/AZUPRO_JP_Gamelauncher.exe"};

    const auto saved = SaveLauncherConfiguration(path, configuration);
    Expect(saved.Ok(), "Japan configuration did not save");
    const auto loaded = LoadLauncherConfiguration(path);
    Expect(loaded.loaded, "Japan configuration did not load after saving");
    Expect(loaded.configuration.selected_client == AzurPromiliaClient::Japan,
        "Japan selection did not round trip");
    Expect(&loaded.configuration.Selected() == &loaded.configuration.japan,
        "Japan selection did not resolve to the Japan configuration");
    Expect(loaded.configuration.japan.game_directory == configuration.japan.game_directory,
        "Japan game path did not round trip");
    Expect(loaded.configuration.japan.launcher_executable == configuration.japan.launcher_executable,
        "Japan launcher path did not round trip");
    Expect(loaded.configuration.mainland_china.game_directory == configuration.mainland_china.game_directory,
        "Mainland China path changed while saving Japan");
    Expect(loaded.configuration.global.game_directory == configuration.global.game_directory,
        "Global path changed while saving Japan");
}

void TestJapaneseInstallationDiscovery() {
    const auto install_root = test_directory.Path() / "YostarGames";
    const auto game_directory = install_root / "AZUPRO_JP";
    const auto launcher_executable = install_root / "AZUPRO_JP_Gamelauncher" /
        "AZUPRO_JP_Gamelauncher.exe";
    WriteExecutable(game_directory / "AzurPromiliaJP.exe");
    WriteExecutable(launcher_executable);
    Expect(GameExecutableName(AzurPromiliaClient::Japan) == L"AzurPromiliaJP.exe",
        "Japanese game executable name is incorrect");
    Expect(LauncherExecutableName(AzurPromiliaClient::Japan) ==
        L"AZUPRO_JP_Gamelauncher.exe", "Japanese launcher executable name is incorrect");
    Expect(IsAzurPromiliaGameDirectory(game_directory, AzurPromiliaClient::Japan),
        "Japanese game directory was rejected");
    Expect(!IsAzurPromiliaGameDirectory(game_directory),
        "Japanese game directory was accepted as Mainland China");
    Expect(IsAzurPromiliaLauncherExecutable(
        launcher_executable, AzurPromiliaClient::Japan),
        "Japanese launcher executable was rejected");

    LauncherDiscoveryOptions options;
    options.client = AzurPromiliaClient::Japan;
    options.search_roots.push_back(install_root);
    options.include_system_locations = false;
    options.allow_unpaired_game_discovery = true;

    const auto discovered = DiscoverLauncherConfiguration({}, options);
    Expect(discovered.game_directory == game_directory,
        "Japanese game directory was not discovered");
    Expect(discovered.launcher_executable == launcher_executable,
        "Japanese launcher executable was not discovered");
}

void TestGlobalInstallationDiscovery() {
    const auto install_root = test_directory.Path() / "AzurPromilia_TC";
    const auto game_directory = install_root / "AzurPromilia_TC_game";
    const auto launcher_executable = install_root / "0.6.2.2" / "launcher.exe";
    WriteExecutable(game_directory / "AzurPromilia.exe");
    WriteExecutable(launcher_executable);

    LauncherDiscoveryOptions options;
    options.client = AzurPromiliaClient::Global;
    options.search_roots.push_back(test_directory.Path());
    options.include_system_locations = false;
    options.allow_unpaired_game_discovery = true;

    const auto discovered = DiscoverLauncherConfiguration({}, options);
    Expect(discovered.game_directory == game_directory,
        "Global game directory was not discovered");
    Expect(discovered.launcher_executable == launcher_executable,
        "Global launcher executable was not discovered");
}

}  // namespace

int main() {
    unsigned failures{};
    Run("schema v1 compatibility", TestSchemaV1RemainsReadable, failures);
    Run("schema v2 without Japan compatibility", TestSchemaV2WithoutJapanRemainsReadable, failures);
    Run("Japan configuration round trip", TestJapanConfigurationRoundTrips, failures);
    Run("Japanese installation discovery", TestJapaneseInstallationDiscovery, failures);
    Run("Global installation discovery", TestGlobalInstallationDiscovery, failures);
    return failures == 0 ? 0 : 1;
}
