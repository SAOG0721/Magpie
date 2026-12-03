#pragma once
#include "Event.h"
#include "ScalingOptions.h"
#include <memory>

namespace Magpie {

struct Profile;

class ProfileService {
public:
	static ProfileService& Get() noexcept {
		static ProfileService instance;
		return instance;
	}

	ProfileService(const ProfileService&) = delete;
	ProfileService(ProfileService&&) = delete;

	bool TestNewProfile(bool isPackaged, std::wstring_view pathOrAumid, std::wstring_view className) noexcept;

	// copyFrom < 0 表示复制默认配置
	bool AddProfile(bool isPackaged, std::wstring_view pathOrAumid, std::wstring_view className, std::wstring_view name, int copyFrom);

	void RenameProfile(uint32_t profileIdx, std::wstring_view newName);

	void RemoveProfile(uint32_t profileIdx);

	bool MoveProfile(uint32_t fromIndex, uint32_t toIndex);

	const Profile* GetProfileForWindow(HWND hWnd, bool forAutoScale) noexcept;

	Profile* FindProfileByIdentity(const std::weak_ptr<const uint8_t>& identity) noexcept;

	bool ApplyProfileCropping(
		const std::weak_ptr<const uint8_t>& profileIdentity,
		const Cropping& cropping,
		bool enable
	) noexcept;

	Profile& DefaultProfile() noexcept;

	Profile& GetProfile(uint32_t idx) noexcept;

	uint32_t GetProfileCount() noexcept;

	Event<Profile&> FrameRefreshChanged;
	Event<Profile&> ScalingModeChanged;
	Event<Profile&> RtssSettingsChanged;
	Event<Profile&> CroppingChanged;
	Event<Profile&> ProfileAdded;
	Event<uint32_t> ProfileRenamed;
	Event<uint32_t> ProfileRemoved;
	Event<uint32_t, uint32_t> ProfileMoved;

private:
	ProfileService() = default;
};

}
