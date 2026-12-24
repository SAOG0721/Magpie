#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>
#include "FrameRefreshSettings.h"
#include "ConfigRecovery.h"

namespace Magpie {

struct JsonHelper {
	template <typename Obj>
	static bool ReadUInt(const Obj& obj, const char* name, uint32_t& out) noexcept {
		auto it = obj.FindMember(name);
		if (it == obj.MemberEnd() || !it->value.IsUint()) return false;
		out = it->value.GetUint();
		return true;
	}
};

struct Logger {
	static Logger& Get() { static Logger l; return l; }
	void Info(const std::string&) noexcept {}
};

namespace fmt {
template <typename... Args>
std::string format(const char*, Args&&...) { return {}; }
}

struct Profile {
	GpuPriorityMode gpuPriority = GpuPriorityMode::Realtime;
};

static constexpr uint32_t EXPERIMENTAL_GPU_PRIORITY_DEFAULTS_VERSION = 1;

struct Harness {
	uint32_t _experimentalGpuPriorityDefaultsVersion = 1;
	bool _isConfigMigrationNeeded = false;
	Profile _defaultProfile;
	std::vector<Profile> _profiles;

	static void LoadProfileGpuPriority(
		const rapidjson::GenericObject<true, rapidjson::Value>& profileObj,
		Profile& profile
	) noexcept {
#include "LoadProfileGpuPriority.inc"
	}

	void LoadAndMigrate(const char* json) {
		rapidjson::Document doc;
		doc.Parse(json);
		assert(!doc.HasParseError() && doc.IsObject());
		const auto root = static_cast<const rapidjson::Document&>(doc).GetObj();

		_isConfigMigrationNeeded = false;
		_defaultProfile = Profile{};
		_profiles.clear();

		_experimentalGpuPriorityDefaultsVersion = 0;
		JsonHelper::ReadUInt(root, "experimentalGpuPriorityDefaultsVersion",
			_experimentalGpuPriorityDefaultsVersion);

		auto profilesNode = root.FindMember("profiles");
		if (profilesNode != root.MemberEnd() && profilesNode->value.IsArray()) {
			const auto arr = profilesNode->value.GetArray();
			if (arr.Size() > 0 && arr[0].IsObject()) {
				LoadProfileGpuPriority(arr[0].GetObj(), _defaultProfile);
			}
			for (rapidjson::SizeType i = 1; i < arr.Size(); ++i) {
				if (!arr[i].IsObject()) continue;
				Profile& p = _profiles.emplace_back();
				LoadProfileGpuPriority(arr[i].GetObj(), p);
			}
		}

#include "GpuPriorityMigration.inc"
	}

	std::string Serialize() const {
		rapidjson::StringBuffer buf;
		rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
		writer.StartObject();
		writer.Key("experimentalGpuPriorityDefaultsVersion");
		writer.Uint(_experimentalGpuPriorityDefaultsVersion);
		writer.Key("profiles");
		writer.StartArray();
		auto writeP = [&](const Profile& p) {
			writer.StartObject();
			writer.Key("gpuPriority");
			writer.Uint(static_cast<uint32_t>(p.gpuPriority));
			writer.EndObject();
		};
		writeP(_defaultProfile);
		for (const auto& p : _profiles) writeP(p);
		writer.EndArray();
		writer.EndObject();
		return std::string(buf.GetString(), buf.GetSize());
	}
};

} // namespace Magpie

int main() {
	using namespace Magpie;

	// 1. Fresh default state starts at version 1 and Realtime.
	{
		Harness fresh;
		assert(fresh._experimentalGpuPriorityDefaultsVersion == 1);
		assert(fresh._defaultProfile.gpuPriority == GpuPriorityMode::Realtime);
	}

	// 2. v0.7.1 upgrade (no version marker): High(1) -> Realtime(2) in default & named profiles;
	//    Normal(0) and Realtime(2) stay untouched; version advances 0 -> 1 & triggers save.
	std::string migratedJson;
	{
		Harness h;
		h.LoadAndMigrate(R"({
			"profiles": [
				{"gpuPriority": 1},
				{"gpuPriority": 0},
				{"gpuPriority": 1},
				{"gpuPriority": 2}
			]
		})");
		assert(h._isConfigMigrationNeeded);
		assert(h._experimentalGpuPriorityDefaultsVersion == 1);
		assert(h._defaultProfile.gpuPriority == GpuPriorityMode::Realtime);
		assert(h._profiles.size() == 3);
		assert(h._profiles[0].gpuPriority == GpuPriorityMode::Normal);
		assert(h._profiles[1].gpuPriority == GpuPriorityMode::Realtime);
		assert(h._profiles[2].gpuPriority == GpuPriorityMode::Realtime);
		migratedJson = h.Serialize();
	}

	// 3. Reloading migrated config is idempotent and does NOT re-trigger migration.
	{
		Harness h;
		h.LoadAndMigrate(migratedJson.c_str());
		assert(!h._isConfigMigrationNeeded);
		assert(h._experimentalGpuPriorityDefaultsVersion == 1);
		assert(h._defaultProfile.gpuPriority == GpuPriorityMode::Realtime);
		assert(h._profiles[0].gpuPriority == GpuPriorityMode::Normal);
		assert(h._profiles[1].gpuPriority == GpuPriorityMode::Realtime);
		assert(h._profiles[2].gpuPriority == GpuPriorityMode::Realtime);
	}

	// 4. Non-sticky guarantee: after migration (version==1), user explicitly picks High(1);
	//    reloading must preserve High(1) without re-migrating.
	{
		Harness h;
		h.LoadAndMigrate(R"({
			"experimentalGpuPriorityDefaultsVersion": 1,
			"profiles": [
				{"gpuPriority": 1},
				{"gpuPriority": 0},
				{"gpuPriority": 1}
			]
		})");
		assert(!h._isConfigMigrationNeeded);
		assert(h._experimentalGpuPriorityDefaultsVersion == 1);
		assert(h._defaultProfile.gpuPriority == GpuPriorityMode::High);
		assert(h._profiles.size() == 2);
		assert(h._profiles[0].gpuPriority == GpuPriorityMode::Normal);
		assert(h._profiles[1].gpuPriority == GpuPriorityMode::High);
	}

	// 5. Pre-0.7.1 config (missing both marker and gpuPriority field) defaults to Realtime & writes marker=1.
	{
		Harness h;
		h.LoadAndMigrate(R"({"profiles": [{}, {}]})");
		assert(h._isConfigMigrationNeeded);
		assert(h._experimentalGpuPriorityDefaultsVersion == 1);
		assert(h._defaultProfile.gpuPriority == GpuPriorityMode::Realtime);
		assert(h._profiles.size() == 1);
		assert(h._profiles[0].gpuPriority == GpuPriorityMode::Realtime);
	}

	// 6. Out-of-range gpuPriority value falls back to Realtime (both direct load and ConfigRecovery).
	{
		Harness h;
		h.LoadAndMigrate(R"({
			"experimentalGpuPriorityDefaultsVersion": 1,
			"profiles": [{"gpuPriority": 99}]
		})");
		assert(!h._isConfigMigrationNeeded);
		assert(h._defaultProfile.gpuPriority == GpuPriorityMode::Realtime);

		const auto plan = ConfigRecovery::Prepare(
			R"({"experimentalGpuPriorityDefaultsVersion":1,"scalingModes":[],"profiles":[{"scalingMode":-1,"gpuPriority":99}]})",
			{}, "Recovered");
		assert(plan.kind == ConfigRecovery::Kind::Repaired);
		assert(plan.document["experimentalGpuPriorityDefaultsVersion"].GetUint() == 1);
		assert(!plan.document["profiles"][0].HasMember("gpuPriority"));
	}

	std::cout << "PASS: GPU priority one-time migration (v0.7.1 upgrade, Normal preservation, non-sticky High, pre-0.7.1 default, recovery)\n";
	return 0;
}
