cmake_minimum_required(VERSION 3.25)
set(KIBO_RELEASE_VERSION "1.0.0" CACHE STRING "Release version used to configure Kibo")
include(cmake/kibo_version.cmake)
kibo_resolve_version("${KIBO_RELEASE_VERSION}" KIBO_PROJECT_VERSION KIBO_VERSION_STRING)
project(Kibo VERSION "${KIBO_PROJECT_VERSION}" LANGUAGES C CXX)
include(CTest)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The payload requires Windows x64")
endif()
enable_language(RC)
configure_file(cmake/product.rc.in "${CMAKE_CURRENT_BINARY_DIR}/generated/product.rc" @ONLY)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
set(KIBO_EMBEDDED_ICON "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_icon.hpp")
add_custom_command(OUTPUT "${KIBO_EMBEDDED_ICON}"
    COMMAND ${CMAKE_COMMAND} "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/assets/kibo-logo.png"
        "-DOUTPUT=${KIBO_EMBEDDED_ICON}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedIcon.cmake"
    DEPENDS assets/kibo-logo.png cmake/EmbedIcon.cmake VERBATIM)
add_library(kibo_branding STATIC src/product_icon.cpp)
target_include_directories(kibo_branding PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(kibo_branding PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(kibo_branding PRIVATE d3d11 windowscodecs ole32)
if(MSVC)
    target_compile_options(kibo_branding PRIVATE /W4 /EHsc /utf-8 /Zc:threadSafeInit-)
endif()
include(FetchContent)
FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9b.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(minhook
    URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(imgui minhook nlohmann_json)
add_library(kibo_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(kibo_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(kibo_imgui PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
file(GLOB KIBO_LUA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/lua/*.lua")
file(GLOB KIBO_FEATURE_CATALOGS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*_catalog.json")
set(KIBO_EMBEDDED_LUA "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_lua.hpp")
set(KIBO_EMBEDDED_FEATURES "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_features.hpp")
add_custom_command(OUTPUT "${KIBO_EMBEDDED_LUA}"
    COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src/lua"
        "-DOUTPUT=${KIBO_EMBEDDED_LUA}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedLua.cmake"
    DEPENDS ${KIBO_LUA_SOURCES} cmake/EmbedLua.cmake cmake/EmbedBytes.cmake VERBATIM)
add_custom_command(OUTPUT "${KIBO_EMBEDDED_FEATURES}"
    COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src/features"
        "-DOUTPUT=${KIBO_EMBEDDED_FEATURES}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedFeatures.cmake"
    DEPENDS ${KIBO_FEATURE_CATALOGS} cmake/EmbedFeatures.cmake cmake/EmbedBytes.cmake VERBATIM)
add_custom_target(kibo_resources DEPENDS "${KIBO_EMBEDDED_ICON}" "${KIBO_EMBEDDED_LUA}" "${KIBO_EMBEDDED_FEATURES}")
add_dependencies(kibo_branding kibo_resources)
add_library(kibo_payload SHARED
    src/compat/bootstrap.cpp src/compat/manual_map_exception.cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/product.rc"
    launcher/src/repository/artifact_crypto.cpp
    src/il2cpp.cpp src/lua_bridge.cpp src/native_hooks.cpp src/log.cpp src/telemetry.cpp
    src/application.cpp src/settings.cpp src/render.cpp src/hotkeys.cpp src/menu_input_guard.cpp src/game_snapshot.cpp src/teleport_points.cpp src/skin_records.cpp
    src/features/battle.cpp src/features/movement.cpp src/features/world.cpp
    src/features/story.cpp src/features/world_dorm.cpp src/features/world_wardrobe.cpp
    src/features/world_map.cpp src/features/world_puzzle.cpp src/features/world_pickup.cpp
    src/features/catch.cpp)
target_include_directories(kibo_payload PRIVATE include launcher/include "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(kibo_payload PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
    IMGUI_IMPL_WIN32_DISABLE_GAMEPAD KIBO_VERSION_STRING="${KIBO_VERSION_STRING}")
target_link_libraries(kibo_payload PRIVATE kibo_branding kibo_imgui minhook nlohmann_json::nlohmann_json
    d3d11 dxgi dxguid user32 gdi32 imm32 winhttp bcrypt shell32)
set_target_properties(kibo_payload PROPERTIES OUTPUT_NAME "Kibo.Core" PREFIX "")
if(MSVC)
    foreach(target kibo_payload kibo_imgui)
        target_compile_options(${target} PRIVATE /Zc:threadSafeInit- /utf-8 /EHsc)
    endforeach()
    target_compile_options(kibo_payload PRIVATE /W4)
    target_link_options(kibo_payload PRIVATE /EXPORT:KiboManualMapCxxThrow)
    target_link_options(kibo_payload PRIVATE "/PDBALTPATH:$<TARGET_PDB_FILE_NAME:kibo_payload>")
endif()
file(GLOB KIBO_COMPATIBILITY_PROFILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*.compatibility.profile.json")
add_custom_target(kibo_profiles)
foreach(profile IN LISTS KIBO_COMPATIBILITY_PROFILES)
    add_custom_command(TARGET kibo_profiles POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:kibo_payload>/profile"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${profile}" "$<TARGET_FILE_DIR:kibo_payload>/profile/"
        VERBATIM)
endforeach()
add_dependencies(kibo_payload kibo_profiles kibo_resources)
include(cmake/Launcher.cmake)
if(BUILD_TESTING)
    add_executable(kibo_launcher_configuration_test EXCLUDE_FROM_ALL
        launcher/tests/configuration_test.cpp
        launcher/src/launcher/configuration.cpp
        launcher/src/render/dx11/liquid_glass.cpp
        launcher/src/ui/cabbird_ui_theme.cpp
        launcher/src/i18n/i18n.cpp
        ${CABBIRD_GLASS_SHADER_HEADERS})
    target_include_directories(kibo_launcher_configuration_test PRIVATE
        "${CABBIRD_GENERATED_DIR}" "${KIBO_LAUNCHER_SOURCE_DIR}/include" include)
    target_compile_definitions(kibo_launcher_configuration_test PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(kibo_launcher_configuration_test PRIVATE /utf-8)
    target_link_libraries(kibo_launcher_configuration_test PRIVATE
        kibo_imgui nlohmann_json::nlohmann_json
        d3d11 dxgi dxguid dwmapi dcomp d3dcompiler advapi32)
    add_test(NAME kibo_launcher_configuration_test COMMAND kibo_launcher_configuration_test)
endif()
install(TARGETS kibo_payload RUNTIME DESTINATION Kibo COMPONENT GameRuntime LIBRARY DESTINATION Kibo COMPONENT GameRuntime)
install(FILES ${KIBO_COMPATIBILITY_PROFILES} DESTINATION Kibo/profile COMPONENT GameRuntime)
install(DIRECTORY tools/release_bot tools/craft_bot DESTINATION Kibo/tools COMPONENT GameRuntime)

install(FILES README.md LICENSE NOTICE DESTINATION Kibo COMPONENT GameRuntime)
install(FILES third_party/licenses/Cabbird-NOTICE.txt
    DESTINATION Kibo/third_party/licenses COMPONENT GameRuntime)
install(FILES assets/kibo-logo.png DESTINATION Kibo/assets COMPONENT GameRuntime)
install(FILES "${imgui_SOURCE_DIR}/LICENSE.txt" DESTINATION Kibo/third_party/licenses RENAME imgui-LICENSE.txt COMPONENT GameRuntime)
install(FILES "${minhook_SOURCE_DIR}/LICENSE.txt" DESTINATION Kibo/third_party/licenses RENAME minhook-LICENSE.txt COMPONENT GameRuntime)
install(FILES "${nlohmann_json_SOURCE_DIR}/LICENSE.MIT" DESTINATION Kibo/third_party/licenses RENAME nlohmann-json-LICENSE.MIT COMPONENT GameRuntime)
if(MSVC)
    install(FILES "$<TARGET_PDB_FILE:kibo_payload>" DESTINATION symbols COMPONENT Symbols)
endif()
