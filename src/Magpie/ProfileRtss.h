#pragma once
#include "RtssSettings.h"
#include <rapidjson/document.h>
#include <type_traits>

namespace Magpie {

inline RtssSettings ReadProfileRtss(const rapidjson::GenericObject<true, rapidjson::Value>& object, bool* migrated = nullptr) noexcept {
	RtssSettings result;
	const auto member = object.FindMember("rtss");
	if (member == object.MemberEnd() || !member->value.IsObject()) return result;
	const auto fields = member->value.GetObj();
	bool valid = true;
	if (const auto value = fields.FindMember("simpleContentSync"); value != fields.MemberEnd() && value->value.IsBool())
		result.simpleContentSync = value->value.GetBool();
	auto enumeration = [&](const char* key, auto& target, uint32_t last) {
		const auto value = fields.FindMember(key);
		if (value == fields.MemberEnd()) return false;
		if (!value->value.IsUint() || value->value.GetUint() > last) { valid = false; return false; }
		target = static_cast<std::remove_reference_t<decltype(target)>>(value->value.GetUint());
		return true;
	};
	enumeration("scope", result.scope, 2);
	RtssRateMode parsedRateMode = RtssRateMode::Custom;
	const bool hasRateMode = enumeration("rateMode", parsedRateMode, 1);
	enumeration("exitPolicy", result.exitPolicy, 1);
	// Legacy "customRate" is intentionally ignored and never invalidates a profile.
	// Do not interpret damaged/forward-version preferences as permission to write externally.
	if (!valid) {
		result.scope = RtssScope::None;
		result.rateMode = RtssRateMode::ContentSync;
		return result;
	}
	if (!hasRateMode || parsedRateMode == RtssRateMode::Custom) {
		if (result.scope != RtssScope::None) {
			// Legacy active Custom cap: safely disable RTSS management instead of silently imposing ContentSync.
			result.scope = RtssScope::None;
			if (migrated) *migrated = true;
		} else if (hasRateMode) {
			if (migrated) *migrated = true;
		}
		result.rateMode = RtssRateMode::ContentSync;
	} else {
		result.rateMode = RtssRateMode::ContentSync;
	}
	return result;
}

template<class Writer>
void WriteProfileRtss(Writer& writer, const RtssSettings& settings) {
	auto s = settings.IsValid() ? settings : RtssSettings{};
	s.rateMode = RtssRateMode::ContentSync;
	writer.Key("rtss"); writer.StartObject();
	writer.Key("simpleContentSync"); writer.Bool(s.simpleContentSync);
	writer.Key("scope"); writer.Uint(uint32_t(s.scope));
	writer.Key("rateMode"); writer.Uint(uint32_t(RtssRateMode::ContentSync));
	writer.Key("exitPolicy"); writer.Uint(uint32_t(s.exitPolicy));
	writer.EndObject();
}

}
