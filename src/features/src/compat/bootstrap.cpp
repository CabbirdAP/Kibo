#include "cabbird/core_api.h"
#include "kibo/application.hpp"
#include "kibo/render.hpp"
#include "kibo/logger.hpp"
#include "kibo/product.hpp"
#include "kibo/telemetry.hpp"
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>

namespace {
class Handle {
public:
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
struct Session {
    explicit Session(const CabbirdStartInfo& info, uint64_t sequence)
        : runtime_root(info.runtime_root ? info.runtime_root : L""),
          log_directory(info.log_directory ? info.log_directory : L""),
          generation(sequence), telemetry(kibo::LoadTelemetryOptions(runtime_root)),
          application(runtime_root) {
        stop.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop.value) throw std::system_error(GetLastError(), std::system_category());
        if (info.external_stop_event && !DuplicateHandle(GetCurrentProcess(), info.external_stop_event,
                GetCurrentProcess(), &external_stop.value, SYNCHRONIZE, FALSE, 0))
            throw std::system_error(GetLastError(), std::system_category());
        application.SetRenderer(&render);
        application.SetTelemetry(&telemetry);
        application.SetStopHandler([](void* self) { static_cast<Session*>(self)->RequestStop(); }, this);
        application.SetLogSink(logger.Sink());
        render.SetLogSink(logger.Sink());
    }
    void RequestStop() noexcept {
        auto current = state.load();
        while (current < CABBIRD_RUNTIME_STATE_STOP_REQUESTED &&
               !state.compare_exchange_weak(current, CABBIRD_RUNTIME_STATE_STOP_REQUESTED)) { }
        SetEvent(stop.value);
    }
    bool StopRequested(DWORD timeout) const noexcept {
        HANDLE events[]{stop.value, external_stop.value};
        const auto result = WaitForMultipleObjects(external_stop.value ? 2 : 1, events, FALSE, timeout);
        return result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1;
    }
    void WriteError(std::string_view text) noexcept { logger.Write(kibo::LogLevel::error, text); }
    void Run() noexcept {
        bool failed = false;
        try {
            logger.Initialize(log_directory.empty() ?
                (runtime_root.empty() ? std::filesystem::path{} : runtime_root / L"logs") : log_directory);
            logger.Write(kibo::LogLevel::info, std::string("Kibo ") + kibo::product::version + " started");
            logger.Flush(true);
            uint32_t initial = CABBIRD_RUNTIME_STATE_BOOTSTRAPPING;
            state.compare_exchange_strong(initial, CABBIRD_RUNTIME_STATE_AWAITING_GAME_READINESS);
            HMODULE game_assembly{};
            while (!StopRequested(25)) {
                game_assembly = GetModuleHandleW(L"GameAssembly.dll");
                if (game_assembly) break;
            }
            if (game_assembly && !StopRequested(0)) {
                std::string error;
                if (!application.Bind(game_assembly, error)) {
                    WriteError(error);
                    last_error.store(ERROR_DLL_INIT_FAILED);
                    failed = true;
                } else if (!render.Start(
                        [](void* self) { static_cast<Session*>(self)->application.OnGameFrame(); },
                        [](void* self) { static_cast<Session*>(self)->application.Draw(); }, this, error)) {
                    WriteError(error);
                    last_error.store(ERROR_DLL_INIT_FAILED);
                    failed = true;
                } else {
                    const auto region = application.DetectedClientRegion();
                    if (region != "unknown") telemetry.SetClientRegion(region);
                    telemetry_worker = std::jthread([this](std::stop_token st) { telemetry.Run(st); });
                    while (!StopRequested(20)) {
                        application.WorkerTick();
                        render.WakeGameThread();
                        logger.Flush();
                        if (application.Ready()) {
                            uint32_t expected = CABBIRD_RUNTIME_STATE_AWAITING_GAME_READINESS;
                            if (state.compare_exchange_strong(expected, CABBIRD_RUNTIME_STATE_RUNNING))
                                logger.Write(kibo::LogLevel::info, "Core running");
                        }
                    }
                }
            }
        } catch (const std::exception& exception) {
            WriteError(exception.what());
            last_error.store(ERROR_UNHANDLED_EXCEPTION);
            failed = true;
        } catch (...) {
            WriteError("Unhandled runtime exception");
            last_error.store(ERROR_UNHANDLED_EXCEPTION);
            failed = true;
        }
        state.store(CABBIRD_RUNTIME_STATE_STOPPING_PLUGINS);
        application.RequestStop();
        // The game thread owns patched game state. Keep the image and callbacks alive
        // until it has restored that state; WaitForStop exposes a caller-chosen timeout.
        ULONGLONG next_flush{};
        while (!application.Stopped()) {
            render.WakeGameThread();
            if (GetTickCount64() >= next_flush) {
                try {
                    application.WorkerTick();
                    logger.Flush();
                }
                catch (...) { last_error.store(ERROR_WRITE_FAULT); }
                next_flush = GetTickCount64() + 100;
            }
            Sleep(10);
        }
        state.store(CABBIRD_RUNTIME_STATE_STOPPING_SERVICES);
        telemetry_worker.request_stop();
        if (telemetry_worker.joinable()) telemetry_worker.join();
        render.Stop();
        try { application.WorkerTick(); }
        catch (...) { last_error.store(ERROR_WRITE_FAULT); failed = true; }
        logger.Write(failed ? kibo::LogLevel::error : kibo::LogLevel::info,
            failed ? "Core stopped after an error" : "Core stopped");
        logger.Flush(true);
        state.store(failed ? CABBIRD_RUNTIME_STATE_FAILED : CABBIRD_RUNTIME_STATE_STOPPED);
    }
    std::filesystem::path runtime_root;
    std::filesystem::path log_directory;
    uint64_t generation{};
    Handle stop, external_stop, worker;
    std::atomic<uint32_t> state{CABBIRD_RUNTIME_STATE_BOOTSTRAPPING};
    std::atomic<uint32_t> last_error{};
    kibo::Logger logger;
    kibo::TelemetryClient telemetry;
    std::jthread telemetry_worker;
    kibo::Application application;
    kibo::RenderBridge render;
};
SRWLOCK session_lock = SRWLOCK_INIT;
// Allocated outside DllMain. The last completed session is retained for GetState.
std::shared_ptr<Session>* current_session{};
uint64_t next_generation{};
struct ExclusiveLock {
    ExclusiveLock() { AcquireSRWLockExclusive(&session_lock); }
    ~ExclusiveLock() { ReleaseSRWLockExclusive(&session_lock); }
};
std::shared_ptr<Session> Snapshot() {
    AcquireSRWLockShared(&session_lock);
    auto result = current_session ? *current_session : std::shared_ptr<Session>{};
    ReleaseSRWLockShared(&session_lock);
    return result;
}
DWORD WINAPI Worker(void* context) {
    std::unique_ptr<std::shared_ptr<Session>> owner(static_cast<std::shared_ptr<Session>*>(context));
    (*owner)->Run();
    return ERROR_SUCCESS;
}
}

extern "C" __declspec(dllexport) DWORD WINAPI KiboStart(const CabbirdStartInfo* info) {
    if (!info) return ERROR_INVALID_PARAMETER;
    if (info->struct_size < CABBIRD_START_INFO_V1_SIZE) return ERROR_INSUFFICIENT_BUFFER;
    if (info->bootstrap_abi_version != CABBIRD_BOOTSTRAP_ABI_VERSION) return ERROR_REVISION_MISMATCH;
    if (info->flags) return ERROR_INVALID_FLAGS;
    if (info->bootstrap_type > CABBIRD_BOOTSTRAP_TYPE_EXTERNAL) return ERROR_INVALID_PARAMETER;
    try {
        ExclusiveLock lock;
        if (current_session && *current_session &&
            WaitForSingleObject((*current_session)->worker.value, 0) != WAIT_OBJECT_0)
            return ERROR_ALREADY_INITIALIZED;
        auto session = std::make_shared<Session>(*info, next_generation + 1);
        if (!current_session) current_session = new std::shared_ptr<Session>;
        auto argument = std::make_unique<std::shared_ptr<Session>>(session);
        session->worker.value = CreateThread(nullptr, 0, Worker, argument.get(), 0, nullptr);
        if (!session->worker.value) return GetLastError();
        argument.release();
        *current_session = std::move(session);
        ++next_generation;
        return ERROR_SUCCESS;
    } catch (const std::system_error& error) {
        return static_cast<DWORD>(error.code().value());
    } catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}
extern "C" __declspec(dllexport) DWORD WINAPI KiboRequestStop() {
    try {
        const auto session = Snapshot();
        if (!session) return ERROR_NOT_READY;
        session->RequestStop();
        return ERROR_SUCCESS;
    } catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}
extern "C" __declspec(dllexport) DWORD WINAPI KiboGetState(CabbirdRuntimeStateInfo* info) {
    if (!info) return ERROR_INVALID_PARAMETER;
    if (info->struct_size < CABBIRD_RUNTIME_STATE_INFO_V1_SIZE) return ERROR_INSUFFICIENT_BUFFER;
    if (info->state_info_version != CABBIRD_RUNTIME_STATE_INFO_VERSION) return ERROR_REVISION_MISMATCH;
    try {
        const auto session = Snapshot();
        info->state = session ? session->state.load() : CABBIRD_RUNTIME_STATE_DORMANT;
        info->last_error = session ? session->last_error.load() : ERROR_SUCCESS;
        info->session_generation = session ? session->generation : 0;
        return ERROR_SUCCESS;
    } catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}
extern "C" __declspec(dllexport) DWORD WINAPI KiboWaitForStop(DWORD timeout_ms) {
    try {
        const auto session = Snapshot();
        if (!session) return ERROR_NOT_READY;
        const auto result = WaitForSingleObject(session->worker.value, timeout_ms);
        if (result == WAIT_OBJECT_0) return ERROR_SUCCESS;
        return result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
    } catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
static_assert(sizeof(CabbirdStartInfo) == CABBIRD_START_INFO_V1_SIZE);
static_assert(sizeof(CabbirdRuntimeStateInfo) == CABBIRD_RUNTIME_STATE_INFO_V1_SIZE);
