#include "pch.h"
#include <winrt/Windows.Devices.Input.h>
#include <winrt/Windows.UI.h>
#include "EffectParametersViewModel.h"
#include "EffectChoiceItems.h"
#include "OKLabParameters.h"
#include "OKLabLut.h"
#include "App.h"
#include "AppSettings.h"
#include "CommonSharedConstants.h"
#include "EffectsService.h"
#include "MainWindow.h"
#include "ScalingMode.h"
#include "ScalingModesService.h"
#include "ScalingService.h"
#include "FileDialogHelper.h"
#include "StrHelper.h"
#include "Win32Helper.h"
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <robuffer.h>
#include "OKLabColor.h"

using namespace Magpie;
namespace winrt::Magpie::implementation {
namespace {

hstring OKText(std::wstring_view key) {
	return ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID).GetString(hstring(key));
}

IVector<hstring> OKList(std::wstring_view prefix, int count) {
	std::vector<hstring> items;
	for (int i = 0; i < count; ++i) {
		items.push_back(OKText(std::wstring(prefix) + std::to_wstring(i)));
	}
	return ::Magpie::MakeEffectChoiceItems(std::move(items));
}

struct NavEntrySpec {
	int32_t sectionIndex;
	const wchar_t* categoryKey;
	const wchar_t* iconGlyph;
};

// Display order groups the 14 OKLab sections into 4 clear categories while keeping
// canonical OKLab::Sections indices intact.
constexpr std::array<NavEntrySpec, 14> kOKNavOrder{{
	{ 0,  L"OKLabUI_Cat_Tone",   L"\uE706" }, // Basic (Brightness)
	{ 1,  nullptr,               L"\uE793" }, // Tone (Light/Contrast)
	{ 8,  nullptr,               L"\uE9D9" }, // Curves (Graph)
	{ 2,  L"OKLabUI_Cat_Color",  L"\uE790" }, // Color (Palette)
	{ 3,  nullptr,               L"\uE9E9" }, // Mixer (Sliders)
	{ 4,  nullptr,               L"\uE771" }, // Wheels (Color wheel)
	{ 6,  nullptr,               L"\uE734" }, // Style (Star/Look)
	{ 5,  L"OKLabUI_Cat_Local",  L"\uEF3C" }, // Selection (Eyedropper)
	{ 7,  nullptr,               L"\uE7B3" }, // Spatial (Detail)
	{ 9,  nullptr,               L"\uE890" }, // Mask (View/Mask)
	{ 10, L"OKLabUI_Cat_Output", L"\uE945" }, // Automatic (Auto)
	{ 11, nullptr,               L"\uE7A6" }, // Calibration (Tune)
	{ 12, nullptr,               L"\uE7F4" }, // Output (Display)
	{ 13, nullptr,               L"\uE8B7" }  // Lut (File/Folder)
}};

constexpr std::array<Windows::UI::Color, 8> kMixerSwatchColors{{
	{ 255, 224,  82,  82 }, // Red
	{ 255, 232, 140,  56 }, // Orange
	{ 255, 223, 196,  61 }, // Yellow
	{ 255,  82, 184, 100 }, // Green
	{ 255,  59, 182, 196 }, // Cyan
	{ 255,  75, 130, 230 }, // Blue
	{ 255, 155, 100, 224 }, // Purple
	{ 255, 223,  89, 168 }  // Magenta
}};

struct OKSubgroupSpec {
	const wchar_t* labelKey;
	std::initializer_list<std::string_view> names;
};

constexpr double kWheelDipSize = 200.0;
constexpr double kWheelHalfDip = 100.0;
constexpr double kWheelThumbHalf = 6.0;
constexpr double kCurveDipW = 380.0;
constexpr double kCurveDipH = 190.0;

} // namespace

bool EffectParametersViewModel::IsOKLab() const noexcept {
	return !_IsRemoved() && _effectInfo && _effectInfo->name == L"OKLabImageAdjustment";
}

IVector<hstring> EffectParametersViewModel::OKSections() const {
	std::vector<hstring> items;
	for (const auto section : OKLab::Sections) {
		items.push_back(OKText(L"EffectParam_OKLabImageAdjustment_Group_" + StrHelper::UTF8ToUTF16(section)));
	}
	return ::Magpie::MakeEffectChoiceItems(std::move(items));
}

IVector<hstring> EffectParametersViewModel::OKSectionLabels() const {
	if (!_okSectionLabels) {
		const_cast<EffectParametersViewModel*>(this)->_okSectionLabels = ::Magpie::MakeEffectChoiceItems({});
	}
	_OKRebuildSectionLabels();
	return _okSectionLabels;
}

void EffectParametersViewModel::_OKRebuildSectionLabels() const {
	if (!_okSectionLabels) return;
	std::vector<hstring> items;
	items.reserve(std::size(OKLab::Sections));
	const bool active = IsOKLab();
	for (const auto section : OKLab::Sections) {
		std::wstring text(OKText(L"EffectParam_OKLabImageAdjustment_Group_" + StrHelper::UTF8ToUTF16(section)));
		if (active) {
			bool dirty = false;
			const auto& values = _Data();
			for (const auto& p : OKLab::Parameters) {
				if (p.group != section) continue;
				const auto it = values.find(StrHelper::UTF8ToUTF16(p.name));
				const float cur = it == values.end() ? p.value : OKLab::Normalize(p, it->second);
				if (std::abs(cur - p.value) > 1e-4f) { dirty = true; break; }
			}
			if (dirty) text = L"\u25CF " + text;
		}
		items.push_back(hstring(std::move(text)));
	}
	_okSectionLabels.ReplaceAll(items);
}

void EffectParametersViewModel::_OKInitNavItems() {
	if (_okNavItems) return;
	std::vector<IInspectable> items;
	items.reserve(kOKNavOrder.size());
	_okNavItemImpls.clear();
	_okNavItemImpls.reserve(kOKNavOrder.size());
	std::vector<IInspectable> groups;
	hstring currentHeader;
	std::vector<IInspectable> currentGroupItems;
	auto flushGroup = [&]() {
		if (currentGroupItems.empty()) return;
		auto group = make_self<OKLabNavGroup>(
			currentHeader, !groups.empty(), single_threaded_vector(std::move(currentGroupItems)));
		groups.push_back(*group);
		currentGroupItems.clear();
	};
	for (const auto& spec : kOKNavOrder) {
		const auto sectionName = OKText(L"EffectParam_OKLabImageAdjustment_Group_" +
			StrHelper::UTF8ToUTF16(OKLab::Sections[spec.sectionIndex]));
		const hstring catHeader = spec.categoryKey ? OKText(spec.categoryKey) : hstring();
		if (spec.categoryKey) {
			flushGroup();
			currentHeader = catHeader;
		}
		auto item = make_self<OKLabSectionItem>(spec.sectionIndex, sectionName, hstring(spec.iconGlyph), catHeader);
		item->IsSelected(spec.sectionIndex == _okSection);
		_okNavItemImpls.push_back(item);
		items.push_back(*item);
		currentGroupItems.push_back(*item);
	}
	flushGroup();
	_okNavItems = single_threaded_vector(std::move(items));
	_okNavGroups = single_threaded_vector(std::move(groups));
}

void EffectParametersViewModel::_OKUpdateNavItems() {
	if (!IsOKLab()) return;
	_OKInitNavItems();
	const auto& values = _Data();
	bool currentModified = false;
	for (const auto& item : _okNavItemImpls) {
		const int32_t secIdx = item->SectionIndex();
		const auto section = OKLab::Sections[secIdx];
		bool dirty = false;
		for (const auto& p : OKLab::Parameters) {
			if (p.group != section) continue;
			const auto it = values.find(StrHelper::UTF8ToUTF16(p.name));
			const float cur = it == values.end() ? p.value : OKLab::Normalize(p, it->second);
			if (std::abs(cur - p.value) > 1e-4f) {
				dirty = true;
				break;
			}
		}
		if (secIdx == 13 && _okHasLut) {
			dirty = true;
		}
		item->IsModified(dirty);
		item->IsSelected(secIdx == _okSection);
		if (secIdx == _okSection) {
			currentModified = dirty;
		}
	}
	if (_okCurrentSectionModified != currentModified) {
		_okCurrentSectionModified = currentModified;
		RaisePropertyChanged(L"OKCurrentSectionModified");
	}
}

IVector<IInspectable> EffectParametersViewModel::OKNavItems() {
	_OKInitNavItems();
	return _okNavItems;
}

IVector<IInspectable> EffectParametersViewModel::OKNavGroups() {
	_OKInitNavItems();
	return _okNavGroups;
}

int32_t EffectParametersViewModel::OKNavSelectedIndex() const noexcept {
	for (size_t i = 0; i < kOKNavOrder.size(); ++i) {
		if (kOKNavOrder[i].sectionIndex == _okSection) return static_cast<int32_t>(i);
	}
	return 0;
}

void EffectParametersViewModel::OKNavSelectedIndex(int32_t value) {
	if (!IsOKLab() || value < 0 || size_t(value) >= kOKNavOrder.size()) return;
	OKSection(kOKNavOrder[size_t(value)].sectionIndex);
}

void EffectParametersViewModel::_OKInitSwatches() {
	if (_okColorSwatches) return;
	std::vector<IInspectable> items;
	items.reserve(8);
	_okSwatchImpls.clear();
	_okSwatchImpls.reserve(8);
	for (int32_t i = 0; i < 8; ++i) {
		auto name = OKText(L"OKLab_Color_" + std::to_wstring(i));
		Media::SolidColorBrush brush(kMixerSwatchColors[size_t(i)]);
		auto item = make_self<OKLabSwatchItem>(i, std::move(name), std::move(brush));
		item->IsSelected(i == _okColor);
		_okSwatchImpls.push_back(item);
		items.push_back(*item);
	}
	_okColorSwatches = single_threaded_vector(std::move(items));
}

void EffectParametersViewModel::_OKUpdateSwatches() {
	if (!IsOKLab()) return;
	_OKInitSwatches();
	const auto& values = _Data();
	for (int32_t i = 0; i < 8; ++i) {
		const std::string prefix = "mix" + std::to_string(i);
		bool dirty = false;
		for (std::string_view suffix : { "Hue", "Chroma", "Light" }) {
			const auto* param = OKLab::Find(prefix + std::string(suffix));
			if (!param) continue;
			const auto it = values.find(StrHelper::UTF8ToUTF16(param->name));
			const float cur = it == values.end() ? param->value : OKLab::Normalize(*param, it->second);
			if (std::abs(cur - param->value) > 1e-4f) {
				dirty = true;
				break;
			}
		}
		_okSwatchImpls[size_t(i)]->IsModified(dirty);
		_okSwatchImpls[size_t(i)]->IsSelected(i == _okColor);
	}
}

IVector<IInspectable> EffectParametersViewModel::OKColorSwatches() {
	_OKInitSwatches();
	return _okColorSwatches;
}

void EffectParametersViewModel::OKSelectColor(int32_t index) {
	OKColor(index);
}

hstring EffectParametersViewModel::OKCurrentSectionTitle() const {
	if (!IsOKLab()) return {};
	return OKText(L"EffectParam_OKLabImageAdjustment_Group_" +
		StrHelper::UTF8ToUTF16(OKLab::Sections[_okSection]));
}

IVector<hstring> EffectParametersViewModel::OKColors() const { return OKList(L"OKLab_Color_", 8); }
IVector<hstring> EffectParametersViewModel::OKSlots() const { return ::Magpie::MakeEffectChoiceItems({ L"A", L"B" }); }
IVector<hstring> EffectParametersViewModel::OKCurves() const { return OKList(L"OKLab_Curve_", 6); }
IVector<hstring> EffectParametersViewModel::OKPresets() const { return OKList(L"OKLab_Preset_", 6); }
IVector<hstring> EffectParametersViewModel::OKWheels() const { return OKList(L"OKLab_Wheel_", 3); }

hstring EffectParametersViewModel::OKUndoLabel() const {
	const auto base = OKText(L"OKLabUI_UndoShort");
	if (_okUndoStack.empty()) return base;
	return hstring(fmt::format(L"{} ({})", std::wstring_view(base), _okUndoStack.size()));
}

hstring EffectParametersViewModel::OKActiveSlotLabel() const {
	if (_okA.empty()) return OKText(L"OKLab_ActiveSlot_None");
	return OKText(_okViewingA ? L"OKLab_ActiveSlot_ViewingA" : L"OKLab_ActiveSlot_ViewingB");
}

void EffectParametersViewModel::_OKNotifyVisuals() {
	for (auto key : {
		L"OKCurvePoints", L"OKCurveGeometry", L"OKCurveLineGeometry", L"OKCurveNodeGeometry",
		L"OKWheelX", L"OKWheelY", L"OKWheelThumbCenterX", L"OKWheelThumbCenterY",
		L"OKCanUndo", L"OKUndoLabel", L"OKCanSwapAB", L"OKActiveSlotLabel"
	}) {
		RaisePropertyChanged(key);
	}
}

void EffectParametersViewModel::OKShowRawCurveCoords(bool value) {
	if (_okShowRawCurveCoords == value) return;
	_okShowRawCurveCoords = value;
	RaisePropertyChanged(L"OKShowRawCurveCoords");
	if (IsOKLab()) _OKRefreshEditor();
}

void EffectParametersViewModel::_OKRefreshSourceGroup() {
	if (!IsOKLab() || !_effectInfo) return;
	auto findParam = [&](std::string_view name) -> com_ptr<ScalingModeParameter> {
		for (const auto& parameter : _parameterImpls) {
			if (_effectInfo->params[parameter->Index()].name == name && parameter->IsVisible()) {
				return parameter;
			}
		}
		return nullptr;
	};

	_sourceGroups.clear();
	auto addSubgroup = [&](const wchar_t* labelKey, std::initializer_list<std::string_view> names) {
		std::vector<IInspectable> items;
		for (auto name : names) {
			if (auto p = findParam(name)) items.push_back(*p);
		}
		hstring label = labelKey ? OKText(labelKey) : hstring();
		_sourceGroups.push_back(make_self<EffectParameterGroupViewModel>(std::move(label), std::move(items)));
	};

	switch (_okSection) {
	case 0: // Basic
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_BasicTone",
			{ "amount", "exposure", "lightness", "contrast", "gamma", "shadows", "highlights" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_BasicColor",
			{ "chroma", "vibrance", "warmth", "tint" });
		break;
	case 1: // Tone
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_ToneLevels",
			{ "blackIn", "whiteIn", "blackOut", "whiteOut", "pivot" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_ToneZones",
			{ "midtones", "balance", "zoneWidth", "toe", "shoulder", "darkProtect", "lightProtect", "tone25", "tone50", "tone75" });
		break;
	case 2: // Color
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_ColorGlobal",
			{ "hue", "chromaLow", "chromaMid", "chromaHigh", "shadowChroma", "midChroma", "highlightChroma", "neutralProtect", "biasA", "biasB" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_ColorSkin",
			{ "skinProtect", "skinHue", "skinWidth", "skinLightLow", "skinLightHigh", "skinChromaLow", "skinChromaHigh" });
		break;
	case 7: // Spatial
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_Clarity", { "clarity", "clarityRadius", "edgeProtect" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_Texture", { "textureStrength", "textureRadius", "noiseFloor" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_ChromaSmooth", { "chromaSmooth", "chromaRadius" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_Deband", { "deband", "debandRadius", "debandThreshold" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_Bloom", { "bloom", "bloomRadius", "bloomThreshold", "bloomSoftness" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_Dehaze", { "dehaze", "dehazeRadius", "dehazeProtect" });
		break;
	case 11: // Calibration
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_WhiteBalance",
			{ "temperatureEnabled", "sourceKelvin", "targetKelvin", "whiteTint" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_RgbMatrix",
			{ "gain0", "matrix00", "matrix01", "matrix02", "gain1", "matrix10", "matrix11", "matrix12", "gain2", "matrix20", "matrix21", "matrix22" });
		break;
	case 12: // Output
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_GamutHdr",
			{ "outputGamut", "gamutSoft", "referenceWhite", "peakNits" });
		addSubgroup(L"EffectParam_OKLabImageAdjustment_Sub_DitherSplitView",
			{ "view", "split", "splitPosition", "dither", "ditherBits" });
		break;
	default: {
		std::vector<IInspectable> parameters;
		for (const auto& parameter : _parameterImpls) {
			if (!parameter->IsVisible()) continue;
			parameters.push_back(*parameter);
		}
		_sourceGroups.push_back(make_self<EffectParameterGroupViewModel>(hstring(), std::move(parameters)));
		break;
	}
	}
	_visibleParameters.clear();
}

void EffectParametersViewModel::_OKRefreshEditor() {
	_RefreshConditionalVisibility();
	_OKRefreshSourceGroup();
	_RefreshVisibleGroups();
	_OKUpdateNavItems();
	_OKUpdateSwatches();
	for (auto key : {
		L"OKSection", L"OKNavSelectedIndex", L"OKCurrentSectionTitle", L"OKColor", L"OKSlot",
		L"OKCurve", L"OKWheel", L"OKMixerVisible", L"OKSelectionVisible", L"OKCurveVisible",
		L"OKCurveIsLightness", L"OKCurveIsHueX", L"OKWheelVisible", L"OKLutVisible",
		L"HasOKContextTools"
	}) {
		RaisePropertyChanged(key);
	}
	_OKNotifyVisuals();
}

void EffectParametersViewModel::OKSection(int32_t value) {
	if (!IsOKLab() || value < 0) return;
	value = std::clamp(value, 0, 13);
	if (_okSection == value) return;
	_okSection = value;
	_okDragPoint = -1;
	_okWheelDragging = false;
	_OKRefreshEditor();
}

void EffectParametersViewModel::OKColor(int32_t value) {
	if (!IsOKLab() || value < 0) return;
	value = std::clamp(value, 0, 7);
	if (_okColor == value) return;
	_okColor = value;
	_OKRefreshEditor();
}

void EffectParametersViewModel::OKSlot(int32_t value) {
	if (!IsOKLab() || value < 0) return;
	value = std::clamp(value, 0, 1);
	if (_okSlot == value) return;
	_okSlot = value;
	_OKRefreshEditor();
}

void EffectParametersViewModel::OKCurve(int32_t value) {
	if (!IsOKLab() || value < 0) return;
	value = std::clamp(value, 0, 5);
	if (_okCurve == value) return;
	_okCurve = value;
	_okDragPoint = -1;
	_OKRefreshEditor();
}

void EffectParametersViewModel::OKWheel(int32_t value) {
	if (!IsOKLab() || value < 0) return;
	value = std::clamp(value, 0, 2);
	if (_okWheel == value) return;
	_okWheel = value;
	_okWheelDragging = false;
	_OKRefreshEditor();
}

std::vector<float> EffectParametersViewModel::_OKSnapshot() const {
	std::vector<float> result;
	result.reserve(std::size(OKLab::Parameters));
	if (!IsOKLab()) return result;
	for (const auto& p : OKLab::Parameters) {
		const auto it = _Data().find(StrHelper::UTF8ToUTF16(p.name));
		result.push_back(OKLab::Normalize(p, it == _Data().end() ? p.value : it->second));
	}
	return result;
}

void EffectParametersViewModel::_OKPushUndo(bool force, uint32_t paramIdx) {
	auto snap = _OKSnapshot();
	if (snap.empty()) return;
	const auto now = std::chrono::steady_clock::now();
	if (!force && paramIdx != UINT32_MAX && paramIdx == _okLastUndoParam &&
		(now - _okLastUndoPush) < std::chrono::milliseconds(350)) {
		return;
	}
	_okLastUndoParam = paramIdx;
	_okLastUndoPush = now;
	if (!_okUndoStack.empty() && _okUndoStack.back() == snap) return;
	if (_okUndoStack.size() >= 30) _okUndoStack.erase(_okUndoStack.begin());
	_okUndoStack.push_back(std::move(snap));
	RaisePropertyChanged(L"OKCanUndo");
	RaisePropertyChanged(L"OKUndoLabel");
}

void EffectParametersViewModel::_OKApply(const std::vector<float>& values, bool remember) {
	if (!IsOKLab() || values.size() != std::size(OKLab::Parameters)) return;
	auto before = _OKSnapshot();
	if (remember) _OKPushUndo(true);
	for (size_t i = 0; i < values.size(); ++i) {
		const auto& p = OKLab::Parameters[i];
		const float value = OKLab::Normalize(p, values[i]);
		if (value == before[i]) continue;
		_Data()[StrHelper::UTF8ToUTF16(p.name)] = value;
		ScalingService::Get().EffectParameterEdited(_scalingModeIdx, _effectIdx, std::string(p.name), value);
	}
	_SynchronizeParameters();
	ScalingModesService::Get().EffectParametersChanged.Invoke(_scalingModeIdx, _effectIdx);
	_LazySaveAppSettings();
}

void EffectParametersViewModel::OKApplyPreset() {
	OKApplyPresetAt(_okPreset);
}

void EffectParametersViewModel::OKApplyPresetAt(int32_t index) {
	if (!IsOKLab()) return;
	_okPreset = std::clamp(index, 0, 5);
	auto values = _OKSnapshot();
	if (values.empty()) return;
	OKLab::Preset(_okPreset, [&](std::string_view name, float value) {
		values[OKLab::Find(name) - OKLab::Parameters] = value;
	});
	_OKApply(values);
	RaisePropertyChanged(L"OKPreset");
}

void EffectParametersViewModel::OKResetGroup() {
	auto values = _OKSnapshot();
	if (values.empty()) return;
	OKLab::Defaults([&](std::string_view name, float value) {
		values[OKLab::Find(name) - OKLab::Parameters] = value;
	}, OKLab::Sections[_okSection]);
	_OKApply(values);
}

void EffectParametersViewModel::OKResetAll() {
	auto values = _OKSnapshot();
	if (values.empty()) return;
	for (size_t i = 0; i < values.size(); ++i) {
		values[i] = OKLab::Parameters[i].value;
	}
	_OKApply(values);
}

void EffectParametersViewModel::OKResetCurrentCurve() {
	if (!IsOKLab()) return;
	auto values = _OKSnapshot();
	if (values.empty()) return;
	const std::string prefix = "curve" + std::to_string(_okCurve);
	auto setDefault = [&](std::string_view name) {
		if (const auto* p = OKLab::Find(name)) {
			values[p - OKLab::Parameters] = p->value;
		}
	};
	setDefault(prefix + "Enabled");
	for (int i = 0; i < 8; ++i) {
		setDefault(prefix + "x" + std::to_string(i));
		setDefault(prefix + "y" + std::to_string(i));
	}
	_OKApply(values);
}

void EffectParametersViewModel::OKStoreA() {
	_okA = _OKSnapshot();
	_okViewingA = false;
	_OKNotifyVisuals();
}

void EffectParametersViewModel::OKSwapAB() {
	if (_okA.empty()) return;
	auto current = _OKSnapshot();
	_OKApply(_okA);
	_okA = std::move(current);
	_okViewingA = !_okViewingA;
	_OKNotifyVisuals();
}

void EffectParametersViewModel::OKUndo() {
	if (_okUndoStack.empty()) return;
	auto prev = std::move(_okUndoStack.back());
	_okUndoStack.pop_back();
	_OKApply(prev, false);
	RaisePropertyChanged(L"OKCanUndo");
	RaisePropertyChanged(L"OKUndoLabel");
}

Media::PointCollection EffectParametersViewModel::OKCurvePoints() const {
	Media::PointCollection result;
	if (!IsOKLab()) return result;
	float previousX = 0, previousY = 0, firstY = 0;
	for (int i = 0; i < 8; ++i) {
		auto get = [&](char axis, float fallback) {
			const auto key = L"curve" + std::to_wstring(_okCurve) + wchar_t(axis) + std::to_wstring(i);
			const auto it = _Data().find(key);
			return it == _Data().end() ? fallback : it->second;
		};
		float x = i == 0 ? 0 : i == 7 ? 1 : std::clamp(get('x', i / 7.f), previousX + .001f, 1 - (7 - i) * .001f);
		float y = get('y', _okCurve == 0 ? i / 7.f : 0);
		if (_okCurve == 0) y = i == 0 ? 0 : i == 7 ? 1 : std::clamp(y, previousY, 1.f);
		if (i == 0) firstY = y;
		if (_okCurve >= 1 && _okCurve <= 3 && i == 7) y = firstY;
		result.Append(Point{ float(x * kCurveDipW), float((1.0 - (_okCurve == 0 ? y : (y + 1.0) * 0.5)) * kCurveDipH) });
		previousX = x;
		previousY = y;
	}
	return result;
}

Media::Geometry EffectParametersViewModel::OKCurveLineGeometry() const {
	Media::PathGeometry line;
	const auto points = OKCurvePoints();
	if (points.Size() == 0) return line;
	Media::PathFigure figure;
	figure.StartPoint(points.GetAt(0));
	Media::PolyLineSegment segment;
	segment.Points(points);
	figure.Segments().Append(segment);
	line.Figures().Append(figure);
	return line;
}

Media::Geometry EffectParametersViewModel::OKCurveNodeGeometry() const {
	Media::GeometryGroup group;
	const auto points = OKCurvePoints();
	for (const auto& point : points) {
		Media::EllipseGeometry node;
		node.Center(point);
		node.RadiusX(4.5);
		node.RadiusY(4.5);
		group.Children().Append(node);
	}
	return group;
}

Media::Geometry EffectParametersViewModel::OKCurveGeometry() const {
	Media::GeometryGroup group;
	group.Children().Append(OKCurveLineGeometry());
	group.Children().Append(OKCurveNodeGeometry());
	return group;
}

void EffectParametersViewModel::OKCurvePressed(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	if (!OKCurveVisible()) return;
	auto canvas = sender.as<Controls::Canvas>();
	auto current = args.GetCurrentPoint(canvas);
	if (current.PointerDevice().PointerDeviceType() == Windows::Devices::Input::PointerDeviceType::Mouse &&
		!current.Properties().IsLeftButtonPressed()) {
		return;
	}
	auto p = current.Position();
	auto points = OKCurvePoints();
	float best = std::numeric_limits<float>::max();
	int picked = -1;
	for (uint32_t i = 0; i < points.Size(); ++i) {
		auto q = points.GetAt(i);
		float d = (q.X - p.X) * (q.X - p.X) + (q.Y - p.Y) * (q.Y - p.Y);
		if (d < best) {
			best = d;
			picked = int(i);
		}
	}
	// Lightness curve endpoints are fixed at (0,0) and (1,1); clicking them must not push empty undo.
	if (_okCurve == 0 && (picked == 0 || picked == 7)) {
		_okDragPoint = -1;
		return;
	}
	_okDragPoint = picked;
	_OKPushUndo(true);
	canvas.CapturePointer(args.Pointer());
	OKCurveMoved(sender, args);
	args.Handled(true);
}

void EffectParametersViewModel::OKCurveMoved(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	if (_okDragPoint < 0 || !OKCurveVisible()) return;
	auto canvas = sender.as<Controls::Canvas>();
	auto current = args.GetCurrentPoint(canvas);
	if (current.PointerDevice().PointerDeviceType() == Windows::Devices::Input::PointerDeviceType::Mouse &&
		!current.Properties().IsLeftButtonPressed()) {
		OKCurveReleased(sender, args);
		return;
	}
	auto point = current.Position();
	auto values = _OKSnapshot();
	const auto prefix = "curve" + std::to_string(_okCurve);
	auto get = [&](std::string name) -> float& { return values[OKLab::Find(name) - OKLab::Parameters]; };
	const auto points = OKCurvePoints();
	for (int i = 0; i < 8; ++i) {
		const auto p = points.GetAt(i);
		get(prefix + "x" + std::to_string(i)) = float(p.X / kCurveDipW);
		get(prefix + "y" + std::to_string(i)) = float(_okCurve == 0 ? 1.0 - p.Y / kCurveDipH : 1.0 - 2.0 * (p.Y / kCurveDipH));
	}
	float x = std::clamp(float(point.X / kCurveDipW), 0.f, 1.f);
	float y = std::clamp(float(1.0 - point.Y / kCurveDipH), 0.f, 1.f);
	if (_okCurve != 0) y = y * 2.f - 1.f;
	const int k = _okDragPoint;
	if (k == 0) x = 0;
	else if (k == 7) x = 1;
	else x = std::clamp(x, get(prefix + "x" + std::to_string(k - 1)) + .001f, get(prefix + "x" + std::to_string(k + 1)) - .001f);
	if (_okCurve == 0) {
		if (k == 0) y = 0;
		else if (k == 7) y = 1;
		else y = std::clamp(y, get(prefix + "y" + std::to_string(k - 1)), get(prefix + "y" + std::to_string(k + 1)));
	}
	get(prefix + "Enabled") = 1;
	get(prefix + "x" + std::to_string(k)) = x;
	get(prefix + "y" + std::to_string(k)) = y;
	if (_okCurve >= 1 && _okCurve <= 3 && (k == 0 || k == 7)) {
		get(prefix + "y0") = y;
		get(prefix + "y7") = y;
	}
	_OKApply(values, false);
	args.Handled(true);
}

void EffectParametersViewModel::OKCurveReleased(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	_okDragPoint = -1;
	sender.as<Controls::Canvas>().ReleasePointerCapture(args.Pointer());
}

Media::ImageSource EffectParametersViewModel::OKWheelImage() {
	const double scale = std::clamp(App::Get().MainWindow().CurrentDpi() / double(USER_DEFAULT_SCREEN_DPI), 1.0, 2.5);
	if (_okWheelImage && std::abs(_okWheelImageScale - scale) < 0.01) return _okWheelImage;
	_okWheelImageScale = scale;
	const int size = std::clamp(int(std::lround(kWheelDipSize * scale)), 200, 500);
	const float half = size * 0.5f;
	Media::Imaging::WriteableBitmap bitmap(size, size);
	uint8_t* bytes = nullptr;
	check_hresult(bitmap.PixelBuffer().as<::Windows::Storage::Streams::IBufferByteAccess>()->Buffer(&bytes));
	for (int y = 0; y < size; ++y) {
		for (int x = 0; x < size; ++x) {
			const float a = (x + 0.5f - half) / half;
			const float b = (half - y - 0.5f) / half;
			const auto rgb = OKLab::PreviewColor(a * 0.1f, b * 0.1f);
			const float alpha = std::clamp((1.0f - std::hypot(a, b)) * half, 0.0f, 1.0f);
			const size_t offset = size_t(y * size + x) * 4;
			bytes[offset] = uint8_t(std::round(rgb[2] * alpha * 255));
			bytes[offset + 1] = uint8_t(std::round(rgb[1] * alpha * 255));
			bytes[offset + 2] = uint8_t(std::round(rgb[0] * alpha * 255));
			bytes[offset + 3] = uint8_t(std::round(alpha * 255));
		}
	}
	bitmap.Invalidate();
	_okWheelImage = bitmap;
	return _okWheelImage;
}

double EffectParametersViewModel::OKWheelThumbCenterX() const {
	if (!IsOKLab()) return kWheelHalfDip;
	auto get = [&](std::wstring_view suffix) {
		auto it = _Data().find(L"wheel" + std::to_wstring(_okWheel) + std::wstring(suffix));
		return it == _Data().end() ? 0.f : it->second;
	};
	return kWheelHalfDip + std::cos(get(L"Hue") * .01745329252) * std::clamp(get(L"Chroma"), 0.f, .1f) * 1000.0;
}

double EffectParametersViewModel::OKWheelThumbCenterY() const {
	if (!IsOKLab()) return kWheelHalfDip;
	auto get = [&](std::wstring_view suffix) {
		auto it = _Data().find(L"wheel" + std::to_wstring(_okWheel) + std::wstring(suffix));
		return it == _Data().end() ? 0.f : it->second;
	};
	return kWheelHalfDip - std::sin(get(L"Hue") * .01745329252) * std::clamp(get(L"Chroma"), 0.f, .1f) * 1000.0;
}

double EffectParametersViewModel::OKWheelX() const {
	return OKWheelThumbCenterX() - kWheelThumbHalf;
}

double EffectParametersViewModel::OKWheelY() const {
	return OKWheelThumbCenterY() - kWheelThumbHalf;
}

void EffectParametersViewModel::OKWheelPressed(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	if (!OKWheelVisible()) return;
	auto canvas = sender.as<Controls::Canvas>();
	const auto current = args.GetCurrentPoint(canvas);
	if (current.PointerDevice().PointerDeviceType() == Windows::Devices::Input::PointerDeviceType::Mouse &&
		!current.Properties().IsLeftButtonPressed()) {
		return;
	}
	const auto p = current.Position();
	if (std::hypot(p.X - kWheelHalfDip, p.Y - kWheelHalfDip) > kWheelHalfDip + 4.0) {
		return;
	}
	_OKPushUndo(true);
	_okWheelDragging = true;
	canvas.CapturePointer(args.Pointer());
	OKWheelMoved(sender, args);
	args.Handled(true);
}

void EffectParametersViewModel::OKWheelMoved(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	if (!_okWheelDragging || !OKWheelVisible()) return;
	const auto current = args.GetCurrentPoint(sender.as<Controls::Canvas>());
	if (current.PointerDevice().PointerDeviceType() == Windows::Devices::Input::PointerDeviceType::Mouse &&
		!current.Properties().IsLeftButtonPressed()) {
		OKWheelReleased(sender, args);
		return;
	}
	const auto point = current.Position();
	auto values = _OKSnapshot();
	const auto prefix = "wheel" + std::to_string(_okWheel);
	const auto hueIndex = OKLab::Find(prefix + "Hue") - OKLab::Parameters;
	const auto chromaIndex = OKLab::Find(prefix + "Chroma") - OKLab::Parameters;
	const auto selected = OKLab::WheelValue(float((point.X - kWheelHalfDip) / kWheelHalfDip),
		float((kWheelHalfDip - point.Y) / kWheelHalfDip), values[hueIndex]);
	values[hueIndex] = selected[0];
	values[chromaIndex] = selected[1];
	_OKApply(values, false);
	args.Handled(true);
}

void EffectParametersViewModel::OKWheelReleased(IInspectable const& sender, Input::PointerRoutedEventArgs const& args) {
	_okWheelDragging = false;
	sender.as<Controls::Canvas>().ReleasePointerCapture(args.Pointer());
}

void EffectParametersViewModel::OKWheelDoubleTapped(IInspectable const&, Input::DoubleTappedRoutedEventArgs const& args) {
	if (!OKWheelVisible()) return;
	auto values = _OKSnapshot();
	if (values.empty()) return;
	const auto prefix = "wheel" + std::to_string(_okWheel);
	const auto hueIndex = OKLab::Find(prefix + "Hue") - OKLab::Parameters;
	const auto chromaIndex = OKLab::Find(prefix + "Chroma") - OKLab::Parameters;
	values[hueIndex] = OKLab::Parameters[hueIndex].value;
	values[chromaIndex] = OKLab::Parameters[chromaIndex].value;
	_OKApply(values);
	args.Handled(true);
}

void EffectParametersViewModel::_OKRefreshLutStatus() {
	if (!IsOKLab()) return;
	const auto& modes = AppSettings::Get().ScalingModes();
	if (_scalingModeIdx >= modes.size() || _effectIdx >= modes[_scalingModeIdx].effects.size()) return;
	const auto& source = modes[_scalingModeIdx].effects[_effectIdx].oklabLut;
	bool hasLut = false;
	hstring summary = OKText(L"OKLab_LutNone");
	if (!source.empty()) {
		OKLab::Cube cube;
		std::string error;
		if (OKLab::ParseCube(source, cube, error) && cube.size >= 2) {
			hasLut = true;
			summary = hstring(fmt::format(fmt::runtime(std::wstring_view(OKText(L"OKLab_LutLoadedSize"))), cube.size));
		}
	}
	if (_okHasLut != hasLut) {
		_okHasLut = hasLut;
		RaisePropertyChanged(L"OKHasLut");
	}
	if (_okLutSummary != summary) {
		_okLutSummary = std::move(summary);
		RaisePropertyChanged(L"OKLutSummary");
	}
}

fire_and_forget EffectParametersViewModel::OKImportLut() {
	if (!IsOKLab()) co_return;
	auto weak = get_weak();
	auto identity = ScalingModesService::Get().GetScalingMode(_scalingModeIdx).effects[_effectIdx].runtimeIdentity;
	co_await resume_background();
	com_ptr<IFileOpenDialog> dialog = try_create_instance<IFileOpenDialog>(CLSID_FileOpenDialog);
	if (!dialog) co_return;
	const COMDLG_FILTERSPEC filter{ L"3D LUT (*.cube)", L"*.cube" };
	dialog->SetFileTypes(1, &filter);
	auto path = FileDialogHelper::OpenFileDialog(dialog.get(), FOS_FILEMUSTEXIST);
	if (!path || path->empty()) co_return;
	std::string text;
	std::wstring errKey;
	std::string parseError;
	OKLab::Cube cube;
	std::error_code ec;
	auto size = std::filesystem::file_size(*path, ec);
	if (ec || size > 16 * 1024 * 1024) errKey = L"OKLab_LutErrTooLarge";
	else if (!Win32Helper::ReadTextFile(path->c_str(), text)) errKey = L"OKLab_LutErrRead";
	else if (!OKLab::ParseCube(text, cube, parseError)) text.clear();
	co_await App::Get().Dispatcher();
	auto self = weak.get();
	if (!self || self->_IsRemoved() || !self->IsOKLab()) co_return;
	const auto& modes = AppSettings::Get().ScalingModes();
	if (self->_scalingModeIdx >= modes.size() || self->_effectIdx >= modes[self->_scalingModeIdx].effects.size()) co_return;
	auto& item = ScalingModesService::Get().GetScalingMode(self->_scalingModeIdx).effects[self->_effectIdx];
	if (item.runtimeIdentity != identity) co_return;
	if (!errKey.empty()) {
		self->_okStatus = OKText(errKey);
	} else if (!parseError.empty()) {
		self->_okStatus = to_hstring(parseError);
	} else {
		item.oklabLut = std::move(text);
		self->_okStatus = OKText(L"OKLab_LutLoaded");
		_LazySaveAppSettings();
		self->_OKRefreshLutStatus();
		self->_RefreshConditionalVisibility();
		self->_OKUpdateNavItems();
	}
	self->RaisePropertyChanged(L"OKStatus");
}

fire_and_forget EffectParametersViewModel::OKExportLut() {
	if (!IsOKLab()) co_return;
	auto weak = get_weak();
	const auto source = ScalingModesService::Get().GetScalingMode(_scalingModeIdx).effects[_effectIdx].oklabLut;
	co_await resume_background();
	com_ptr<IFileSaveDialog> dialog = try_create_instance<IFileSaveDialog>(CLSID_FileSaveDialog);
	if (!dialog) co_return;
	const COMDLG_FILTERSPEC filter{ L"3D LUT (*.cube)", L"*.cube" };
	dialog->SetFileTypes(1, &filter);
	dialog->SetDefaultExtension(L"cube");
	dialog->SetFileName(L"OKLab LUT.cube");
	auto path = FileDialogHelper::OpenFileDialog(dialog.get());
	if (!path || path->empty()) co_return;
	OKLab::Cube cube;
	std::string error;
	if (!source.empty()) OKLab::ParseCube(source, cube, error);
	bool writeFailed = false;
	if (error.empty() && !Win32Helper::WriteTextFile(path->c_str(), OKLab::ExportCube(cube))) writeFailed = true;
	co_await App::Get().Dispatcher();
	auto self = weak.get();
	if (!self) co_return;
	if (writeFailed) self->_okStatus = OKText(L"OKLab_LutErrExport");
	else if (!error.empty()) self->_okStatus = to_hstring(error);
	else self->_okStatus = OKText(L"OKLab_LutSaved");
	self->RaisePropertyChanged(L"OKStatus");
}

void EffectParametersViewModel::OKClearLut() {
	if (!IsOKLab()) return;
	ScalingModesService::Get().GetScalingMode(_scalingModeIdx).effects[_effectIdx].oklabLut.clear();
	_okStatus = OKText(L"OKLab_LutRestart");
	RaisePropertyChanged(L"OKStatus");
	_OKRefreshLutStatus();
	_RefreshConditionalVisibility();
	_OKUpdateNavItems();
	_LazySaveAppSettings();
}

}
