#include "pch.h"
#include "DLSSNRDetailParameters.h"
#include "DLSSNRPerformanceParameters.h"
#include "OKLabConfig.h"
#include "OKLabParameters.h"
#include "RTXVideoParameters.h"
#include "XeSSFGParameters.h"
#include "DlssOpticalFlowParameters.h"
#include "AppSettings.h"
#include "EffectHelper.h"
#include "EffectsService.h"
#include "JsonHelper.h"
#include "HdrManualMigration.h"
#include "Logger.h"
#include "ScalingMode.h"
#include "ScalingModeNames.h"
#include "ScalingModesService.h"
#include "StrHelper.h"
#include <span>

using namespace ::Magpie;
using namespace winrt;

namespace Magpie {

ScalingMode& ScalingModesService::GetScalingMode(uint32_t idx) {
	return AppSettings::Get().ScalingModes()[idx];
}

uint32_t ScalingModesService::GetScalingModeCount() {
	return (uint32_t)AppSettings::Get().ScalingModes().size();
}

void ScalingModesService::AddScalingMode(std::wstring_view name, int copyFrom) {
	std::vector<ScalingMode>& scalingModes = AppSettings::Get().ScalingModes();
	if (ScalingModeNames::Trim(name).empty() ||
		(copyFrom >= 0 && static_cast<size_t>(copyFrom) >= scalingModes.size())) return;
	const auto uniqueName = ScalingModeNames::Unique(name, [&](std::wstring_view candidate) {
		return ScalingModeNames::Contains(scalingModes, candidate);
	});
	if (copyFrom < 0) {
		scalingModes.emplace_back().name = uniqueName;
	} else {
		scalingModes.emplace_back(scalingModes[copyFrom]).name = uniqueName;
		auto& copy = scalingModes.back();
		copy.runtimeIdentity = std::make_shared<const uint8_t>(uint8_t{0});
		for (auto& effect : copy.effects) effect.runtimeIdentity = std::make_shared<const uint8_t>(uint8_t{0});
	}

	for (auto& effect : scalingModes.back().effects) {
		if (!effect.isRecoveryInvalid) {
			NormalizeFrameGenerationParameters(effect);
			if (effect.name == L"DLSSNR\\DLSSNR_AI_Filter") NormalizeDLSSNRDetailParameters(effect.parameters);
		}
	}
	ScalingModeAdded.Invoke(copyFrom < 0 ? EffectAddedWay::Add : EffectAddedWay::Duplicate);

	AppSettings::Get().SaveAsync();
}

bool ScalingModesService::CanUseName(std::wstring_view name, uint32_t exceptIndex) const noexcept {
	return !ScalingModeNames::Trim(name).empty() &&
		!ScalingModeNames::Contains(AppSettings::Get().ScalingModes(), name, exceptIndex);
}

bool ScalingModesService::HasDuplicateNames() const noexcept {
	return ScalingModeNames::HasDuplicates(AppSettings::Get().ScalingModes());
}

bool ScalingModesService::HasNameConflict(uint32_t index) const noexcept {
	const auto& modes = AppSettings::Get().ScalingModes();
	return index < modes.size() && ScalingModeNames::Contains(modes, modes[index].name, index);
}

bool ScalingModesService::RenameScalingMode(uint32_t index, std::wstring_view name) {
	auto& modes = AppSettings::Get().ScalingModes();
	if (index >= modes.size() || !CanUseName(name, index)) return false;
	const std::wstring normalized(ScalingModeNames::Trim(name));
	if (modes[index].name == normalized) return true;
	modes[index].name = normalized;
	ScalingModeNamesChanged.Invoke();
	AppSettings::Get().SaveAsync();
	return true;
}

static void UpdateProfileAfterRemove(Profile& profile, int removedIdx) {
	if (profile.scalingMode == removedIdx) {
		profile.scalingMode = -1;
	} else if (profile.scalingMode > removedIdx) {
		--profile.scalingMode;
	}
}

void ScalingModesService::RemoveScalingMode(uint32_t index) {
	std::vector<ScalingMode>& scalingModes = AppSettings::Get().ScalingModes();
	if (index >= scalingModes.size()) return;
	ScalingModeRemoving.Invoke(index);
	scalingModes.erase(scalingModes.begin() + index);

	UpdateProfileAfterRemove(AppSettings::Get().DefaultProfile(), (int)index);
	for (Profile& profile : AppSettings::Get().Profiles()) {
		UpdateProfileAfterRemove(profile, (int)index);
	}

	ScalingModeRemoved.Invoke(index);

	AppSettings::Get().SaveAsync();
}

static void UpdateProfileAfterMove(Profile& profile, int fromIndex, int toIndex) {
	if (profile.scalingMode == fromIndex) {
		profile.scalingMode = toIndex;
	} else if (fromIndex < toIndex &&
		profile.scalingMode > fromIndex && profile.scalingMode <= toIndex) {
		--profile.scalingMode;
	} else if (toIndex < fromIndex &&
		profile.scalingMode >= toIndex && profile.scalingMode < fromIndex) {
		++profile.scalingMode;
	}
}

bool ScalingModesService::MoveScalingMode(uint32_t fromIndex, uint32_t toIndex) {
	std::vector<ScalingMode>& scalingModes = AppSettings::Get().ScalingModes();
	if (fromIndex >= scalingModes.size() || toIndex >= scalingModes.size() || fromIndex == toIndex) {
		return false;
	}

	ScalingMode movedMode = std::move(scalingModes[fromIndex]);
	scalingModes.erase(scalingModes.begin() + fromIndex);
	scalingModes.insert(scalingModes.begin() + toIndex, std::move(movedMode));

	UpdateProfileAfterMove(
		AppSettings::Get().DefaultProfile(),
		(int)fromIndex,
		(int)toIndex
	);
	for (Profile& profile : AppSettings::Get().Profiles()) {
		UpdateProfileAfterMove(profile, (int)fromIndex, (int)toIndex);
	}

	ScalingModeMoved.Invoke(fromIndex, toIndex);

	AppSettings::Get().SaveAsync();
	return true;
}

void ScalingModesService::ResetScalingModes() {
	AppSettings::Get().ResetScalingModes();
	ScalingModesReset.Invoke();
}

static void WriteScalingMode(rapidjson::PrettyWriter<rapidjson::StringBuffer>& writer, const ScalingMode& scaleMode) {
	if (scaleMode.hdrMigrationInvalid && !scaleMode.hdrMigrationRecovery.empty()) {
		rapidjson::Document original;
		original.Parse(scaleMode.hdrMigrationRecovery.data(), scaleMode.hdrMigrationRecovery.size());
		const auto name = StrHelper::UTF16ToUTF8(scaleMode.name);
		original["name"].SetString(name.data(), static_cast<rapidjson::SizeType>(name.size()), original.GetAllocator());
		original.Accept(writer);
		return;
	}
	writer.StartObject();
	writer.Key("name");
	writer.String(StrHelper::UTF16ToUTF8(scaleMode.name).c_str());
	if (!scaleMode.hdrMigrationBackup.empty()) {
		writer.Key("hdrManualMigration");
		writer.StartObject();
		writer.Key("version"); writer.Uint(1);
		writer.Key("original"); writer.String(scaleMode.hdrMigrationBackup.data(), static_cast<rapidjson::SizeType>(scaleMode.hdrMigrationBackup.size()));
		if (scaleMode.legacyHdrCaptureIntent) {
			writer.Key("captureHdr"); writer.Bool(*scaleMode.legacyHdrCaptureIntent);
		}
		writer.EndObject();
	}
	if (!scaleMode.effects.empty()) {
		writer.Key("effects");
		writer.StartArray();
		for (auto effect : scaleMode.effects) {
			if (!effect.isRecoveryInvalid) {
				NormalizeFrameGenerationParameters(effect);
				if (effect.name == L"DLSSNR\\DLSSNR_AI_Filter") NormalizeDLSSNRDetailParameters(effect.parameters);
			}
			writer.StartObject();
			writer.Key("name");
			writer.String(StrHelper::UTF16ToUTF8(effect.name).c_str());
			if (effect.name == L"OKLabImageAdjustment") OKLab::WriteAsset(writer, effect.oklabLut);
			if (effect.isRecoveryInvalid) {
				writer.Key("recoveryInvalid");
				writer.Bool(true);
				writer.Key("recoveryOriginal");
				writer.String(effect.recoveryOriginal.data(), static_cast<rapidjson::SizeType>(effect.recoveryOriginal.size()));
			}

			if (effect.HasScale()) {
				writer.Key("scalingType");
				writer.Uint((uint32_t)effect.scalingType);
				writer.Key("scale");
				writer.StartObject();
				writer.Key("x");
				writer.Double(effect.scale.first);
				writer.Key("y");
				writer.Double(effect.scale.second);
				writer.EndObject();
			}

			if (!effect.parameters.empty()) {
				writer.Key("parameters");
				writer.StartObject();
				for (const auto& [name, value] : effect.parameters) {
					writer.Key(StrHelper::UTF16ToUTF8(name).c_str());
					writer.Double(value);
				}
				writer.EndObject();
			}

			writer.EndObject();
		}
		writer.EndArray();
	}
	writer.EndObject();
}

void ScalingModesService::Export(rapidjson::PrettyWriter<rapidjson::StringBuffer>& writer) const noexcept {
	Export(writer, AppSettings::Get().ScalingModes());
}

void ScalingModesService::Export(rapidjson::PrettyWriter<rapidjson::StringBuffer>& writer,
    const std::vector<ScalingMode>& modes) {
    writer.Key("scalingModes");
    writer.StartArray();

    for (const ScalingMode& scalingMode : modes) {
		WriteScalingMode(writer, scalingMode);
	}

	writer.EndArray();
}

static bool LoadScalingMode(
	const rapidjson::GenericObject<true, rapidjson::Value>& scalingModeObj,
	ScalingMode& scalingMode,
	bool loadingSettings
) {
	if (!JsonHelper::ReadString(scalingModeObj, "name", scalingMode.name)) {
		return false;
	}
	if (!loadingSettings && ScalingModeNames::Trim(scalingMode.name).empty()) return false;
	if (!JsonHelper::ReadBool(scalingModeObj, "hdrRecoveryInvalid", scalingMode.hdrMigrationInvalid))
		scalingMode.hdrMigrationInvalid = true;
	const bool hdrSchema = scalingModeObj.FindMember("hdr") != scalingModeObj.MemberEnd() ||
		scalingModeObj.FindMember("hdrManualMigration") != scalingModeObj.MemberEnd() ||
		scalingModeObj.FindMember("hdrRecoveryInvalid") != scalingModeObj.MemberEnd() || [&] {
			const auto node = scalingModeObj.FindMember("effects");
			if (node == scalingModeObj.MemberEnd() || !node->value.IsArray()) return false;
			for (const auto& effect : node->value.GetArray())
				if (effect.IsObject() && (effect.HasMember("hdrManagedRole") || [&] {
					const auto name = effect.FindMember("name");
					return name != effect.MemberEnd() && name->value.IsString() &&
						ClassifyHdrComponent(std::string_view(name->value.GetString(), name->value.GetStringLength())) != HdrComponentKind::None;
				}())) return true;
			return false;
		}();
	auto retainInvalidHdrEffect = [&](EffectItem& effect, const rapidjson::Value& original) {
		scalingMode.hdrMigrationInvalid = true; effect.isRecoveryInvalid = true;
		rapidjson::StringBuffer raw;
		rapidjson::Writer<rapidjson::StringBuffer> writer(raw); original.Accept(writer);
		effect.recoveryOriginal.assign(raw.GetString(), raw.GetSize());
	};

	auto effectsNode = scalingModeObj.FindMember("effects");
	if (effectsNode == scalingModeObj.MemberEnd()) {
		return HdrManualMigration::ReadOrMigrate(scalingModeObj, scalingMode) || loadingSettings;
	}

	if (!effectsNode->value.IsArray()) {
		if (loadingSettings && hdrSchema) retainInvalidHdrEffect(scalingMode.effects.emplace_back(),effectsNode->value);
		HdrManualMigration::ReadOrMigrate(scalingModeObj, scalingMode);
		return loadingSettings;
	}

	auto effectsArray = effectsNode->value.GetArray();
	scalingMode.effects.reserve(effectsArray.Size());

	for (const auto& elem : effectsArray) {
		if (!elem.IsObject()) {
			if (loadingSettings) {
				if (hdrSchema) retainInvalidHdrEffect(scalingMode.effects.emplace_back(),elem);
				continue;
			} else {
				return false;
			}
		}

		auto elemObj = elem.GetObj();
		EffectItem& effect = scalingMode.effects.emplace_back();

		if (!JsonHelper::ReadString(elemObj, "name", effect.name)) {
			if (loadingSettings) {
				if (hdrSchema) retainInvalidHdrEffect(effect,elem);
				else scalingMode.effects.pop_back();
				continue;
			} else {
				return false;
			}
		}
		JsonHelper::ReadBool(elemObj, "recoveryInvalid", effect.isRecoveryInvalid);
		if (effect.name == L"OKLabImageAdjustment" && !OKLab::ReadAsset(elemObj, effect.oklabLut)) {
			if (!loadingSettings) return false;
			retainInvalidHdrEffect(effect, elem);
		}
		if (auto raw = elemObj.FindMember("recoveryOriginal"); raw != elemObj.MemberEnd() && raw->value.IsString() && effect.recoveryOriginal.empty())
			effect.recoveryOriginal.assign(raw->value.GetString(), raw->value.GetStringLength());
		// Frame Rate Filter used to live in the Utility folder. Keep existing
		// user scaling modes working after moving it to the root effect list.
		if (effect.name == L"Utility\\FrameRate_Filter") {
			effect.name = L"FrameRate_Filter";
		}

		if (!JsonHelper::ReadUInt(elemObj, "scalingType", (uint32_t&)effect.scalingType) ||
			(hdrSchema && uint32_t(effect.scalingType)>uint32_t(ScalingType::Fill))) {
			if (!loadingSettings) return false;
			if (hdrSchema) retainInvalidHdrEffect(effect,elem);
		}

		auto scaleNode = elemObj.FindMember("scale");
		if (scaleNode != elemObj.MemberEnd()) {
			if (scaleNode->value.IsObject()) {
				auto scaleObj = scaleNode->value.GetObj();

				float x, y;
				if (JsonHelper::ReadFloat(scaleObj, "x", x, true)
					&& JsonHelper::ReadFloat(scaleObj, "y", y, true)
					&& x > 0 && y > 0 && (!hdrSchema || (std::isfinite(x) && std::isfinite(y))))
				{
					effect.scale = { x,y };
				} else {
					if (!loadingSettings) {
						return false;
					}
					if (hdrSchema) retainInvalidHdrEffect(effect,elem);
				}
			} else {
				if (!loadingSettings) {
					return false;
				}
				if (hdrSchema) retainInvalidHdrEffect(effect,elem);
			}
		}

		auto parametersNode = elemObj.FindMember("parameters");
		if (parametersNode != elemObj.MemberEnd()) {
			if (parametersNode->value.IsObject()) {
				auto paramsObj = parametersNode->value.GetObj();

				effect.parameters.reserve(paramsObj.MemberCount());
				for (const auto& param : paramsObj) {
					if (!param.value.IsNumber() || (hdrSchema && !std::isfinite(param.value.GetFloat()))) {
						if (loadingSettings) {
							if (hdrSchema) retainInvalidHdrEffect(effect,elem);
							continue;
						} else {
							return false;
						}
					}

					std::wstring name = StrHelper::UTF8ToUTF16(param.name.GetString());
					effect.parameters[name] = param.value.GetFloat();
					if (effect.name == L"OKLabImageAdjustment") {
						if (const auto* p = OKLab::Find(param.name.GetString()))
							effect.parameters[name] = OKLab::Normalize(*p, effect.parameters[name]);
					}
				}
			} else {
				if (!loadingSettings) {
					return false;
				}
				if (hdrSchema) retainInvalidHdrEffect(effect,elem);
			}
		}
	}

	if (!HdrManualMigration::ReadOrMigrate(scalingModeObj, scalingMode) && !loadingSettings) return false;
	return true;
}

struct V065NormalizationStats {
	uint32_t removedDepthParameters = 0;
	uint32_t removedLegacyParameters = 0;
	uint32_t clampedParameters = 0;
	uint32_t migratedGuidanceModes = 0;
	uint32_t removedDepthDiagnostics = 0;
	uint32_t insertedFallbacks = 0;
	uint32_t migratedMotionVectorChoices = 0;
	uint32_t normalizedOpticalFlowChoices = 0;
	uint32_t migratedXeSSMfgSettings = 0;
	uint32_t removedXeSSMfgNvidiaParameters = 0;

	bool Changed() const noexcept {
		return removedDepthParameters || removedLegacyParameters ||
			clampedParameters || migratedGuidanceModes ||
			removedDepthDiagnostics || insertedFallbacks ||
			migratedMotionVectorChoices || normalizedOpticalFlowChoices ||
			migratedXeSSMfgSettings || removedXeSSMfgNvidiaParameters;
	}
};

static V065NormalizationStats NormalizeV065ScalingModes(
	std::vector<ScalingMode>& scalingModes
) noexcept {
	V065NormalizationStats stats;
	for (ScalingMode& scalingMode : scalingModes) {
		if (scalingMode.hdrMigrationInvalid || !scalingMode.hdrMigrationBackup.empty()) continue;
		for (EffectItem& effect : scalingMode.effects) {
			if (effect.isRecoveryInvalid) continue;

			if (effect.name == L"DLSSNR\\DLSSNR_AI_Filter") {
				if (NormalizeDLSSNRDetailParameters(effect.parameters)) ++stats.insertedFallbacks;
				auto guidanceMode = effect.parameters.find(L"guidanceMode");
				if (guidanceMode != effect.parameters.end()) {
					const int oldMode = std::clamp(
						static_cast<int>(std::lround(guidanceMode->second)), 0, 3);
					effect.parameters.try_emplace(
						L"useMotionVectors", oldMode == 0 || oldMode == 2 ? 1.0f : 0.0f);
					effect.parameters.erase(guidanceMode);
					++stats.migratedGuidanceModes;
				}
				stats.removedDepthParameters += static_cast<uint32_t>(
					effect.parameters.erase(L"depthInferenceInterval"));
				stats.removedLegacyParameters += static_cast<uint32_t>(
					effect.parameters.erase(L"nrPreset"));
				for (std::wstring_view name : {
					L"intensity", L"localToneStrength", L"localStructureStrength" }) {
					auto it = effect.parameters.find(name);
					if (it == effect.parameters.end()) continue;
					const float clamped = std::isfinite(it->second) ?
						std::clamp(it->second, 0.0f, 2.0f) : 1.0f;
					if (clamped != it->second) {
						it->second = clamped;
						++stats.clampedParameters;
					}
				}
			} else if ((effect.name == L"DLSS\\DLSS_SR" && !effect.parameters.contains(L"opticalFlowMethod")) ||
				effect.name == L"DLSSFG\\DLSS_FrameGeneration") {
				stats.removedDepthParameters += static_cast<uint32_t>(
					effect.parameters.erase(L"useEstimatedDepth"));
			}

			if (MigrateDlssOpticalFlowParameters(effect)) ++stats.migratedMotionVectorChoices;

			if (effect.name == L"DLSS\\DLSS_SR" && !effect.parameters.contains(L"opticalFlowMethod")) {
				auto quality = effect.parameters.find(L"motionVectorQuality");
				if (quality == effect.parameters.end()) {
					auto legacy = effect.parameters.find(L"useMotionVectors");
					const float migrated = legacy != effect.parameters.end() &&
						legacy->second >= 0.5f ? 2.0f : 0.0f;
					effect.parameters[L"motionVectorQuality"] = migrated;
					++stats.migratedMotionVectorChoices;
				} else {
					const int value = std::isfinite(quality->second) ?
						static_cast<int>(std::lround(quality->second)) : -1;
					if (value < 0 || value > 5 || quality->second != float(value)) {
						quality->second = 2.0f;
						++stats.normalizedOpticalFlowChoices;
					}
				}
				stats.removedLegacyParameters += static_cast<uint32_t>(
					effect.parameters.erase(L"useMotionVectors"));
			}

			// r8: collapse SR marker variants; jitter never modified captured pixels.
			for (std::wstring_view family : { L"DLSS", L"FSR2", L"FSR3", L"FSR4", L"XeSS" }) {
				const std::wstring prefix = std::wstring(family) + L"\\" + std::wstring(family);
				const bool legacyZero = effect.name == prefix + L"_ZeroMV" ||
					effect.name == prefix + L"_ZeroMV_Jitter";
				const bool legacyFlow = effect.name == prefix + L"_OpticalFlow";
				if (!legacyZero && !legacyFlow && effect.name != prefix + L"_SR") continue;
				if (legacyZero || legacyFlow) {
					effect.name = prefix + L"_SR";
					effect.parameters[L"opticalFlowMethod"] = legacyZero ? 0.0f : family == L"DLSS" ? 2.0f : 1.0f;
					if (legacyFlow) effect.parameters[family == L"DLSS" ? L"nvidiaOpticalFlowQuality" : L"amdOpticalFlowMode"] = family == L"DLSS" ? 2.0f : 1.0f;
					++stats.migratedMotionVectorChoices;
				}
				if (family == L"DLSS") {
					auto old = effect.parameters.find(L"motionVectorQuality");
					const float quality = old != effect.parameters.end() ? old->second : 0.0f;
					if (effect.parameters.try_emplace(L"opticalFlowMethod", quality == 0.0f ? 0.0f : 2.0f).second) ++stats.migratedMotionVectorChoices;
					effect.parameters.try_emplace(L"nvidiaOpticalFlowQuality", quality >= 1.0f && quality <= 5.0f ? quality : 2.0f);
				}
				for (const auto& [name, minimum, maximum, fallback] : {
					std::tuple{ L"opticalFlowMethod", 0.0f, 4.0f, 0.0f },
					std::tuple{ L"amdOpticalFlowMode", 0.0f, float(AMD_OPTICAL_FLOW_MAX_QUALITY), 1.0f },
					std::tuple{ L"nvidiaOpticalFlowQuality", 1.0f, 5.0f, 2.0f },
					std::tuple{ L"laminarOpticalFlowQuality", 0.0f, 2.0f, 2.0f } }) {
					auto [it, inserted] = effect.parameters.try_emplace(name, fallback);
					if (inserted || !std::isfinite(it->second) || it->second < minimum ||
						it->second > maximum || std::round(it->second) != it->second) {
						it->second = fallback;
						++stats.normalizedOpticalFlowChoices;
					}
				}
				for (std::wstring_view old : { L"motionVectorQuality", L"useMotionVectors", L"useEstimatedDepth", L"enableJitter" })
					stats.removedLegacyParameters += static_cast<uint32_t>(effect.parameters.erase(old));
				break;
			}

			if (effect.name == L"XeSSFG\\XeSS_FrameGeneration_x2_ZeroMV" ||
				effect.name == L"XeSSFG\\XeSS_MultiFrameGeneration_ZeroMV") {
				auto normalizeChoice = [&](std::wstring_view name, int minValue,
					int maxValue, int defaultValue,
					uint32_t& migratedCounter) noexcept {
					auto [it, inserted] = effect.parameters.try_emplace(
						std::wstring(name), static_cast<float>(defaultValue));
					if (inserted) {
						++migratedCounter;
						return;
					}
					const int value = std::isfinite(it->second) ?
						static_cast<int>(std::lround(it->second)) : minValue - 1;
					if (value < minValue || value > maxValue ||
						it->second != static_cast<float>(value)) {
						it->second = static_cast<float>(defaultValue);
						++stats.normalizedOpticalFlowChoices;
					}
				};

				if (effect.name == L"XeSSFG\\XeSS_FrameGeneration_x2_ZeroMV") {
					normalizeChoice(L"opticalFlowMethod", 0, 4, 0,
						stats.migratedMotionVectorChoices);
					normalizeChoice(L"amdOpticalFlowMode", 0, AMD_OPTICAL_FLOW_MAX_QUALITY, 1,
						stats.migratedMotionVectorChoices);
					normalizeChoice(L"nvidiaOpticalFlowQuality", 1, 5, 2,
						stats.migratedMotionVectorChoices);
					normalizeChoice(L"laminarOpticalFlowQuality", 0, 2, 2,
						stats.migratedMotionVectorChoices);
				} else {
					// MFG method 2 used to mean NVOF. It must fall back to None,
					// never clamp to AMDOF or Laminar. Allowed set is {0, 1, 3, 4}.
					{
						auto [it, inserted] = effect.parameters.try_emplace(
							std::wstring(L"opticalFlowMethod"), 0.0f);
						if (inserted) {
							++stats.migratedXeSSMfgSettings;
						} else {
							const int value = std::isfinite(it->second) ?
								static_cast<int>(std::lround(it->second)) : -1;
							const bool allowed = value == 0 || value == 1 || value == 3 || value == 4;
							if (!allowed || it->second != static_cast<float>(value)) {
								it->second = 0.0f;
								++stats.normalizedOpticalFlowChoices;
							}
						}
					}
					normalizeChoice(L"amdOpticalFlowMode", 0, AMD_OPTICAL_FLOW_MAX_QUALITY, 1,
						stats.migratedMotionVectorChoices);
					normalizeChoice(L"laminarOpticalFlowQuality", 0, 2, 2,
						stats.migratedMotionVectorChoices);
					normalizeChoice(L"multiplier", 2, 4, 3,
						stats.migratedXeSSMfgSettings);
					stats.removedXeSSMfgNvidiaParameters +=
						static_cast<uint32_t>(effect.parameters.erase(
							L"nvidiaOpticalFlowQuality"));
				}
			} else if (effect.name == L"Diagnostics\\FrameGuidance_Motion" ||
				effect.name == L"Diagnostics\\FrameGuidance_Confidence") {
				for (const auto& [name, minimum, maximum, fallback] : {
					std::tuple{ L"opticalFlowMethod", 0.0f, 4.0f, 0.0f },
					std::tuple{ L"amdOpticalFlowMode", 0.0f, float(AMD_OPTICAL_FLOW_MAX_QUALITY), 1.0f },
					std::tuple{ L"nvidiaOpticalFlowQuality", 1.0f, 5.0f, 2.0f },
					std::tuple{ L"laminarOpticalFlowQuality", 0.0f, 2.0f, 2.0f } }) {
					auto [it, inserted] = effect.parameters.try_emplace(name, fallback);
					if (inserted || !std::isfinite(it->second) || it->second < minimum ||
						it->second > maximum || std::round(it->second) != it->second) {
						it->second = fallback;
						++stats.normalizedOpticalFlowChoices;
					}
				}
			} else if (effect.name == L"DLSSNR\\DLSSNR_AI_Filter" ||
				effect.name == L"DLSSFG\\DLSS_FrameGeneration" ||
				effect.name == L"FSR3FG\\FSR3_FrameGeneration" ||
				effect.name == L"XeSSFG\\XeSS_FrameGeneration") {
				auto [it, inserted] = effect.parameters.try_emplace(L"laminarOpticalFlowQuality", 2.0f);
				if (inserted || !std::isfinite(it->second) || it->second < 0.0f ||
					it->second > 2.0f || std::round(it->second) != it->second) {
					it->second = 2.0f;
					++stats.normalizedOpticalFlowChoices;
				}
			}
		}

	}
	return stats;
}

bool ScalingModesService::Import(const rapidjson::GenericObject<true, rapidjson::Value>& root, bool loadingSettings,
	uint32_t* renamedCount) noexcept {
	if (renamedCount) *renamedCount = 0;
	auto scalingModesNode = root.FindMember("scalingModes");
	if (scalingModesNode == root.MemberEnd()) {
		return true;
	}

	if (!scalingModesNode->value.IsArray()) {
		return loadingSettings;
	}

	const auto& scalingModesArray = scalingModesNode->value.GetArray();
	const rapidjson::SizeType size = scalingModesArray.Size();
	if (size == 0) {
		return true;
	}

	std::vector<ScalingMode> scalingModes;
	scalingModes.reserve(size);
	bool hdrMigrated = false;

	for (const auto& elem : scalingModesArray) {
		if (!elem.IsObject()) {
			if (loadingSettings) {
				continue;
			} else {
				return false;
			}
		}

		if (!LoadScalingMode(elem.GetObj(), scalingModes.emplace_back(), loadingSettings)) {
			if (loadingSettings) {
				scalingModes.pop_back();
			} else {
				return false;
			}
		}
		else if (elem.HasMember("hdr") && !scalingModes.back().hdrMigrationBackup.empty()) hdrMigrated = true;
	}

	if (scalingModes.empty()) {
		return true;
	}
	if (loadingSettings && hdrMigrated) {
		// AppSettings preserves the complete original configuration before the
		// first migration write; each group also retains its original JSON.
		AppSettings::Get().MarkConfigMigrationNeeded();
	}

	// Existing trial modes are already materialized. Older generic migrations
	// can remove or normalize nodes and must not rewrite their recovered chain.
	bool migratedXeSS = false;
	for (auto& mode : scalingModes) {
		if (mode.hdrMigrationInvalid || !mode.hdrMigrationBackup.empty()) continue;
		auto eligible = std::span(&mode, 1);
		migratedXeSS |= MigrateXeSSFGEffects(eligible);
	}
	if (migratedXeSS && loadingSettings) {
		AppSettings::Get().MarkConfigMigrationNeeded();
	}

	bool migratedR1 = false;
	for (auto& mode : scalingModes) {
		if (mode.hdrMigrationInvalid) continue;
		for (auto& effect : mode.effects) {
			if (effect.isRecoveryInvalid) continue;
			// Recovered chains retain their raw backup and non-RTX nodes. Exact
			// legacy RTX identities still need the supported canonical mapping.
			if (!mode.hdrMigrationBackup.empty() && RTXVideoFamily(std::wstring_view(effect.name)) < 0) continue;
			migratedR1 |= MigrateEffectParametersR1(effect);
		}
	}
	if (migratedR1) {
		Logger::Get().Info("v0.6.7-r1: migrated RTX Video strength / DLSSNR automatic HDR parameters");
		if (loadingSettings) AppSettings::Get().MarkConfigMigrationNeeded();
	}

	// Independent compatibility migration also applies to valid recovered
	// HDR chains. Their original JSON/backup strings are never rewritten.
	bool migratedVfg = false;
	for (auto& mode : scalingModes) {
		if (mode.hdrMigrationInvalid) continue;
		for (auto& effect : mode.effects) {
			if (!effect.isRecoveryInvalid) migratedVfg |= MigrateNvidiaVfxVfgModel(effect);
		}
	}
	if (migratedVfg) {
		Logger::Get().Info("Nvidia VFX VFG: migrated retired High model to Balanced");
		if (loadingSettings) AppSettings::Get().MarkConfigMigrationNeeded();
	}

	bool migratedFg = false;
	for (auto& mode : scalingModes) {
		if (mode.hdrMigrationInvalid) continue;
		for (auto& effect : mode.effects) {
			if (!effect.isRecoveryInvalid) migratedFg |= NormalizeFrameGenerationParameters(effect);
		}
	}
	if (migratedFg) {
		if (loadingSettings) AppSettings::Get().MarkConfigMigrationNeeded();
		Logger::Get().Info("FG settings migration: FSR3 requires optical flow (default AMDOF Quality); retired per-effect duplicate filter removed; common settings preserved");
	}

	bool migratedNr = false;
	for (auto& mode : scalingModes) {
		if (mode.hdrMigrationInvalid) continue;
		for (auto& effect : mode.effects) {
			if (!effect.isRecoveryInvalid && effect.name == L"DLSSNR\\DLSSNR_AI_Filter") {
				migratedNr |= NormalizeDLSSNRDetailParameters(effect.parameters);
				migratedNr |= NormalizeDLSSNRFlowDependencies([&](std::string_view name, float fallback) {
					const auto it = effect.parameters.find(StrHelper::UTF8ToUTF16(name));
					return it == effect.parameters.end() ? fallback : it->second;
				}, [&](std::string_view name, float value) { effect.parameters[StrHelper::UTF8ToUTF16(name)] = value; });
			}
			// Normalize retired AMDOF HigherQuality (2) -> Quality (1) even on recovered HDR chains.
			if (!effect.isRecoveryInvalid && !mode.hdrMigrationBackup.empty()) {
				auto amdIt = effect.parameters.find(L"amdOpticalFlowMode");
				if (amdIt != effect.parameters.end() && amdIt->second > float(AMD_OPTICAL_FLOW_MAX_QUALITY)) {
					amdIt->second = 1.0f;
					migratedNr = true;
				}
			}
		}
	}
	if (migratedNr && loadingSettings) AppSettings::Get().MarkConfigMigrationNeeded();

	const V065NormalizationStats normalization =
		NormalizeV065ScalingModes(scalingModes);
	if (normalization.Changed()) {
		if (loadingSettings) AppSettings::Get().MarkConfigMigrationNeeded();
		Logger::Get().Info(fmt::format(
			"v0.6.5 scaling-mode normalization: migratedGuidanceModes={} "
			"removedDepthParameters={} removedLegacyParameters={} "
			"clampedParameters={} removedDepthDiagnostics={} fallbacks={} "
			"migratedMotionVectorChoices={} normalizedOpticalFlowChoices={} "
			"migratedXeSSMfgSettings={} removedXeSSMfgNvidiaParameters={}",
			normalization.migratedGuidanceModes,
			normalization.removedDepthParameters,
			normalization.removedLegacyParameters,
			normalization.clampedParameters,
			normalization.removedDepthDiagnostics,
			normalization.insertedFallbacks,
			normalization.migratedMotionVectorChoices,
			normalization.normalizedOpticalFlowChoices,
			normalization.migratedXeSSMfgSettings,
			normalization.removedXeSSMfgNvidiaParameters));
	}

	std::vector<ScalingMode>& settings = AppSettings::Get().ScalingModes();
	// Preserve legacy groups on startup so the user can identify and rename them.
	// Explicit imports keep every chain while assigning unique names in batch order.
	if (!loadingSettings) {
		for (size_t i = 0; i < scalingModes.size(); ++i) {
			auto& mode = scalingModes[i];
			const auto uniqueName = ScalingModeNames::Unique(mode.name, [&](std::wstring_view candidate) {
				if (ScalingModeNames::Contains(settings, candidate)) return true;
				for (size_t j = 0; j < i; ++j) {
					if (ScalingModeNames::Equal(scalingModes[j].name, candidate)) return true;
				}
				return false;
			});
			if (ScalingModeNames::Trim(mode.name) != uniqueName && renamedCount) ++*renamedCount;
			mode.name = uniqueName;
		}
	}
	settings.insert(
		settings.end(),
		std::make_move_iterator(scalingModes.begin()),
		std::make_move_iterator(scalingModes.end())
	);

	ScalingModeAdded.Invoke(EffectAddedWay::Import);

	if (!loadingSettings) {
		AppSettings::Get().SaveAsync();
	}

	return true;
}

}
