#pragma once
#include <rapidjson/document.h>
#include <cstdint>
#include <optional>

namespace Magpie {
constexpr uint32_t ADMIN_STARTUP_DEFAULTS_VERSION = 1;

// The marker distinguishes the old default false from subsequent user choices.
template<class JsonRoot>
inline bool ReadAdminStartupSettings(
	const JsonRoot& root,
	bool& enabled,
	uint32_t& version,
	bool canElevateSameUser = true
) {
	version = 0;
	if (const auto marker = root.FindMember("adminStartupDefaultsVersion");
		marker != root.MemberEnd() && marker->value.IsUint()) {
		version = marker->value.GetUint();
	}

	const auto readSaved = [&]() -> std::optional<bool> {
		if (const auto value = root.FindMember("alwaysRunAsAdmin");
			value != root.MemberEnd() && value->value.IsBool()) {
			return value->value.GetBool();
		}
		if (const auto legacy = root.FindMember("alwaysRunAsElevated");
			legacy != root.MemberEnd() && legacy->value.IsBool()) {
			return legacy->value.GetBool();
		}
		return std::nullopt;
	};

	if (!canElevateSameUser) {
		// Standard (non-admin) accounts cannot elevate in place; UAC runas switches
		// to another administrator account's profile (%LOCALAPPDATA%). Do not force
		// the one-time admin default migration or advance the version marker.
		enabled = readSaved().value_or(false);
		return false;
	}

	enabled = true;
	if (version < ADMIN_STARTUP_DEFAULTS_VERSION) {
		version = ADMIN_STARTUP_DEFAULTS_VERSION;
		return true;
	}
	if (const auto saved = readSaved()) {
		enabled = *saved;
	}
	return false;
}

inline bool ShouldElevateOnStartup(
	bool alwaysRunAsAdmin,
	bool isProcessElevated,
	bool canElevateSameUser,
	bool isPortableMode
) noexcept {
	if (!alwaysRunAsAdmin || isProcessElevated) {
		return false;
	}
	// Non-portable configs live under %LOCALAPPDATA%. Elevating from a standard
	// (non-admin) account switches to a different administrator account's profile,
	// making the original user's settings unreachable and impossible to disable.
	return canElevateSameUser || isPortableMode;
}
}
