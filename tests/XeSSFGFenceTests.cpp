#include <windows.h>
#include "GpuFenceWait.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <thread>

namespace Magpie {
struct TestEvent {
    HANDLE value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    TestEvent() { if (!value) throw std::runtime_error("CreateEvent failed"); }
    ~TestEvent() { if (value) CloseHandle(value); }
    HANDLE get() const noexcept { return value; }
    explicit operator bool() const noexcept { return value != nullptr; }
};

struct TestFence {
    enum class Action { Complete, DelayedComplete, EarlyWake, RemovedOnWake, RegistrationFailure, WaitFailure };
    std::atomic<uint64_t> completed{0};
    Action action = Action::Complete;
    TestEvent* owner = nullptr;
    unsigned registrations = 0;
    std::thread worker;
    ~TestFence() { if (worker.joinable()) worker.join(); }
    uint64_t GetCompletedValue() const noexcept { return completed.load(); }
    HRESULT SetEventOnCompletion(uint64_t target, HANDLE event) noexcept {
        ++registrations;
        switch (action) {
        case Action::RegistrationFailure: return E_FAIL;
        case Action::WaitFailure:
            CloseHandle(event);
            owner->value = nullptr;
            return S_OK;
        case Action::DelayedComplete:
            worker = std::thread([this, target, event] {
                Sleep(2);
                completed.store(target);
                SetEvent(event);
            });
            return S_OK;
        case Action::Complete: completed.store(target); break;
        case Action::RemovedOnWake: completed.store(UINT64_MAX); break;
        case Action::EarlyWake: break;
        }
        return SetEvent(event) ? S_OK : E_FAIL;
    }
};
}

static void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int main() try {
    using namespace Magpie;
    using Action = TestFence::Action;
    const auto healthyDevice = []() noexcept -> HRESULT { return S_OK; };

    {
        TestEvent ready;
        TestFence fence;
        fence.action = Action::DelayedComplete;
        SetEvent(ready.get());
        Require(SUCCEEDED(fence.SetEventOnCompletion(10, ready.get())), "Failed to register fixture completion");
        Require(WaitForGpuFence(&fence, 10, ready.get(), 1000) == S_OK && fence.completed >= 10,
            "Shared GPU wait must ignore a stale notification and observe this target");
        Require(WaitForGpuFence(&fence, 11, ready.get(), 0) == HRESULT_FROM_WIN32(ERROR_TIMEOUT),
            "A timeout must not be reported as target completion");
        fence.completed = UINT64_MAX;
        Require(WaitForGpuFence(&fence, 11, ready.get(), 0) == DXGI_ERROR_DEVICE_REMOVED,
            "The device-removed sentinel must not be reported as target completion");
    }
    {
        TestEvent evt;
        TestFence fence;
        fence.owner = &evt;
        fence.completed = UINT64_MAX;
        const auto res = WaitForGpuFenceChecked(&fence, 10, evt.get(), 50, healthyDevice);
        Require(res.status == FenceWaitStatus::DeviceLost && res.hr == DXGI_ERROR_DEVICE_REMOVED,
            "Device removed was accepted as completed");
        Require(fence.registrations == 0, "Removed device must fail before registration");
    }
    {
        TestEvent evt;
        TestFence fence;
        fence.owner = &evt;
        Require(WaitForGpuFenceChecked(&fence, 0, evt.get(), 50, healthyDevice).Completed(),
            "Zero target must not wait on a healthy device");
        fence.completed = 11;
        Require(WaitForGpuFenceChecked(&fence, 10, evt.get(), 50, healthyDevice).Completed(),
            "Already-completed target was rejected");
        Require(fence.registrations == 0, "Already-completed target registered a wait");
    }
    for (const auto action : {Action::Complete, Action::DelayedComplete, Action::EarlyWake,
                             Action::RemovedOnWake, Action::RegistrationFailure, Action::WaitFailure}) {
        TestEvent evt;
        TestFence fence;
        fence.owner = &evt;
        fence.action = action;
        if (action == Action::DelayedComplete) SetEvent(evt.get());
        const auto res = WaitForGpuFenceChecked(&fence, 10, evt.get(), 40, healthyDevice);
        if (fence.worker.joinable()) fence.worker.join();
        const bool expected = action == Action::Complete || action == Action::DelayedComplete;
        Require(res.Completed() == expected, "Fence wakeup result did not match completion state");
        if (action == Action::EarlyWake) {
            Require(res.status == FenceWaitStatus::TimedOutDeviceAlive,
                "Stale early wake must wait out timeout and classify as TimedOutDeviceAlive");
        }
        if (action == Action::RemovedOnWake) {
            Require(res.status == FenceWaitStatus::DeviceLost, "RemovedOnWake must classify as DeviceLost");
        }
        if (expected) Require(fence.completed.load() >= 10, "Wait returned before the target completed");
        Require(fence.registrations == 1, "Missing completion registration");
    }
    std::puts("PASS XeSSFG production fence: device removal, zero/already complete, normal/stale events, early wake, registration and wait failures.");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "XeSSFG fence test failed: %s\n", error.what());
    return 1;
}
