#include <cassert>
#include <iostream>
#include <optional>
#include <string>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

namespace Magpie {

struct JsonHelper {
	static bool ReadBool(
		const rapidjson::GenericObject<true, rapidjson::Value>& obj,
		const char* name,
		bool& result,
		bool required = false
	) noexcept;
};

#include "WindowCaptureReadBool.inc"

struct _AppSettingsData {
	std::optional<bool> _lastWindowCaptureWindowed;
};

class AppSettings : public _AppSettingsData {
public:
	static AppSettings& Get() noexcept {
		static AppSettings instance;
		return instance;
	}

	std::optional<bool> LastWindowCaptureWindowed() const noexcept {
		return _lastWindowCaptureWindowed;
	}

	void SetLastWindowCaptureWindowed(bool windowed) noexcept;

	void SaveAsync() noexcept { ++saveCount; }

	std::string Serialize() const {
		const _AppSettingsData& data = *this;
		rapidjson::StringBuffer json;
		rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(json);
		writer.StartObject();
#include "WindowCaptureSerialize.inc"
		writer.EndObject();
		return { json.GetString(), json.GetLength() };
	}

	void Load(const char* jsonText) {
		rapidjson::Document doc;
		doc.Parse(jsonText);
		assert(!doc.HasParseError() && doc.IsObject());
		const auto root = static_cast<const rapidjson::Document&>(doc).GetObj();
#include "WindowCaptureLoad.inc"
	}

	int saveCount = 0;
};

#include "WindowCaptureSetter.inc"

enum class AutoScale { Disabled, Fullscreen, Windowed };
enum class MultiMonitorUsage { Closest, Intersected, All, Specific };
enum class ManualCaptureBlockReason {
	None,
	WindowedBlockedBy3DGameMode,
	WindowedBlockedByDesktopDuplication,
	WindowedMaximized
};

struct Profile {
	AutoScale autoScale = AutoScale::Disabled;
	MultiMonitorUsage multiMonitorUsage = MultiMonitorUsage::Closest;
};

struct ManualCaptureOptions {
	std::optional<bool> windowedOverride;
	std::optional<bool> preferredWindowed;
};

struct ManualCapturePreview {
	bool windowed = false;
	bool canUseWindowed = true;
	ManualCaptureBlockReason blockReason = ManualCaptureBlockReason::None;
};

struct ResolveResult {
	ManualCapturePreview preview;
};

static ResolveResult ResolveWindowLaunchMode(
	const Profile& profile,
	const ManualCaptureOptions& options,
	bool isMaximized,
	bool blockedBy3d,
	bool blockedByDda
) {
	ResolveResult result;
	result.preview.canUseWindowed = !isMaximized && !blockedBy3d && !blockedByDda;
#include "WindowCaptureResolve.inc"
	return result;
}

} // namespace Magpie

int main() {
	using namespace Magpie;
	auto& settings = AppSettings::Get();

	// 1. Default unset state omits "windowCapture" and preserves nullopt on load.
	assert(!settings.LastWindowCaptureWindowed().has_value());
	{
		const std::string json = settings.Serialize();
		assert(json.find("windowCapture") == std::string::npos);
		settings.Load(json.c_str());
		assert(!settings.LastWindowCaptureWindowed().has_value());
	}

	// 2. Setter deduplicates saves and round-trips Fullscreen (false) and Windowed (true).
	settings.SetLastWindowCaptureWindowed(false);
	assert(settings.saveCount == 1);
	assert(settings.LastWindowCaptureWindowed() == std::optional<bool>(false));
	settings.SetLastWindowCaptureWindowed(false);
	assert(settings.saveCount == 1);
	{
		const std::string json = settings.Serialize();
		assert(json.find("\"windowCapture\"") != std::string::npos);
		assert(json.find("\"windowed\": false") != std::string::npos);
		settings._lastWindowCaptureWindowed = true;
		settings.Load(json.c_str());
		assert(settings.LastWindowCaptureWindowed() == std::optional<bool>(false));
	}

	settings.SetLastWindowCaptureWindowed(true);
	assert(settings.saveCount == 2);
	{
		const std::string json = settings.Serialize();
		assert(json.find("\"windowed\": true") != std::string::npos);
		settings._lastWindowCaptureWindowed.reset();
		settings.Load(json.c_str());
		assert(settings.LastWindowCaptureWindowed() == std::optional<bool>(true));
	}

	// 3. Malformed / missing JSON fields safely stay unset (never silently coerce to false).
	settings.Load("{}");
	assert(!settings.LastWindowCaptureWindowed().has_value());
	settings.Load(R"({"windowCapture":{}})");
	assert(!settings.LastWindowCaptureWindowed().has_value());
	settings.Load(R"({"windowCapture":{"windowed":"true"}})");
	assert(!settings.LastWindowCaptureWindowed().has_value());
	settings.Load(R"({"windowCapture":false})");
	assert(!settings.LastWindowCaptureWindowed().has_value());

	// 4. Launch mode resolution: unset falls back to legacy profile defaults.
	Profile defaultProfile{};
	Profile fullscreenAutoProfile{ AutoScale::Fullscreen, MultiMonitorUsage::Closest };
	Profile specificMonitorProfile{ AutoScale::Disabled, MultiMonitorUsage::Specific };
	{
		const auto r1 = ResolveWindowLaunchMode(defaultProfile, {}, false, false, false);
		assert(r1.preview.windowed && r1.preview.blockReason == ManualCaptureBlockReason::None);
		const auto r2 = ResolveWindowLaunchMode(fullscreenAutoProfile, {}, false, false, false);
		assert(!r2.preview.windowed && r2.preview.blockReason == ManualCaptureBlockReason::None);
		const auto r3 = ResolveWindowLaunchMode(specificMonitorProfile, {}, false, false, false);
		assert(!r3.preview.windowed && r3.preview.blockReason == ManualCaptureBlockReason::None);
	}

	// 5. Persisted Fullscreen (false) overrides default profile windowed behavior.
	settings.SetLastWindowCaptureWindowed(false);
	{
		const auto r = ResolveWindowLaunchMode(defaultProfile, {}, false, false, false);
		assert(!r.preview.windowed && r.preview.blockReason == ManualCaptureBlockReason::None);
		// Explicit in-dialog preference (true) overrides persisted false before launch.
		const auto rDialog = ResolveWindowLaunchMode(defaultProfile, { std::nullopt, true }, false, false, false);
		assert(rDialog.preview.windowed && rDialog.preview.blockReason == ManualCaptureBlockReason::None);
	}

	// 6. Persisted Windowed (true) uses Windowed on normal windows, falls back to Fullscreen
	// without blocking when maximized / 3D game mode / Desktop Duplication.
	settings.SetLastWindowCaptureWindowed(true);
	{
		const auto rNormal = ResolveWindowLaunchMode(fullscreenAutoProfile, {}, false, false, false);
		assert(rNormal.preview.windowed && rNormal.preview.blockReason == ManualCaptureBlockReason::None);

		const auto rMax = ResolveWindowLaunchMode(defaultProfile, {}, true, false, false);
		assert(!rMax.preview.windowed && rMax.preview.blockReason == ManualCaptureBlockReason::None);

		const auto r3d = ResolveWindowLaunchMode(defaultProfile, {}, false, true, false);
		assert(!r3d.preview.windowed && r3d.preview.blockReason == ManualCaptureBlockReason::None);

		const auto rDda = ResolveWindowLaunchMode(defaultProfile, {}, false, false, true);
		assert(!rDda.preview.windowed && rDda.preview.blockReason == ManualCaptureBlockReason::None);
	}

	// 7. Explicit per-window windowedOverride == true still blocks when window becomes maximized.
	{
		const auto rBlocked = ResolveWindowLaunchMode(defaultProfile, { true, true }, true, false, false);
		assert(rBlocked.preview.windowed && rBlocked.preview.blockReason == ManualCaptureBlockReason::WindowedMaximized);
	}

	std::cout << "Window capture launch-mode persistence & resolution tests passed.\n";
	return 0;
}
