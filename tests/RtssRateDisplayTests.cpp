#include <atomic>
#include <deque>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include "RtssSettings.h"
#include "FrameRefreshSettings.h"

using namespace Magpie;
using HWND = uintptr_t;

// Fixtures replace process discovery, dispatch, persistence and external I/O.
// The generated header supplies the unchanged production method bodies.
struct TargetIdentity {
	HWND source;
	std::string profile = "target.exe";
	bool Valid() const { return true; }
	bool SameProcess(const TargetIdentity& other) const { return source == other.source; }
};
static auto ResolveTarget(HWND source) {
	return source ? std::make_shared<TargetIdentity>(TargetIdentity{ source }) : nullptr;
}
enum class RtssState { Failed };
struct RtssStatus {
	bool selfInitialization = false, rateKnown = false, reloaded = false, profileSaved = false, rateUnavailable = false;
	bool manualOperation = false;
	uint64_t sessionGeneration = 0;
	RtssScope scope = RtssScope::None;
	std::wstring profile;
	std::weak_ptr<const uint8_t> profileIdentity;
	RtssState state{};
	std::wstring failureStage;
};
struct Dispatch {
	std::deque<std::function<void()>> tasks;
	void TryEnqueue(std::function<void()> task) { tasks.push_back(std::move(task)); }
	void Drain() { while (!tasks.empty()) { auto task = std::move(tasks.front()); tasks.pop_front(); task(); } }
};
struct CounterEvent { unsigned count = 0; void Invoke() { ++count; } };
struct RtssService {
	struct Session {
		uint64_t generation = 0;
		std::weak_ptr<const uint8_t> identity;
		RtssSettings settings;
		std::shared_ptr<TargetIdentity> initialTarget;
		std::atomic<std::shared_ptr<TargetIdentity>> target;
		std::string profile;
		std::atomic<bool> cancelled = false, updateQueued = false;
		std::atomic<uint32_t> desiredRate = 0;
		std::atomic<bool> contentConstrained = false;
	};
	std::shared_ptr<Session> _uiSession, _workerSession;
	uint64_t _generation = 0;
	bool _notify = true;
	Dispatch _dispatcher, worker;
	CounterEvent StatusChanged;
	unsigned applyCalls = 0, finishCalls = 0;
	RtssSettings finishedSettings;
	static RtssService& Get() { static RtssService instance; return instance; }
	void _Queue(std::function<void()> task, bool = false) { worker.TryEnqueue(std::move(task)); }
	struct Timer { void Stop() {} Timer& operator=(std::nullptr_t) { return *this; } explicit operator bool() const { return false; } } _sessionTimer;
	void _StartSessionWatch(const std::shared_ptr<Session>&) {}
	void _TryApply(const std::shared_ptr<Session>&) { ++applyCalls; }
	void _Finish(const std::shared_ptr<Session>& session) { ++finishCalls; finishedSettings = session->settings; }
	RtssStatus Status() const { return {}; }
	RtssStatus SessionStatus() const { return {}; }
	void _Publish(RtssStatus) { StatusChanged.Invoke(); }
	uint64_t Begin(HWND target, std::weak_ptr<const uint8_t> identity, RtssSettings settings);
	void ContentTargetChanged(uint64_t session, HWND source, bool fixed, double baseRate, bool constrained);
	void End();
	uint32_t ContentSyncRate(std::weak_ptr<const uint8_t> identity) const noexcept;
};
struct ProfileData {
	RtssSettings rtss;
	FrameRefreshSettings frameRefresh;
	std::shared_ptr<const uint8_t> runtimeIdentity = std::make_shared<const uint8_t>(uint8_t(0));
};
struct ProfileViewModel {
	ProfileData data;
	ProfileData* _data = &data;
	unsigned saves = 0, notifications = 0;
	bool ShowRtssOptions() const noexcept;
	void _SaveRtss() { ++saves; }
	void RaisePropertyChanged(const wchar_t*) { ++notifications; }
	int32_t RtssModeIndex() const noexcept;
	void RtssModeIndex(int32_t value);
	bool IsRtssManaged() const noexcept;
	bool _ShowRtssSyncedRate() const noexcept;
	bool IsRtssSyncAvailable() const noexcept;
};
#include "RtssRateCode.g.h"

static unsigned checks = 0;
static void Require(bool value, const char* message) {
	++checks;
	if (!value) throw std::runtime_error(message);
}

int main() {
	try {
		auto& service = RtssService::Get();
		ProfileViewModel vm, other;
		vm.data.rtss.scope = other.data.rtss.scope = RtssScope::Target;
		vm.data.rtss.rateMode = other.data.rtss.rateMode = RtssRateMode::ContentSync;
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Before scaling, sync rate is zero");
		Require(vm.IsRtssManaged() && vm.ShowRtssOptions() && vm._ShowRtssSyncedRate() && vm.RtssModeIndex() == 1,
			"Managed ContentSync mode exposes options and synced rate");
		const auto session = service.Begin(1, vm.data.runtimeIdentity, vm.data.rtss);
		service.worker.Drain();
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Starting without a content target has rate zero");
		for (double base : { 1., 14., 59.94, 72., 360., 600., 1000. }) {
			const auto events = service.StatusChanged.count;
			service.ContentTargetChanged(session, 1, true, base, true);
			service._dispatcher.Drain();
			Require(service.StatusChanged.count == events + 1, "Changed target refreshes the display");
			Require(service.ContentSyncRate(vm.data.runtimeIdentity) == uint32_t(std::round(base)),
				"Actual resolved integer is reported without manual clipping");
			Require(service.ContentSyncRate(other.data.runtimeIdentity) == 0,
				"Other profile cannot display this session's rate");
			service.worker.Drain();
		}
		const auto events = service.StatusChanged.count;
		service.ContentTargetChanged(session, 1, true, 1000., false);
		service._dispatcher.Drain();
		Require(service.StatusChanged.count == events, "Same target has no redundant display notification");
		for (double invalid : { 0., 1001., std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() }) {
			service.ContentTargetChanged(session, 1, true, invalid, false);
			Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Invalid fixed target clears rate");
		}
		service.ContentTargetChanged(session, 1, true, 72., false);
		service.ContentTargetChanged(session, 1, false, 72., false);
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Source-follow has no fixed target");
		service.ContentTargetChanged(session, 1, true, 72., false);
		vm.data.frameRefresh.contentMode = ContentFrameRateMode::Source;
		Require(!vm.IsRtssSyncAvailable(), "Source-follow mode disables sync availability");
		vm.data.frameRefresh.contentMode = ContentFrameRateMode::Custom;
		Require(vm.IsRtssSyncAvailable() && service.ContentSyncRate(vm.data.runtimeIdentity) == 72,
			"Fixed content mode keeps sync available with active target");
		vm.RtssModeIndex(-1);
		vm.RtssModeIndex(2);
		Require(vm.RtssModeIndex() == 1 && vm.saves == 0, "Out-of-range mode index ignored without saving");
		vm.RtssModeIndex(0);
		Require(vm.data.rtss.scope == RtssScope::None && !vm.IsRtssManaged() && !vm.ShowRtssOptions() &&
			!vm._ShowRtssSyncedRate() && vm.saves == 1, "Mode index 0 disables RTSS management");
		vm.RtssModeIndex(1);
		Require(vm.data.rtss.scope == RtssScope::Target && vm.data.rtss.rateMode == RtssRateMode::ContentSync &&
			vm.IsRtssManaged() && vm.ShowRtssOptions() && vm._ShowRtssSyncedRate() && vm.saves == 2,
			"Mode index 1 enables ContentSync");
		service.worker.Drain(); service._dispatcher.Drain();
		const auto stoppedEvents = service.StatusChanged.count;
		vm.data.rtss.exitPolicy = RtssExitPolicy::KeepChanges;
		service.End();
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Stop clears sync before restoration finishes");
		service._dispatcher.Drain();
		Require(service.StatusChanged.count == stoppedEvents + 1, "Stop notifies even without a published restoration result");
		service.worker.Drain();
		Require(service.finishedSettings.exitPolicy == RtssExitPolicy::RestoreOriginal,
			"Editing stop policy leaves the captured default restore policy intact");
		service.ContentTargetChanged(session, 1, true, 600., false);
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Old session callback after stop cannot resurrect the rate");
		RtssSettings invalidCustom = vm.data.rtss;
		invalidCustom.rateMode = RtssRateMode::Custom;
		const auto rejectedSession = service.Begin(1, vm.data.runtimeIdentity, invalidCustom);
		Require(!service._uiSession && service.ContentSyncRate(vm.data.runtimeIdentity) == 0,
			"Invalid legacy Custom mode cannot start a session");
		const auto next = service.Begin(1, vm.data.runtimeIdentity, vm.data.rtss);
		service.ContentTargetChanged(rejectedSession, 1, true, 600., false);
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Old generation cannot supply a new session target");
		service.ContentTargetChanged(next, 1, true, 60., false);
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 60, "New generation supplies its own target");
		service._uiSession->cancelled = true;
		Require(service.ContentSyncRate(vm.data.runtimeIdentity) == 0, "Cancelled session has no display rate");
		service.End(); service.worker.Drain(); service._dispatcher.Drain();
		std::weak_ptr<const uint8_t> expired;
		{ auto identity = std::make_shared<const uint8_t>(uint8_t(0)); expired = identity; service.Begin(1, identity, vm.data.rtss); }
		service.ContentTargetChanged(service._generation, 1, true, 60., false);
		Require(service.ContentSyncRate(expired) == 0, "Two expired identities never compare as the same profile");
		service.End(); service.worker.Drain(); service._dispatcher.Drain();
		std::cout << "RTSS rate display: " << checks << " production-code checks passed. No RTSS I/O or XAML.\n";
		return 0;
	} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
