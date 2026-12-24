#include "pch.h"
#include "EffectParametersViewModel.h"
#if __has_include("EffectParameterGroupViewModel.g.cpp")
#include "EffectParameterGroupViewModel.g.cpp"
#endif
#if __has_include("OKLabSectionItem.g.cpp")
#include "OKLabSectionItem.g.cpp"
#endif
#if __has_include("OKLabSwatchItem.g.cpp")
#include "OKLabSwatchItem.g.cpp"
#endif
#if __has_include("ScalingModeParameter.g.cpp")
#include "ScalingModeParameter.g.cpp"
#endif
#if __has_include("EffectParametersViewModel.g.cpp")
#include "EffectParametersViewModel.g.cpp"
#endif
#if __has_include("FrayxelCapabilityItem.g.cpp")
#include "FrayxelCapabilityItem.g.cpp"
#endif
#include "StrHelper.h"
#include "AppSettings.h"
#include "ScalingModesService.h"
#include "ScalingMode.h"
#include "EffectsService.h"
#include "EffectDesc.h"
#include "EffectParameterValue.h"
#include "EffectParameterRules.h"
#include "DLSSFGParameters.h"
#include "FrayxelFGParameters.h"
#include "EffectParameterPopupLayout.h"
#include "HdrParameterPolicy.h"
#include "NvidiaVfxParameterPolicy.h"
#include "ScalingService.h"
#include "EffectParameterLocalization.h"
#include "App.h"
#include "EffectPickerModel.h"
#include "ToastService.h"
#include "OKLabParameters.h"
#include "ParameterItems.h"
#include "ErrorService.h"
#include "HdrDisplayStatus.h"
#include "MainWindow.h"
#include "Win32Helper.h"

using namespace Magpie;

namespace winrt::Magpie::implementation {

EffectParameterGroupViewModel::EffectParameterGroupViewModel(
	hstring label,
	std::vector<IInspectable>&& params,
	bool isCard
) : _label(std::move(label)), _isCard(isCard) {
	_params = single_threaded_observable_vector(std::move(params));
	RefreshVisibility();
}

void EffectParameterGroupViewModel::UpdateParameters(const std::vector<IInspectable>& parameters) {
	SynchronizeParameterItems(_params, parameters);
	RefreshVisibility();
}

void EffectParameterGroupViewModel::RefreshVisibility() {
	bool visible = false;
	if (_params) {
		for (const IInspectable& item : _params) {
			if (get_self<ScalingModeParameter>(
				item.as<Magpie::ScalingModeParameter>())->IsVisible()) {
				visible = true;
				break;
			}
		}
	}
	if (_isVisible == visible) return;
	_isVisible = visible;
	RaisePropertyChanged(L"IsVisible");
}

void EffectParameterGroupViewModel::ShowLeadingSeparator(bool value) {
	if (_showLeadingSeparator == value) return;
	_showLeadingSeparator = value;
	RaisePropertyChanged(L"ShowLeadingSeparator");
}

// 限制保存频率
// 1 秒内没有新的调用才执行保存
void EffectParametersViewModel::_LazySaveAppSettings() {
	// Debounce entirely on the UI dispatcher. A thread-pool delay used to read
	// lastInvokeTime concurrently with parameter edits on the UI thread.
	static const auto timer = [] {
		auto value = App::Get().Dispatcher().CreateTimer();
		value.Interval(std::chrono::seconds(1));
		value.IsRepeating(false);
		value.Tick([](auto const&, auto const&) { AppSettings::Get().SaveAsync(); });
		return value;
	}();
	timer.Stop();
	timer.Start();
}

EffectParametersViewModel::EffectParametersViewModel(uint32_t scalingModeIdx, uint32_t effectIdx)
	: _scalingModeIdx(scalingModeIdx), _effectIdx(effectIdx)
{
	ScalingMode& scalingMode = ScalingModesService::Get().GetScalingMode(_scalingModeIdx);
	_effectInfo = EffectsService::Get().GetEffect(scalingMode.effects[_effectIdx].name);
	const bool isDlssnr = scalingMode.effects[_effectIdx].name ==
		L"DLSSNR\\DLSSNR_AI_Filter";

	phmap::flat_hash_map<std::wstring, float>& params = _Data();

	struct GroupBuilder {
		std::string name;
		std::vector<IInspectable> params;
	};
	std::vector<GroupBuilder> groupBuilders;
	auto getGroup = [&](const std::string& name) -> std::vector<IInspectable>& {
		auto it = std::ranges::find(groupBuilders, name, &GroupBuilder::name);
		if (it == groupBuilders.end()) {
			it = groupBuilders.emplace(groupBuilders.end(), GroupBuilder{ name });
		}
		return it->params;
	};
	auto displayParams = _effectInfo->params;
	const std::string effectNameUtf8 = StrHelper::UTF16ToUTF8(_effectInfo->name);
	const bool isOklab = scalingMode.effects[_effectIdx].name == L"OKLabImageAdjustment";
	EffectParameterLocalization::Localize(effectNameUtf8, displayParams);
	if (isOklab) {
		_cachedTooltips.reserve(displayParams.size());
		for (const auto& dp : displayParams) {
			_cachedTooltips.push_back(to_hstring(EffectParameterLocalization::Tooltip(effectNameUtf8, dp, true)));
		}
	}
	auto isWideOklabParam = [&](std::string_view name) noexcept {
		return isOklab && (name == "exposure" || name == "contrast" || name == "gamma" ||
			name == "hue" || name == "skinHue" || name == "wheel0Hue" || name == "wheel1Hue" ||
			name == "wheel2Hue" || name == "sourceKelvin" || name == "targetKelvin" ||
			name == "referenceWhite" || name == "peakNits" || name.starts_with("gain") ||
			name.starts_with("matrix"));
	};
	com_ptr<ScalingModeParameter> residualToggle;
	std::array<com_ptr<ScalingModeParameter>, 3> passMaskToggles;
	const bool isFrayxel = _effectInfo->name == FRAYXEL_FG_EFFECT_NAME_W;
	for (uint32_t i = 0, size = (uint32_t)displayParams.size(); i < size; ++i) {
		EffectParameterDesc param = displayParams[i];
		const auto category = params.find(L"category");
		FilterNvidiaVfxVsrChoices(effectNameUtf8, param,
			NvidiaVfxCategory(category == params.end() ? 0.f : category->second));

		std::optional<float> paramValue;
		if (_effectInfo->name == L"Color\\SDR_to_HDR" && param.name == "nativeWhiteNits")
			paramValue = NativeHdrWhiteValue(params, std::wstring(L"nativeWhiteNits"), std::wstring(L"whiteNits"), std::wstring(L"exposure"));
		{
			auto it = params.find(StrHelper::UTF8ToUTF16(param.name));
			if (it != params.end()) {
				paramValue = it->second;
			}
		}
		const float defaultValue = param.constant.index() == 0
			? std::get<0>(param.constant).defaultValue
			: static_cast<float>(std::get<1>(param.constant).defaultValue);
		const float normalizedValue = NormalizeEffectParameterValue(
			param, paramValue.value_or(defaultValue));

		if (IsChoiceEffectParameter(param)) {
			std::vector<std::pair<int, hstring>> choices;
			choices.reserve(param.choices.size());
			for (const EffectParameterChoice& choice : param.choices) {
				choices.emplace_back(choice.value,
					hstring(StrHelper::UTF8ToUTF16(choice.label)));
			}
			auto paramItem = make_self<ScalingModeParameter>(
				i,
				hstring(StrHelper::UTF8ToUTF16(
					param.label.empty() ? param.name : param.label)),
				isDlssnr && (IsDLSSNRPerformanceParameter(param.name) || param.name == "laminarOpticalFlowQuality" || param.name == "antiFlicker" || param.name == "modelPreset")
					? double(paramValue.value_or(defaultValue)) : double(normalizedValue),
				std::move(choices),
				double(defaultValue));
			paramItem->PropertyChanged({
				this, &EffectParametersViewModel::_ScalingModeParameter_PropertyChanged });
			_parameterImpls.push_back(paramItem);
			getGroup(param.group).push_back(*paramItem);
		} else if (param.constant.index() == 0) {
			const EffectConstant<float>& constant = std::get<0>(param.constant);
			auto paramItem = make_self<ScalingModeParameter>(
				i,
				hstring(StrHelper::UTF8ToUTF16(param.label.empty() ? param.name : param.label)),
				normalizedValue,
				constant.minValue,
				constant.maxValue,
				constant.step,
				defaultValue
			);
			paramItem->ConfigureDescriptor(param);
			if (isWideOklabParam(param.name)) paramItem->AllowNumericTextInput(true);
			paramItem->PropertyChanged({
				this, &EffectParametersViewModel::_ScalingModeParameter_PropertyChanged });

			_parameterImpls.push_back(paramItem);
			getGroup(param.group).push_back(*paramItem);
		} else {
			const EffectConstant<int>& constant = std::get<1>(param.constant);
			if (constant.minValue == 0 && constant.maxValue == 1 && constant.step == 1) {
				auto paramItem = make_self<ScalingModeParameter>(
					i,
					hstring(StrHelper::UTF8ToUTF16(param.label.empty() ? param.name : param.label)),
					std::abs(normalizedValue) > FLOAT_EPSILON<float>,
					std::abs(defaultValue) > FLOAT_EPSILON<float>
				);
				paramItem->PropertyChanged({
					this, &EffectParametersViewModel::_ScalingModeParameter_PropertyChanged });
				_parameterImpls.push_back(paramItem);
				const size_t pass = DLSSNRParameterPass(param.name)-1;
				const auto baseName = DLSSNRBaseParameter(param.name);
				if (isDlssnr && baseName == "uiCorrection" && passMaskToggles[pass]) {
					passMaskToggles[pass]->Companion(*paramItem);
				} else if (isDlssnr && param.name == "performanceShowAdvanced" && residualToggle) {
					residualToggle->Companion(*paramItem);
				} else {
					getGroup(param.group).push_back(*paramItem);
					if (isDlssnr && param.name == "residualShowAdvanced") residualToggle = paramItem;
					if (isDlssnr && baseName == "useAutoMask") passMaskToggles[pass] = paramItem;
				}
			} else {
				auto paramItem = make_self<ScalingModeParameter>(
					i,
					hstring(StrHelper::UTF8ToUTF16(param.label.empty() ? param.name : param.label)),
					normalizedValue,
					(float)constant.minValue,
					(float)constant.maxValue,
					(float)constant.step,
					defaultValue
				);
				paramItem->ConfigureDescriptor(param);
				if (isWideOklabParam(param.name)) paramItem->AllowNumericTextInput(true);
				if (isFrayxel) {
					if (param.name == "adaptiveRefreshRatio") paramItem->ValueSuffix(L"%");
					else if (param.name == "adaptiveTargetFps") paramItem->ValueSuffix(L" FPS");
				}
				paramItem->PropertyChanged({
					this, &EffectParametersViewModel::_ScalingModeParameter_PropertyChanged });

				_parameterImpls.push_back(paramItem);
				getGroup(param.group).push_back(*paramItem);
			}
		}
	}
	_headerParams = single_threaded_vector<IInspectable>();
	const bool isHdrToSdrEffect = scalingMode.effects[_effectIdx].name == L"Color\\HDR_to_SDR";
	if (isDlssnr) {
		_RebuildDLSSNRGroups();
	} else {
		std::vector<IInspectable> groups;
		groups.reserve(groupBuilders.size());
		_sourceGroups.reserve(groupBuilders.size());
		for (GroupBuilder& builder : groupBuilders) {
			if (isHdrToSdrEffect) {
				std::erase_if(builder.params, [&](const IInspectable& item) {
					const auto param = get_self<ScalingModeParameter>(item.as<Magpie::ScalingModeParameter>());
					if (_effectInfo->params[param->Index()].name == "mode") {
						_headerParams.Append(item);
						return true;
					}
					return false;
				});
			}
			if (builder.params.empty()) continue;
			if (ClassifyFrameGenerationEffect(std::wstring_view(_effectInfo->name)) ==
				FrameGenerationEffectKind::None) {
				std::stable_partition(
					builder.params.begin(), builder.params.end(),
					[](const IInspectable& item) {
						return get_self<ScalingModeParameter>(
							item.as<Magpie::ScalingModeParameter>())->IsBoolean();
					});
			}
			auto group = make_self<EffectParameterGroupViewModel>(
				hstring(StrHelper::UTF8ToUTF16(builder.name)),
				std::move(builder.params));
			groups.push_back(*group);
			_sourceGroups.push_back(std::move(group));
		}
		if (!groups.empty()) {
			_groups = single_threaded_vector(std::move(groups));
		}
	}
	if (isOklab) {
		_OKInitNavItems();
		_OKInitSwatches();
		_OKRefreshLutStatus();
	}
	if (IsFrayxelFG()) {
		_InitFrayxelCapabilities();
	}
	_SynchronizeParameters();
	if (isDlssnr) {
		_runtimeStatusChangedRevoker = ErrorService::Get().Changed(auto_revoke,
			[this] { _RefreshRuntimeResolution(); });
	}
	if (IsOKLab()) { _OKRefreshSourceGroup(); _RefreshVisibleGroups(); _OKUpdateNavItems(); _OKUpdateSwatches(); }
	_parameterChangedRevoker = ScalingModesService::Get().EffectParametersChanged(
		auto_revoke, [this](uint32_t mode, uint32_t effect) {
			if (_IsRemoved() || mode != _scalingModeIdx) return;
			if (effect == _effectIdx) _SynchronizeParameters();
			else { _RefreshConditionalVisibility(); _RefreshVisibleGroups(); }
		});
}

void EffectParametersViewModel::UpdateLayoutSize(double availableWidth, double availableHeight) {
	_contentWidth = IsDLSSNR() ? 10000.0 : std::max(availableWidth, 1.0);
	RaisePropertyChanged(L"ContentWidth");
	_contentMaxHeight = IsDLSSNR() ? 10000.0 : GetEffectParameterContentHeight(availableHeight, IsOKLab());
	RaisePropertyChanged(L"ContentMaxHeight");
	if (IsOKLab()) {
		// Nav rail (196) + divider (1) + scroll padding (32) + scrollbar (16) + card padding/border (34)
		const double rightInner = std::max(240.0, availableWidth - 279.0);
		const double colWidth = rightInner < 520.0
			? std::clamp(std::floor(rightInner - 12.0), 220.0, 480.0)
			: std::clamp(std::floor((rightInner - 20.0) / 2.0), 250.0, 340.0);
		for (const auto& parameter : _parameterImpls) {
			parameter->OKLabRowWidth(colWidth);
		}
		RaisePropertyChanged(L"OKWheelImage");
	}
	_RefreshVisibleGroups();
}

bool EffectParametersViewModel::IsDLSSNR() const noexcept {
	return !_IsRemoved() && _effectInfo && _effectInfo->name == L"DLSSNR\\DLSSNR_AI_Filter";
}

bool EffectParametersViewModel::IsFrayxelFG() const noexcept {
	return !_IsRemoved() && _effectInfo && _effectInfo->name == L"FrayxelFG\\Frayxel_FrameGeneration";
}

void EffectParametersViewModel::_SetFrayxelPresetIndex(int32_t value) {
	if (!IsFrayxelFG() || value < 0) return;
	const auto normalized = NormalizeFrayxelQualityPreset(static_cast<float>(value));
	const int32_t next = static_cast<int32_t>(normalized);
	if (_frayxelPresetIndex == next) return;
	_frayxelPresetIndex = next;
	_Data()[L"qualityPreset"] = static_cast<float>(next);
	{
		const bool wasSync = std::exchange(_synchronizing, true);
		auto restore = wil::scope_exit([this, wasSync] { _synchronizing = wasSync; });
		for (const auto& p : _parameterImpls) {
			if (_effectInfo->params[p->Index()].name == "qualityPreset") {
				p->SynchronizeValue(static_cast<float>(next));
				break;
			}
		}
	}
	_RefreshFrayxelCapabilities();
	RaisePropertyChanged(L"IsFrayxelPresetStandard");
	RaisePropertyChanged(L"IsFrayxelPresetBalanced");
	RaisePropertyChanged(L"IsFrayxelPresetPerformance");
	RaisePropertyChanged(L"IsFrayxelPresetModified");
	RaisePropertyChanged(L"HasModifiedParameters");
	ScalingService::Get().EffectParameterEdited(_scalingModeIdx, _effectIdx, "qualityPreset", static_cast<float>(next));
	ScalingModesService::Get().EffectParametersChanged.Invoke(_scalingModeIdx, _effectIdx);
	_LazySaveAppSettings();
}

void EffectParametersViewModel::ResetFrayxelPreset() {
	_SetFrayxelPresetIndex(1);
}

hstring EffectParametersViewModel::FrayxelPresetHeader() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return loader.GetString(L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Label");
}

hstring EffectParametersViewModel::FrayxelPresetTooltip() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return loader.GetString(L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Description");
}

hstring EffectParametersViewModel::FrayxelPresetStandardLabel() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return loader.GetString(L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_0");
}

hstring EffectParametersViewModel::FrayxelPresetBalancedLabel() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return loader.GetString(L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_1");
}

hstring EffectParametersViewModel::FrayxelPresetPerformanceLabel() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return loader.GetString(L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_2");
}

void EffectParametersViewModel::_InitFrayxelCapabilities() {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	static constexpr std::array<const wchar_t*, 5> kCapLabelKeys{
		L"FrayxelFG_Cap_FullResFlow",
		L"FrayxelFG_Cap_FullPrecisionLuma",
		L"FrayxelFG_Cap_OcclusionGuard",
		L"FrayxelFG_Cap_ColoredHud",
		L"FrayxelFG_Cap_GuardedPan"
	};
	std::vector<IInspectable> items;
	items.reserve(kCapLabelKeys.size());
	_frayxelCapabilityImpls.clear();
	_frayxelCapabilityImpls.reserve(kCapLabelKeys.size());
	for (const wchar_t* key : kCapLabelKeys) {
		auto item = make_self<FrayxelCapabilityItem>(loader.GetString(key), hstring(), false);
		_frayxelCapabilityImpls.push_back(item);
		items.push_back(*item);
	}
	_frayxelCapabilities = single_threaded_vector(std::move(items));
	_RefreshFrayxelCapabilities();
}

void EffectParametersViewModel::_RefreshFrayxelCapabilities() {
	if (_frayxelCapabilityImpls.size() != 5) return;
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const FrayxelQualityPreset preset = NormalizeFrayxelQualityPreset(_frayxelPresetIndex);
	const FrayxelPresetCapabilities cap = GetFrayxelPresetCapabilities(preset);
	_frayxelCapabilityImpls[0]->Update(
		loader.GetString(cap.fullResFlow ? L"FrayxelFG_CapStatus_FullRes" : L"FrayxelFG_CapStatus_HalfRes"),
		cap.fullResFlow);
	_frayxelCapabilityImpls[1]->Update(
		loader.GetString(cap.fullPrecisionLuma ? L"FrayxelFG_CapStatus_FullFp16" : L"FrayxelFG_CapStatus_SdrCompact"),
		cap.fullPrecisionLuma);
	_frayxelCapabilityImpls[2]->Update(
		loader.GetString(cap.occlusionEdgeGuard ? L"FrayxelFG_CapStatus_On" : L"FrayxelFG_CapStatus_Off"),
		cap.occlusionEdgeGuard);
	_frayxelCapabilityImpls[3]->Update(
		loader.GetString(cap.coloredHudProtection ? L"FrayxelFG_CapStatus_On" : L"FrayxelFG_CapStatus_Off"),
		cap.coloredHudProtection);
	_frayxelCapabilityImpls[4]->Update(
		loader.GetString(cap.guardedPan ? L"FrayxelFG_CapStatus_Auto" : L"FrayxelFG_CapStatus_Off"),
		cap.guardedPan);
}

bool EffectParametersViewModel::IsComplexEffect() const noexcept {
	return IsOKLab() || IsDLSSNR() || _parameterImpls.size() > 10;
}

void EffectParametersViewModel::DLSSNRTab(int32_t value) {
	if (!IsDLSSNR() || value < 0) return;
	value = std::clamp(value, 0, 2);
	if (_dlssnrTab == value) return;
	_dlssnrTab = value;
	RaisePropertyChanged(L"DLSSNRTab");
	_RebuildDLSSNRGroups();
	_RefreshConditionalVisibility();
	_RefreshVisibleGroups();
}

IVector<hstring> EffectParametersViewModel::DLSSNRTabs() const {
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	return ::Magpie::MakeEffectChoiceItems({
		loader.GetString(L"EffectParam_DLSSNR_Tab_ModelPasses"),
		loader.GetString(L"EffectParam_DLSSNR_Tab_Detail"),
		loader.GetString(L"EffectParam_DLSSNR_Tab_Performance")
	});
}

void EffectParametersViewModel::_RebuildDLSSNRGroups() {
	if (!IsDLSSNR() || !_effectInfo) return;
	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	auto findParam = [&](std::string_view name) -> com_ptr<ScalingModeParameter> {
		for (const auto& p : _parameterImpls) {
			if (_effectInfo->params[p->Index()].name == name) return p;
		}
		return nullptr;
	};
	for (const auto& p : _parameterImpls) {
		p->Subheader({});
	}

	std::vector<IInspectable> headerList;
	if (_dlssnrTab == 0) {
		if (auto p = findParam("modelPreset")) headerList.push_back(*p);
		if (auto p = findParam("multiPass")) headerList.push_back(*p);
	}
	const bool hadHeader = HasHeaderParams();
	SynchronizeParameterItems(_headerParams, headerList);
	if (hadHeader != HasHeaderParams()) {
		RaisePropertyChanged(L"HasHeaderParams");
		RaisePropertyChanged(L"ShowDlssNrHeaderParams");
		RaisePropertyChanged(L"ShowHdrHeaderParams");
	}

	_sourceGroups.clear();
	auto addCard = [&](std::wstring_view titleKey, std::initializer_list<std::string_view> names) {
		std::vector<IInspectable> items;
		for (auto name : names) {
			if (auto p = findParam(name)) items.push_back(*p);
		}
		hstring label = titleKey.empty() ? hstring() : loader.GetString(hstring(titleKey));
		_sourceGroups.push_back(make_self<EffectParameterGroupViewModel>(std::move(label), std::move(items), true));
	};

	if (_dlssnrTab == 0) {
		addCard(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_1",
			{ "style", "intensity", "localToneStrength", "localStructureStrength", "skinStructureStrength", "useAutoMask" });
		addCard(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_2",
			{ "pass2_style", "pass2_intensity", "pass2_localToneStrength", "pass2_localStructureStrength", "pass2_skinStructureStrength", "pass2_useAutoMask" });
		addCard(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_3",
			{ "pass3_style", "pass3_intensity", "pass3_localToneStrength", "pass3_localStructureStrength", "pass3_skinStructureStrength", "pass3_useAutoMask" });
	} else if (_dlssnrTab == 1) {
		addCard(L"EffectParam_DLSSNR_Section_DetailStrength",
			{ "residualMultiplier", "residualSaturation", "residualLightness", "shadowStructureMultiplier", "residualMidtoneStrength", "reflectionGlowMultiplier" });
		addCard(L"EffectParam_DLSSNR_Section_Protection",
			{ "residualHueProtection", "residualChromaProtection", "residualDarkProtection", "residualHighlightProtection", "residualLocalCompression" });
		if (auto p = findParam("residualDebugView")) {
			p->Subheader(loader.GetString(L"EffectParam_DLSSNR_Section_Diagnostics"));
		}
		addCard(L"EffectParam_DLSSNR_Section_FreqBands",
			{ "residualLowFrequencyGain", "residualDetailGain", "residualDebugView" });
	} else {
		addCard(L"EffectParam_DLSSNR_Section_ResolutionCadence",
			{ "resolutionControl", "inputResolutionPercent", "processingMode", "sparseUpdateInterval", "residualTransfer" });
		addCard(L"EffectParam_DLSSNR_Section_FlowStability",
			{ "opticalFlowMethod", "amdOpticalFlowMode", "nvidiaOpticalFlowQuality", "laminarOpticalFlowQuality", "antiFlicker", "antiFlickerTimeMs" });
	}
	_visibleParameters.clear();
}

bool EffectParametersViewModel::HasModifiedParameters() const noexcept {
	for (const auto& parameter : _parameterImpls) {
		if (parameter->IsModified()) return true;
	}
	return false;
}

void EffectParametersViewModel::ResetAllParameters() {
	if (_IsRemoved()) return;
	if (IsOKLab()) {
		OKResetAll();
		return;
	}
	auto& values = _Data();
	values.clear();
	_SynchronizeParameters();
	ScalingModesService::Get().EffectParametersChanged.Invoke(_scalingModeIdx, _effectIdx);
	_LazySaveAppSettings();
	RaisePropertyChanged(L"HasModifiedParameters");
}

void EffectParametersViewModel::HdrAdvancedExpanded(bool value) {
	if (_hdrAdvancedExpanded == value) return;
	_hdrAdvancedExpanded = value;
	RaisePropertyChanged(L"HdrAdvancedExpanded");
	RaisePropertyChanged(L"HdrAdvancedGlyph");
	_RefreshConditionalVisibility();
	_RefreshVisibleGroups();
}

void EffectParametersViewModel::_RefreshDetectedMonitorWhite() {
	float detected = 0.0f;
	if (const HWND hwnd = App::Get().MainWindow().Handle()) {
		if (const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
			if (IsHdrMonitorActive(mon)) {
				const float nits = Win32Helper::GetMonitorSdrWhiteNits(mon);
				if (std::isfinite(nits) && nits >= 80.0f) detected = std::round(nits);
			}
		}
	}
	if (detected < 80.0f) {
		EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
			auto* out = reinterpret_cast<float*>(lParam);
			if (IsHdrMonitorActive(hMon)) {
				const float nits = Win32Helper::GetMonitorSdrWhiteNits(hMon);
				if (std::isfinite(nits) && nits >= 80.0f) {
					*out = std::round(nits);
					return FALSE;
				}
			}
			return TRUE;
		}, reinterpret_cast<LPARAM>(&detected));
	}
	_detectedMonitorWhiteNits = std::clamp(detected, 0.0f, 10000.0f);
}

void EffectParametersViewModel::MatchDisplayWhite() {
	if (_IsRemoved() || _detectedMonitorWhiteNits < 80.0f || !_effectInfo) return;
	const std::string_view targetParam = _effectInfo->name == L"Color\\SDR_to_HDR"
		? std::string_view("nativeWhiteNits")
		: (_effectInfo->name == L"Color\\HDR_to_SDR" ? std::string_view("whiteNits") : std::string_view());
	if (targetParam.empty()) return;
	for (const auto& parameter : _parameterImpls) {
		if (_effectInfo->params[parameter->Index()].name == targetParam && parameter->IsVisible() && parameter->IsEnabled()) {
			const double clamped = std::clamp(double(_detectedMonitorWhiteNits), parameter->Minimum(), parameter->Maximum());
			parameter->Value(clamped);
			break;
		}
	}
}

void EffectParametersViewModel::_RefreshVisibleGroups() {
	// Conditional rows must not recreate surviving controls while a ComboBox is
	// committing a selection. Keep the group and row collections observable and
	// update only inserted/removed items, preserving the native popup/focus owner.
	std::vector<uint32_t> signature;
	for (const auto& group : _sourceGroups) {
		signature.push_back(UINT32_MAX);
		for (const auto& item : group->Params()) {
			const auto parameter = get_self<ScalingModeParameter>(item.as<Magpie::ScalingModeParameter>());
			if (parameter->IsVisible()) signature.push_back(parameter->Index());
		}
	}
	if (signature == _visibleParameters) return;
	_visibleParameters = std::move(signature);
	std::vector<IInspectable> groups;
	const bool initialize = _groupImpls.empty();
	_groupImpls.resize(_sourceGroups.size());
	for (size_t index = 0; index < _sourceGroups.size(); ++index) {
		const auto& source = _sourceGroups[index];
		std::vector<IInspectable> visible;
		for (const auto& item : source->Params()) {
			if (get_self<ScalingModeParameter>(item.as<Magpie::ScalingModeParameter>())->IsVisible()) visible.push_back(item);
		}
		auto& group = _groupImpls[index];
		if (!group || group->Label() != source->Label() || group->IsCard() != source->IsCard()) {
			group = make_self<EffectParameterGroupViewModel>(source->Label(), std::move(visible), source->IsCard());
		} else group->UpdateParameters(visible);
		if (group->Params().Size() == 0) continue;
		group->ShowLeadingSeparator(!source->IsCard() && !IsOKLab() && !groups.empty());
		groups.push_back(*group);
	}
	if (initialize) {
		_groups = single_threaded_observable_vector(std::move(groups));
		RaisePropertyChanged(L"Groups");
	} else SynchronizeParameterItems(_groups, groups);
}

// 应确保被删除后依然处于合法的状态，调用任何方法都不会崩溃，见 ScalingModeItem::_IsRemoved
bool EffectParametersViewModel::_IsRemoved() const noexcept {
	return _scalingModeIdx == std::numeric_limits<uint32_t>::max() ||
		_effectIdx == std::numeric_limits<uint32_t>::max();
}

void EffectParametersViewModel::_ScalingModeParameter_PropertyChanged(
	IInspectable const& sender,
	PropertyChangedEventArgs const& args
) {
	if (_IsRemoved() || _synchronizing ||
		(args.PropertyName() != L"Value" &&
		 args.PropertyName() != L"BooleanValue" &&
		 args.PropertyName() != L"ChoiceValue")) {
		return;
	}

	const auto parameter = sender.try_as<Magpie::ScalingModeParameter>();
	if (!parameter) return;
	ScalingModeParameter* paramImpl = get_self<ScalingModeParameter>(parameter);
	const auto expectedProperty = paramImpl->IsBoolean() ? L"BooleanValue" :
		paramImpl->IsChoice() ? L"ChoiceValue" : L"Value";
	if (args.PropertyName() != expectedProperty || !paramImpl->IsEnabled()) return;
	if (paramImpl->Index() >= _effectInfo->params.size()) return;
	TraceParameterFlyout("parameter.edit.begin", uintptr_t(paramImpl), paramImpl->Index(),
		paramImpl->IsChoice() ? paramImpl->ChoiceValue() : 0);
	auto traceEnd = wil::scope_exit([paramImpl] {
		TraceParameterFlyout("parameter.edit.end", uintptr_t(paramImpl));
	});
	const std::string& effectName = _effectInfo->params[paramImpl->Index()].name;
	if (IsOKLab()) _OKPushUndo(false, paramImpl->Index());
	if (_effectInfo->name == L"RTXVideo\\RTXVideo_VSR" && effectName == "category") {
		auto& item = ScalingModesService::Get().GetScalingMode(_scalingModeIdx).effects[_effectIdx];
		ChangeNvidiaVfxVsrCategory(item, paramImpl->ChoiceValue());
		_SynchronizeParameters();
	} else {
	_Data()[StrHelper::UTF8ToUTF16(effectName)] = paramImpl->IsBoolean()
		? static_cast<float>(paramImpl->BooleanValue())
		: paramImpl->IsChoice()
			? static_cast<float>(paramImpl->ChoiceValue())
			: static_cast<float>(paramImpl->Value());
		if (_effectInfo->name == L"DLSSNR\\DLSSNR_AI_Filter") {
			auto& values = _Data();
			if (NormalizeDLSSNRParameterEdit(effectName, [&](std::string_view name, float fallback) {
				const auto it = values.find(StrHelper::UTF8ToUTF16(name));
				return it == values.end() ? fallback : it->second;
			}, [&](std::string_view name, float value) { values[StrHelper::UTF8ToUTF16(name)] = value; })) {
				_SynchronizeParameters();
			}
		} else if (_effectInfo->name == L"DLSSFG\\DLSS_FrameGeneration") {
			auto& values = _Data();
			if (NormalizeDLSSFGParameterEdit(effectName, [&](std::string_view name, float fallback) {
				const auto it = values.find(StrHelper::UTF8ToUTF16(name));
				return it == values.end() ? fallback : it->second;
			}, [&](std::string_view name, float value) { values[StrHelper::UTF8ToUTF16(name)] = value; })) {
				_SynchronizeParameters();
			}
		}
	}
	_RefreshConditionalVisibility();
	_RefreshVisibleGroups();
	ScalingService::Get().EffectParameterEdited(_scalingModeIdx, _effectIdx, effectName,
		_Data().at(StrHelper::UTF8ToUTF16(effectName)));
	ScalingModesService::Get().EffectParametersChanged.Invoke(_scalingModeIdx, _effectIdx);

	_LazySaveAppSettings();
	RaisePropertyChanged(L"HasModifiedParameters");
	if (IsOKLab()) {
		_OKRebuildSectionLabels();
		_OKUpdateNavItems();
		_OKUpdateSwatches();
		_OKNotifyVisuals();
	}
}

void EffectParametersViewModel::_RefreshConditionalVisibility() {
	const std::string effect = StrHelper::UTF16ToUTF8(_effectInfo->name);
	const auto& values = _Data();
	std::vector<EffectOption> options;
	for (const auto& item : ScalingModesService::Get().GetScalingMode(_scalingModeIdx).effects)
		options.push_back(static_cast<EffectOption>(item));
	const auto hdrPlan = BuildHdrComponentPlan(options, ScalingModesService::Get().GetScalingMode(_scalingModeIdx).legacyHdrCaptureIntent);
	auto getValue = [&](std::string_view name, float fallback) {
		if (name == "__hdrHasPair") return hdrPlan.error == HdrComponentError::None && _effectIdx < hdrPlan.stages.size() &&
			hdrPlan.stages[_effectIdx].pairIndex != size_t(-1) ? 1.f : 0.f;
		const auto it = values.find(StrHelper::UTF8ToUTF16(name));
		if (it != values.end()) return it->second;
		const auto descriptor = std::ranges::find(_effectInfo->params, name, &EffectParameterDesc::name);
		if (descriptor == _effectInfo->params.end()) return fallback;
		return descriptor->constant.index() == 0 ? std::get<0>(descriptor->constant).defaultValue : float(std::get<1>(descriptor->constant).defaultValue);
	};
	const bool frontEdgeSyncEnabled = false;
	const bool wasSynchronizing = std::exchange(_synchronizing, true);
	auto reset = wil::scope_exit([this, wasSynchronizing] { _synchronizing = wasSynchronizing; });
	const bool dlssnr = effect == "DLSSNR\\DLSSNR_AI_Filter";
	const bool dlssfg = effect == "DLSSFG\\DLSS_FrameGeneration";
	std::wstring validation;
	if (dlssnr && !IsDLSSNRPerformanceConfigurationValid(getValue)) {
		validation = StrHelper::UTF8ToUTF16(EffectParameterLocalization::Resource(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_InvalidConfiguration"));
	}
	if (dlssnr) {
		const auto& modes = AppSettings::Get().ScalingModes();
		if (_scalingModeIdx < modes.size() && _effectIdx < modes[_scalingModeIdx].effects.size()) {
			const auto& mode = modes[_scalingModeIdx];
			const auto& fx = mode.effects[_effectIdx];
			const auto& errors = ErrorService::Get();
			const auto& context = errors.DlssNrContext();
			if (context.scalingModeIdentity.lock() == mode.runtimeIdentity &&
				_effectIdx < context.effectIdentities.size() &&
				context.effectIdentities[_effectIdx].lock() == fx.runtimeIdentity) {
				if (const auto session = errors.DlssNrSession()) {
					const auto snapshot = session->Read();
					if (_effectIdx < snapshot.effects.size()) {
						const auto& st = snapshot.effects[_effectIdx];
						if (st.Failed()) {
							const auto summary = errors.DlssNrSummary();
							if (!summary.empty()) {
								if (!validation.empty()) validation += L"\n";
								validation += summary;
							}
						}
					}
				}
			}
		}
	}
	const hstring validationHstr(validation);
	if (_validationMessage != validationHstr) {
		_validationMessage = validationHstr;
		RaisePropertyChanged(L"ValidationMessage"); RaisePropertyChanged(L"HasValidationMessage");
	}
	const bool isHdrToSdr = effect == "Color\\HDR_to_SDR";
	const bool isSdrToHdr = effect == "Color\\SDR_to_HDR";
	std::wstring info;
	if (isSdrToHdr) {
		if (hdrPlan.error == HdrComponentError::None && _effectIdx < hdrPlan.stages.size() &&
			hdrPlan.stages[_effectIdx].pairIndex != size_t(-1)) {
			info = StrHelper::UTF8ToUTF16(EffectParameterLocalization::HdrPairSource(hdrPlan.stages[_effectIdx].pairIndex));
		} else {
			info = StrHelper::UTF8ToUTF16(EffectParameterLocalization::Resource(L"HdrParameter_SdrToHdrHint"));
		}
	} else if (isHdrToSdr) {
		if (getValue("mode", 0.f) == 0.f) {
			size_t pairedDownstream = size_t(-1);
			if (hdrPlan.error == HdrComponentError::None) {
				for (size_t j = _effectIdx + 1; j < hdrPlan.stages.size(); ++j) {
					if (hdrPlan.stages[j].pairIndex == _effectIdx) {
						pairedDownstream = j;
						break;
					}
				}
			}
			if (pairedDownstream != size_t(-1)) {
				info = StrHelper::UTF8ToUTF16(fmt::format(
					fmt::runtime(EffectParameterLocalization::Resource(
						L"HdrParameter_HdrToSdrBridgePaired",
						"Compatibility mode: paired with SDR -> HDR at effect #{}. Defaults preserve and restore HDR accurately; no tuning needed.")),
					pairedDownstream + 1));
			} else {
				info = StrHelper::UTF8ToUTF16(EffectParameterLocalization::Resource(L"HdrParameter_HdrToSdrBridgeUnpaired"));
			}
		} else {
			info = StrHelper::UTF8ToUTF16(EffectParameterLocalization::Resource(L"HdrParameter_HdrToSdrDisplayHint"));
		}
	}
	const hstring infoHstr(info);
	if (_infoMessage != infoHstr) {
		_infoMessage = infoHstr;
		RaisePropertyChanged(L"InfoMessage");
		RaisePropertyChanged(L"HasInfoMessage");
	}
	const bool isHdrToSdrMode0 = isHdrToSdr && getValue("mode", 0.f) == 0.f;
	if (isHdrToSdr && !_hdrAdvancedInitialized) {
		_hdrAdvancedInitialized = true;
		const bool anyBridgeModified =
			std::abs(getValue("whiteNits", 203.f) - 203.f) > 1e-4f ||
			std::abs(getValue("peakNits", 1000.f) - 1000.f) > 1e-4f ||
			std::abs(getValue("exposure", 1.f) - 1.f) > 1e-4f ||
			std::abs(getValue("shoulder", 1.f) - 1.f) > 1e-4f;
		if (_hdrAdvancedExpanded != anyBridgeModified) {
			_hdrAdvancedExpanded = anyBridgeModified;
			RaisePropertyChanged(L"HdrAdvancedExpanded");
			RaisePropertyChanged(L"HdrAdvancedGlyph");
		}
	}
	if (_showHdrAdvancedToggle != isHdrToSdrMode0) {
		_showHdrAdvancedToggle = isHdrToSdrMode0;
		RaisePropertyChanged(L"ShowHdrAdvancedToggle");
	}
	if (isHdrToSdr || isSdrToHdr) {
		_RefreshDetectedMonitorWhite();
	}
	auto isDlssnrTabMatch = [&](std::string_view paramName) -> bool {
		if (_dlssnrTab == 0) {
			return paramName == "modelPreset" || paramName == "multiPass" ||
				paramName == "style" || paramName == "intensity" ||
				paramName == "localToneStrength" || paramName == "localStructureStrength" ||
				paramName == "skinStructureStrength" || paramName == "useAutoMask" || paramName == "uiCorrection" ||
				DLSSNRParameterPass(paramName) > 1;
		}
		if (_dlssnrTab == 1) {
			return IsDLSSNRResidualParameter(paramName);
		}
		return IsDLSSNRPerformanceParameter(paramName) || paramName == "laminarOpticalFlowQuality" ||
			paramName == "antiFlicker" || paramName == "antiFlickerTimeMs";
	};
	for (const auto& parameter : _parameterImpls) {
		const auto& name = _effectInfo->params[parameter->Index()].name;
		if (effect == NVIDIA_VFX_VSR_ID && name == "strength") {
			const int vsrCategory = NvidiaVfxCategory(getValue("category", 0.f));
			auto descriptor = _effectInfo->params[parameter->Index()];
			std::vector<EffectParameterDesc> localized{ std::move(descriptor) };
			EffectParameterLocalization::Localize(effect, localized);
			FilterNvidiaVfxVsrChoices(effect, localized.front(), vsrCategory);
			std::vector<std::pair<int, hstring>> choices;
			for (const auto& choice : localized.front().choices)
				choices.emplace_back(choice.value, to_hstring(choice.label));
			parameter->_RebuildChoices(choices);
			const float rawStrength = getValue("strength", 1.f);
			const float validStrength = float(NvidiaVfxTier(vsrCategory, rawStrength));
			if (!NvidiaVfxTierValid(vsrCategory, rawStrength)) {
				auto& mutableValues = _Data();
				if (const auto storedIt = mutableValues.find(L"strength");
					storedIt != mutableValues.end() && !NvidiaVfxTierValid(vsrCategory, storedIt->second)) {
					storedIt->second = validStrength;
					_LazySaveAppSettings();
				}
			}
			parameter->SynchronizeValue(validStrength);
		}
		if (IsFrameRateFilterEffect(effect) && name == "frameRateMode") {
			parameter->SynchronizeValue(UsesFrontEdgeSyncFrameRate(frontEdgeSyncEnabled,
				getValue(name, 0.0f)) ? 0.0f : 1.0f);
		}
		bool visible = false;
		bool enabledOverride = true;
		if (IsOKLab()) {
			visible = OKLab::Visible(name, _okSection, _okColor, _okSlot, _okCurve, _okWheel);
			if (visible && _okSection == 8 && !_okShowRawCurveCoords &&
				std::string_view(name).starts_with("curve") && !std::string_view(name).ends_with("Enabled")) {
				visible = false;
			}
			if (visible && _okSection == 6) {
				const int mode = int(std::lround(getValue("styleMode", 0.f)));
				const std::string_view sv(name);
				if (mode == 0 && name != "styleMode") visible = false;
				else if (mode == 1 && (sv.starts_with("style0") || sv.starts_with("style1") || sv.starts_with("style2") || name == "styleBalance")) visible = false;
				else if (mode == 2 && (sv.starts_with("bw") || sv.starts_with("style1"))) visible = false;
				else if (mode == 3 && sv.starts_with("bw")) visible = false;
			}
			if (visible && _okSection == 5) {
				const std::string prefix = "sel" + std::to_string(_okSlot);
				if (name.starts_with(prefix) && name != prefix + "Enabled") {
					enabledOverride = getValue(prefix + "Enabled", 0.f) != 0.f;
				}
			} else if (visible && _okSection == 9 && name != "maskMode") {
				enabledOverride = getValue("maskMode", 0.f) != 0.f;
			} else if (visible && _okSection == 11 && (name == "sourceKelvin" || name == "targetKelvin" || name == "whiteTint")) {
				enabledOverride = getValue("temperatureEnabled", 0.f) != 0.f;
			} else if (visible && _okSection == 12) {
				if (name == "ditherBits") enabledOverride = getValue("dither", 0.f) > 0.f;
				else if (name == "splitPosition") enabledOverride = getValue("split", 0.f) != 0.f;
			} else if (visible && _okSection == 13) {
				enabledOverride = _okHasLut;
			}
		} else if (dlssnr) {
			if (name == "residualShowAdvanced" || name == "performanceShowAdvanced" ||
				name == "enableInputResolutionScaling" || name == "residualChromaTemporalStrength" ||
				name == "residualMaxAgeFrames" || name == "recoveryPolicy" ||
				name == "bufferedDelayFrames" || name == "asyncResidualComposition" ||
				name == "__dlssnrModeVersion") {
				visible = false;
			} else if (DLSSNRParameterPass(name) > DLSSNRPassCount(getValue)) {
				visible = false;
			} else {
				const auto mode = DLSSNRMode(getValue);
				const float method = getValue("opticalFlowMethod", 0.0f);
				if (name == "residualTransfer" && !SupportsDLSSNRUpdateInterval(mode)) visible = false;
				else if (name == "sparseUpdateInterval" && !SupportsDLSSNRUpdateInterval(mode)) visible = false;
				else if (name == "amdOpticalFlowMode" && method != 1.0f) visible = false;
				else if (name == "nvidiaOpticalFlowQuality" && method != 2.0f) visible = false;
				else if (name == "laminarOpticalFlowQuality" && method != 3.0f && method != 4.0f) visible = false;
				else if (name == "antiFlickerTimeMs" && DLSSNRAntiFlickerMode(getValue) == 0) visible = false;
				else visible = isDlssnrTabMatch(name);
			}
		} else {
			visible = IsEffectParameterVisible(effect, name, getValue);
			if (visible && isHdrToSdrMode0 && name != "mode" && !_hdrAdvancedExpanded) {
				visible = false;
			}
			if (visible && IsFrayxelFG() && name == "qualityPreset") {
				visible = false;
			}
		}
		parameter->IsVisible(visible);
		parameter->IsEnabled(visible && enabledOverride && IsEffectParameterEnabled(effect, name, frontEdgeSyncEnabled, getValue));
		if (dlssnr && name == "multiPass") {
			std::vector<std::pair<int, hstring>> choices;
			for (const auto& choice : _effectInfo->params[parameter->Index()].choices) {
				if (IsDLSSNRChoiceEnabled(name, choice.value, getValue))
					choices.emplace_back(choice.value, to_hstring(choice.label));
			}
			parameter->ChoiceAvailability({}, {});
			parameter->_RebuildChoices(choices);
			parameter->SynchronizeValue(getValue(name, 1.f));
		}
		if (dlssnr && parameter->IsChoice()) {
			std::vector<bool> allowed;
			for (int value : parameter->ChoiceValues()) allowed.push_back(IsDLSSNRChoiceEnabled(name, value, getValue));
			parameter->ChoiceAvailability(std::move(allowed), to_hstring(
				EffectParameterLocalization::DLSSNRChoiceReason(name, getValue)));
		} else if (dlssfg && parameter->IsChoice()) {
			std::vector<bool> allowed;
			for (int value : parameter->ChoiceValues()) allowed.push_back(IsDLSSFGChoiceEnabled(name, value, getValue));
			parameter->ChoiceAvailability(std::move(allowed), to_hstring(
				EffectParameterLocalization::DLSSFGChoiceReason()));
		}
		if (IsOKLab()) {
			if (parameter->Tooltip().empty() && parameter->Index() < _cachedTooltips.size()) {
				parameter->Tooltip(_cachedTooltips[parameter->Index()]);
			}
			continue;
		}
		auto display = _effectInfo->params[parameter->Index()];
		std::vector<EffectParameterDesc> localized{ std::move(display) };
		EffectParameterLocalization::Localize(effect, localized);
		auto tooltip = EffectParameterLocalization::Tooltip(effect, localized.front(), parameter->IsEnabled());
		if (dlssnr && parameter->IsChoice() && !parameter->IsChoiceAllowed(parameter->ChoiceIndex()))
			tooltip = parameter->ChoiceIndex() < 0 ? EffectParameterLocalization::Resource(
				L"EffectParam_DLSSNR_DLSSNR_AI_Filter_InvalidConfiguration") : to_string(parameter->ChoiceReason(parameter->ChoiceIndex()));
		parameter->Tooltip(to_hstring(tooltip));
	}
	bool showMatchWhite = false;
	hstring matchWhiteLabel;
	if ((isSdrToHdr || isHdrToSdr) && _detectedMonitorWhiteNits >= 80.0f) {
		const std::string_view whiteParamName = isSdrToHdr ? "nativeWhiteNits" : "whiteNits";
		const bool withinRange = isSdrToHdr || _detectedMonitorWhiteNits <= 400.0f;
		if (withinRange) {
			for (const auto& parameter : _parameterImpls) {
				if (_effectInfo->params[parameter->Index()].name == whiteParamName &&
					parameter->IsVisible() && parameter->IsEnabled()) {
					showMatchWhite = true;
					matchWhiteLabel = hstring(StrHelper::UTF8ToUTF16(fmt::format(
						fmt::runtime(EffectParameterLocalization::Resource(
							L"HdrParameter_MatchDisplayWhite",
							"Match display SDR white ({} nits)")),
						int(std::lround(_detectedMonitorWhiteNits)))));
					break;
				}
			}
		}
	}
	if (_showMatchDisplayWhite != showMatchWhite) {
		_showMatchDisplayWhite = showMatchWhite;
		RaisePropertyChanged(L"ShowMatchDisplayWhite");
	}
	if (_matchDisplayWhiteLabel != matchWhiteLabel) {
		_matchDisplayWhiteLabel = matchWhiteLabel;
		RaisePropertyChanged(L"MatchDisplayWhiteLabel");
	}
	for (const auto& group : _sourceGroups) {
		group->RefreshVisibility();
	}
	_RefreshRuntimeResolution();
}

void EffectParametersViewModel::_RefreshRuntimeResolution() {
	if (_IsRemoved() || _effectInfo->name != L"DLSSNR\\DLSSNR_AI_Filter") return;
	const auto& modes = AppSettings::Get().ScalingModes();
	if (_scalingModeIdx >= modes.size() || _effectIdx >= modes[_scalingModeIdx].effects.size()) return;
	const auto& mode = modes[_scalingModeIdx];
	const auto& effect = mode.effects[_effectIdx];
	if (effect.name != _effectInfo->name) return;
	const auto modeValue = effect.parameters.find(L"resolutionControl");
	const bool adaptive = modeValue == effect.parameters.end() || modeValue->second == 0.f;
	const auto stored = effect.parameters.find(L"inputResolutionPercent");
	float displayed = stored == effect.parameters.end() ? 100.f : stored->second;
	const auto& errors = ErrorService::Get();
	const auto& context = errors.DlssNrContext();
	// A status belongs to the running group and effect identity, not whichever
	// settings page happens to be open when its notification reaches the UI.
	if (adaptive && context.scalingModeIdentity.lock() == mode.runtimeIdentity &&
		_effectIdx < context.effectIdentities.size() &&
		context.effectIdentities[_effectIdx].lock() == effect.runtimeIdentity) {
		if (const auto session = errors.DlssNrSession()) {
			const auto snapshot = session->Read();
			if (_effectIdx < snapshot.effects.size()) {
				const auto& status = snapshot.effects[_effectIdx];
				if (status.state == DlssNrState::Running && status.activeInputResolutionPercent >= 25 &&
					status.activeInputResolutionPercent <= 100)
					displayed = float(status.activeInputResolutionPercent);
			}
		}
	}
	const bool wasSynchronizing = std::exchange(_synchronizing, true);
	auto reset = wil::scope_exit([this, wasSynchronizing] { _synchronizing = wasSynchronizing; });
	for (const auto& parameter : _parameterImpls) {
		if (_effectInfo->params[parameter->Index()].name == "inputResolutionPercent") {
			// Only the read-only view changes. The stored manual percentage remains
			// available when switching back to manual control.
			parameter->SynchronizeValue(displayed);
			break;
		}
	}
}

void EffectParametersViewModel::_SynchronizeParameters() {
	const auto& modes = AppSettings::Get().ScalingModes();
	if (_scalingModeIdx >= modes.size() || _effectIdx >= modes[_scalingModeIdx].effects.size()) return;
	const auto& name = modes[_scalingModeIdx].effects[_effectIdx].name;
	if (name != _effectInfo->name) return;
	_synchronizing = true;
	auto reset = wil::scope_exit([this] { _synchronizing = false; });
	const auto& values = _Data();
	for (const auto& parameter : _parameterImpls) {
		const auto& descriptor = _effectInfo->params[parameter->Index()];
		const auto it = values.find(StrHelper::UTF8ToUTF16(descriptor.name));
		float fallback = descriptor.constant.index() == 0 ?
			std::get<0>(descriptor.constant).defaultValue : float(std::get<1>(descriptor.constant).defaultValue);
		if (name == L"Color\\SDR_to_HDR" && descriptor.name == "nativeWhiteNits")
			fallback = NativeHdrWhiteValue(values, std::wstring(L"nativeWhiteNits"), std::wstring(L"whiteNits"), std::wstring(L"exposure"));
		const float value = it == values.end() ? fallback : it->second;
		const bool preserveDraft = name == L"DLSSNR\\DLSSNR_AI_Filter" &&
			(IsDLSSNRPerformanceParameter(descriptor.name) || descriptor.name == "antiFlicker" || descriptor.name == "modelPreset");
		parameter->SynchronizeValue(preserveDraft ? value : NormalizeEffectParameterValue(descriptor, value));
	}
	_RefreshConditionalVisibility();
	_RefreshVisibleGroups();
	if (IsFrayxelFG()) {
		const auto it = values.find(L"qualityPreset");
		const int32_t nextPreset = static_cast<int32_t>(
			NormalizeFrayxelQualityPreset(it == values.end() ? 1.0f : it->second));
		const bool changed = _frayxelPresetIndex != nextPreset;
		_frayxelPresetIndex = nextPreset;
		_RefreshFrayxelCapabilities();
		if (changed) {
			RaisePropertyChanged(L"IsFrayxelPresetStandard");
			RaisePropertyChanged(L"IsFrayxelPresetBalanced");
			RaisePropertyChanged(L"IsFrayxelPresetPerformance");
			RaisePropertyChanged(L"IsFrayxelPresetModified");
		}
	}
	RaisePropertyChanged(L"HasModifiedParameters");
	if (IsOKLab()) {
		_OKRefreshLutStatus();
		_OKRebuildSectionLabels();
		_OKUpdateNavItems();
		_OKUpdateSwatches();
		_OKNotifyVisuals();
	}
}

phmap::flat_hash_map<std::wstring, float>& EffectParametersViewModel::_Data() const {
	ScalingMode& scalingMode = ScalingModesService::Get().GetScalingMode(_scalingModeIdx);
	return scalingMode.effects[_effectIdx].parameters;
}

hstring ScalingModeParameter::ValueText() const noexcept {
	hstring formatted = App::DoubleFormatter().FormatDouble(_value);
	if (_valueSuffix.empty()) return formatted;
	std::wstring text(formatted);
	text += _valueSuffix;
	return hstring(text);
}

hstring ScalingModeParameter::EditableValue() const noexcept {
	return App::DoubleFormatter().FormatDouble(_value);
}

void ScalingModeParameter::EditableValue(hstring const& text) {
	if (!IsFloat() || !_isEnabled || !IsPreciseInput() || text == EditableValue()) return;
	const auto parsed = App::DoubleFormatter().as<Windows::Globalization::NumberFormatting::INumberParser>().ParseDouble(text);
	const double minimum = (_descriptor && _descriptor->inputStep > 0)
		? std::max(_minimum, double(_descriptor->editMinimum)) : _minimum;
	const float candidate = parsed ? float(parsed.Value()) : std::numeric_limits<float>::quiet_NaN();
	// Compare in the stored float domain: a typed decimal 0.1 must match the
	// float minimum, which is slightly greater than the parsed double 0.1.
	if (!parsed || !std::isfinite(candidate) || candidate < float(minimum) || candidate > float(_maximum) ||
		(_descriptor && _descriptor->constant.index() == 1 && parsed.Value() != std::floor(parsed.Value()))) {
		_inputError = to_hstring(::Magpie::EffectParameterLocalization::Resource(L"HdrParameter_InvalidInput",
			"Enter a number in the shown range; integer parameters require whole numbers."));
	} else {
		_inputError = {};
		Value(parsed.Value());
	}
	RaisePropertyChanged(L"InputError");
	RaisePropertyChanged(L"HasInputError");
}

}
