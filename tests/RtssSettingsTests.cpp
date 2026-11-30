#include "../src/Magpie/ProfileRtss.h"
#include "../src/Magpie.Core/include/FramePacingOptions.h"
#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

using namespace Magpie;
static int checks = 0;
static void Check(bool value, const char* message) {
	++checks;
	if (!value) throw std::runtime_error(message);
}
static RtssSettings Read(std::string_view text, bool* migrated = nullptr) {
	rapidjson::Document document;
	document.Parse(text.data(), text.size());
	Check(!document.HasParseError() && document.IsObject(), "Test JSON invalid");
	return ReadProfileRtss(std::as_const(document).GetObj(), migrated);
}
static std::string Write(RtssSettings value) {
	rapidjson::StringBuffer buffer;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
	writer.StartObject(); WriteProfileRtss(writer, value); writer.EndObject();
	return buffer.GetString();
}
int main() {
	const RtssSettings defaults;
	Check(defaults.IsValid() && defaults.scope == RtssScope::None &&
		defaults.rateMode == RtssRateMode::ContentSync &&
		uint32_t(RtssRateMode::ContentSync) == 1 &&
		defaults.exitPolicy == RtssExitPolicy::RestoreOriginal &&
		!defaults.simpleContentSync,
		"Defaults must be None + ContentSync(1) + RestoreOriginal");

	for (const auto json : { "{}", R"({"rtss":null})", R"({"rtss":[]})", R"({"rtss":{}})" }) {
		bool migrated = false;
		Check(Read(json, &migrated) == defaults && !migrated, "Missing or malformed object did not use defaults without migration");
	}

	// Preserve existing ContentSync profiles intact without triggering migration.
	for (uint32_t scope : { 1u, 2u }) for (uint32_t policy : { 0u, 1u }) {
		const std::string json = std::string(R"({"rtss":{"scope":)") + std::to_string(scope) +
			R"(,"rateMode":1,"exitPolicy":)" + std::to_string(policy) + "}}";
		bool migrated = false;
		const auto parsed = Read(json, &migrated);
		Check(!migrated && parsed.scope == RtssScope(scope) &&
			parsed.rateMode == RtssRateMode::ContentSync &&
			parsed.exitPolicy == RtssExitPolicy(policy),
			"Existing ContentSync profile must be preserved with migrated == false");
	}

	// Round-trip valid ContentSync preferences and verify WriteProfileRtss output schema.
	for (uint32_t scope = 0; scope < 3; ++scope) for (uint32_t policy = 0; policy < 2; ++policy) {
		for (bool simpleSync : { false, true }) {
			RtssSettings s{ RtssScope(scope), RtssRateMode::ContentSync, RtssExitPolicy(policy), simpleSync };
			const std::string serialized = Write(s);
			rapidjson::Document doc;
			doc.Parse(serialized.c_str(), serialized.size());
			Check(!doc.HasParseError() && doc.IsObject() && doc.HasMember("rtss") && doc["rtss"].IsObject(), "Serialized RTSS JSON valid");
			const auto& rtssObj = doc["rtss"];
			Check(rtssObj.HasMember("rateMode") && rtssObj["rateMode"].IsUint() && rtssObj["rateMode"].GetUint() == 1,
				"WriteProfileRtss must write rateMode == 1");
			Check(!rtssObj.HasMember("customRate"), "WriteProfileRtss must omit customRate");

			bool migrated = false;
			const auto saved = Read(serialized, &migrated);
			Check(saved == s && !migrated, "Preferences lost or unexpectedly migrated on round trip");
			Check(EffectiveRtssSettings(saved, false) == s && EffectiveRtssSettings(saved, true) == s,
				"EffectiveRtssSettings must preserve valid ContentSync settings");
		}
	}

	// Legacy active Custom ("rateMode": 0 or omitted "rateMode") migrates safely to Scope::None + ContentSync.
	for (uint32_t scope : { 1u, 2u }) {
		for (const std::string json : {
			std::string(R"({"rtss":{"scope":)") + std::to_string(scope) + R"(,"rateMode":0,"exitPolicy":0}})",
			std::string(R"({"rtss":{"scope":)") + std::to_string(scope) + R"(,"rateMode":0,"customRate":60,"exitPolicy":1}})",
			std::string(R"({"rtss":{"scope":)") + std::to_string(scope) + R"(,"exitPolicy":0}})",
			std::string(R"({"rtss":{"scope":)") + std::to_string(scope) + R"(,"customRate":120}})"
		}) {
			bool migrated = false;
			const auto parsed = Read(json, &migrated);
			Check(migrated && parsed.scope == RtssScope::None && parsed.rateMode == RtssRateMode::ContentSync,
				"Legacy active Custom profile must safely migrate to Scope::None + ContentSync");
		}
	}
	{
		bool migrated = false;
		const auto parsed = Read(R"({"rtss":{"scope":0,"rateMode":0}})", &migrated);
		Check(migrated && parsed.scope == RtssScope::None && parsed.rateMode == RtssRateMode::ContentSync,
			"Legacy inactive Custom rateMode migrates to ContentSync");
	}
	{
		bool migrated = false;
		const auto parsed = Read(R"({"rtss":{"scope":0}})", &migrated);
		Check(!migrated && parsed.scope == RtssScope::None && parsed.rateMode == RtssRateMode::ContentSync,
			"Inactive profile with omitted rateMode needs no migration");
	}

	// Legacy "customRate" (including out-of-range or malformed values) is ignored without invalidating ContentSync.
	for (const auto legacyRate : { "0", "14", "60", "361", "999", "-10", "59.5", "null", "\"60\"", "{}" }) {
		bool migrated = false;
		const auto restored = Read(
			std::string(R"({"rtss":{"scope":2,"rateMode":1,"exitPolicy":0,"customRate":)") + legacyRate + "}}",
			&migrated);
		Check(!migrated && restored.scope == RtssScope::Target &&
			restored.rateMode == RtssRateMode::ContentSync &&
			restored.exitPolicy == RtssExitPolicy::KeepChanges,
			"Legacy customRate must be ignored without invalidating ContentSync profile");
		const std::string resaved = Write(restored);
		Check(resaved.find("customRate") == std::string::npos, "Resaving ContentSync profile omits legacy customRate");
		Check(Read(resaved) == restored && restored.ResolveRate(72u) == 72u && restored.ResolveRate(true, 72.0) == 72u,
			"Valid ContentSync profile survives resave and resolves rate");
	}

	// Malformed enum fields (including malformed rateMode) must fail closed to Scope::None.
	for (const auto field : { "scope", "rateMode", "exitPolicy" }) {
		for (const auto bad : { "99", "999", "-1", "null", "1.5", "\"1\"" }) {
			// Avoid duplicate keys, which RapidJSON resolves by the first occurrence.
			std::string clean = std::string(R"({"rtss":{")") + field + "\":" + bad;
			if (field != std::string_view("scope")) clean += R"(,"scope":2)";
			if (field != std::string_view("rateMode")) clean += R"(,"rateMode":1)";
			clean += "}}";
			bool migrated = false;
			const auto parsed = Read(clean, &migrated);
			Check(parsed.scope == RtssScope::None && parsed.rateMode == RtssRateMode::ContentSync && !migrated,
				"Damaged enum must fail closed to Scope::None");
		}
	}

	// Invalid in-memory Custom rateMode cannot grant writes and sanitizes on Write/EffectiveRtssSettings.
	for (RtssScope scope : { RtssScope::None, RtssScope::Global, RtssScope::Target }) {
		RtssSettings invalid{ scope, RtssRateMode::Custom, RtssExitPolicy::KeepChanges, true };
		Check(!invalid.IsValid(), "Custom rateMode must be invalid in-memory");
		Check(invalid.ResolveRate(60) == 0, "Invalid Custom rateMode must not resolve integer rate");
		Check(!invalid.ResolveRate(true, 60.0), "Invalid Custom rateMode must not resolve double rate");
		const auto effective = EffectiveRtssSettings(invalid, false);
		Check(effective.scope == RtssScope::None && effective.rateMode == RtssRateMode::ContentSync,
			"EffectiveRtssSettings must fail closed on invalid Custom rateMode");
		const auto sanitized = Read(Write(invalid));
		Check(sanitized == defaults, "WriteProfileRtss must sanitize invalid settings to defaults");
	}

	// ResolveRate(uint32_t) and ResolveRate(bool, double) only return rates for scope != None && rateMode == ContentSync.
	Check(defaults.ResolveRate(60) == 0 && !defaults.ResolveRate(true, 60.0),
		"Unmanaged settings must not resolve an external write");
	for (RtssScope scope : { RtssScope::Global, RtssScope::Target }) {
		RtssSettings sync{ scope, RtssRateMode::ContentSync, RtssExitPolicy::RestoreOriginal };
		Check(sync.ResolveRate(0) == 0, "Zero content rate must not resolve");
		Check(sync.ResolveRate(60) == 60 && sync.ResolveRate(144) == 144, "Positive content rate resolves for ContentSync");
		Check(!sync.ResolveRate(false, 60.0), "Follow-source synchronization must not guess a target");
		Check(sync.ResolveRate(true, 1.0) == 1u && sync.ResolveRate(true, 1000.0) == 1000u, "Valid runtime base endpoints accepted");
		for (unsigned multiplier : { 1u, 2u, 3u, 4u }) {
			const auto base = ResolvePresentationFrameRate(0, 0, 144, multiplier);
			Check(sync.ResolveRate(true, base) == uint32_t(std::round(144.0 / multiplier)), "Sync must use base FPS, not FG output FPS");
		}
		Check(sync.ResolveRate(true, ResolvePresentationFrameRate(0, 0, 119.88, 2)) == 60u, "Fractional automatic base rounded");
		Check(sync.ResolveRate(true, ResolvePresentationFrameRate(90, 45, 144, 2)) == 45u, "Existing base cap respected");
		for (double bad : { 0.0, -1.0, 0.5, 1001.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() })
			Check(!sync.ResolveRate(true, bad), "Invalid runtime base rejected");
	}

	std::cout << "RTSS settings: " << checks << " checks passed\n";
	return 0;
}
