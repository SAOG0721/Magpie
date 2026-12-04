#pragma once
#include "Event.h"
#include "RegionPickerOverlay.h"
#include <memory>

namespace Magpie {

class RegionPickerService {
public:
	static RegionPickerService& Get() noexcept {
		static RegionPickerService instance;
		return instance;
	}

	RegionPickerService(const RegionPickerService&) = delete;
	RegionPickerService(RegionPickerService&&) = delete;

	void Initialize() noexcept;
	void Uninitialize() noexcept;

	bool IsActive() const noexcept {
		return _overlay.IsActive() || _pendingProfileLaunch;
	}

	void Cancel() noexcept;

	bool StartPickForScaling() noexcept;
	bool StartPickForProfileCropping(std::weak_ptr<const uint8_t> profileIdentity) noexcept;

	Event<bool> IsActiveChanged;

private:
	RegionPickerService() = default;

	void _RestoreHiddenMainWindow() noexcept;

	RegionPickerOverlay _overlay;
	bool _initialized = false;
	bool _pendingProfileLaunch = false;
	HWND _hiddenMainWindow = nullptr;
	bool _hiddenMainWindowWasMaximized = false;
};

} // namespace Magpie
