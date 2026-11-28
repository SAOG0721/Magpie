#pragma once
#include <Windows.h>
#include <vector>

namespace Magpie {

// DisplayConfig queries are CPU/OS capability checks; no graphics device is created.
inline bool IsHdrMonitorActive(HMONITOR monitor) noexcept {
	MONITORINFOEXW info{};
	info.cbSize = sizeof(info);
	if (!monitor || !GetMonitorInfoW(monitor, &info)) return false;
	for (unsigned retry = 0; retry < 3; ++retry) {
		UINT32 pathCount = 0, modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return false;
		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
		const LONG status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
		if (status == ERROR_INSUFFICIENT_BUFFER) continue;
		if (status != ERROR_SUCCESS) return false;
		for (UINT32 i = 0; i < pathCount; ++i) {
			const auto& path = paths[i];
			DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
			source.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id };
			if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
				_wcsicmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
			DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 advanced{};
			advanced.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(advanced), path.targetInfo.adapterId, path.targetInfo.id };
			if (DisplayConfigGetDeviceInfo(&advanced.header) == ERROR_SUCCESS)
				return advanced.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR;
			DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO legacy{};
			legacy.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(legacy), path.targetInfo.adapterId, path.targetInfo.id };
			return DisplayConfigGetDeviceInfo(&legacy.header) == ERROR_SUCCESS && legacy.advancedColorEnabled;
		}
		return false;
	}
	return false;
}

inline bool IsAnyHdrMonitorActive() noexcept {
	for (unsigned retry = 0; retry < 3; ++retry) {
		UINT32 pathCount = 0, modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return false;
		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
		const LONG status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
		if (status == ERROR_INSUFFICIENT_BUFFER) continue;
		if (status != ERROR_SUCCESS) return false;
		for (UINT32 i = 0; i < pathCount; ++i) {
			const auto& path = paths[i];
			DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 advanced{};
			advanced.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(advanced), path.targetInfo.adapterId, path.targetInfo.id };
			if (DisplayConfigGetDeviceInfo(&advanced.header) == ERROR_SUCCESS) {
				if (advanced.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR) return true;
				continue;
			}
			DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO legacy{};
			legacy.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(legacy), path.targetInfo.adapterId, path.targetInfo.id };
			if (DisplayConfigGetDeviceInfo(&legacy.header) == ERROR_SUCCESS && legacy.advancedColorEnabled) {
				return true;
			}
		}
		return false;
	}
	return false;
}

} // namespace Magpie
