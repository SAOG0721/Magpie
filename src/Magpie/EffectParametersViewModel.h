#pragma once
#include "EffectParameterGroupViewModel.g.h"
#include "EffectParametersViewModel.g.h"
#include "FrayxelCapabilityItem.g.h"
#include "OKLabNavGroup.g.h"
#include "OKLabSectionItem.g.h"
#include "OKLabSwatchItem.g.h"
#include "ScalingModeParameter.g.h"
#include <parallel_hashmap/phmap.h>
#include "Event.h"
#include "EffectChoiceItems.h"
#include "EffectParameterValue.h"
#include "ParameterFlyoutTrace.h"
#include <optional>
#include <cmath>
#include <limits>

namespace Magpie {
struct EffectInfo;
}

namespace winrt::Magpie::implementation {

struct ScalingModeParameter : ScalingModeParameterT<ScalingModeParameter>,
		wil::notify_property_changed_base<ScalingModeParameter> {
	ScalingModeParameter(uint32_t index, hstring label, bool initValue, bool defaultValue = false)
		: _index(index), _label(std::move(label)), _isBoolean(true),
		_defaultValue(defaultValue ? 1.0 : 0.0), _value(initValue ? 1.0 : 0.0) {}

	ScalingModeParameter(
		uint32_t index,
		hstring label,
		float initValue,
		float minimum,
		float maximum,
		float step,
		float defaultValue
	) : _index(index), _label(std::move(label)), _minimum(minimum),
		_maximum(maximum), _step(step), _defaultValue(defaultValue), _value(initValue) {}

	ScalingModeParameter(
		uint32_t index,
		hstring label,
		double initValue,
		std::vector<std::pair<int, hstring>> choices,
		double defaultValue = 0.0
	) : _index(index), _label(std::move(label)), _isChoice(true),
		_defaultValue(defaultValue), _value(initValue) {
		_RebuildChoices(choices);
		// Unsupported imported values remain an unselected draft until the user
		// explicitly chooses an option. Never reinterpret a removed enum as 0.
	}

	void _RebuildChoices(
		const std::vector<std::pair<int, hstring>>& choices
	) {
		// Keep the same collection and selection while a dropdown is active.
		bool unchanged = _choices && _choices.Size() == choices.size() && _choiceValues.size() == choices.size();
		for (size_t i = 0; unchanged && i < choices.size(); ++i)
			unchanged = _choiceValues[i] == choices[i].first && _choices.GetAt(uint32_t(i)) == choices[i].second;
		if (unchanged) return;
		std::vector<hstring> items;
		items.reserve(choices.size());
		_choiceValues.clear();
		_choiceValues.reserve(choices.size());
		for (const auto& [value, choiceLabel] : choices) {
			_choiceValues.push_back(value);
			items.push_back(choiceLabel);
		}
		if (_choices) {
			::Magpie::TraceParameterFlyout("Choices.Reset", uintptr_t(this), _choices.Size(), items.size());
			_choices.ReplaceAll(items);
		} else {
			_choices = ::Magpie::MakeEffectChoiceItems(std::move(items));
		}
		assert(_choices.Size() == choices.size());
		assert(_choices.try_as<IIterable<IInspectable>>());
		RaisePropertyChanged(L"Choices");
		RaisePropertyChanged(L"ChoiceIndex");
	}

	uint32_t Index() const noexcept {
		return _index;
	}

	bool IsBoolean() const noexcept {
		return _isBoolean;
	}
	bool IsCheckBox() const noexcept { return _isBoolean && !isDisclosure; }
	bool IsDisclosure() const noexcept { return isDisclosure; }
	hstring DisclosureGlyph() const { return BooleanValue() ? L"\uE70D" : L"\uE76C"; }
	bool isDisclosure = false;

	bool IsChoice() const noexcept {
		return _isChoice;
	}

	bool IsFloat() const noexcept {
		return !_isBoolean && !_isChoice;
	}

	bool IsVisible() const noexcept {
		return _isVisible;
	}

	void IsVisible(bool value) {
		if (_isVisible == value) return;
		_isVisible = value;
		RaisePropertyChanged(L"IsVisible");
	}

	bool BooleanValue() const noexcept {
		return _value != 0.0;
	}

	void BooleanValue(bool value) {
		// A row's non-applicable binding must never coerce another parameter type.
		const double next = value ? 1.0 : 0.0;
		if (!_isBoolean || !_isEnabled || _value == next) return;
		_value = next;
		RaisePropertyChanged(L"BooleanValue");
		RaisePropertyChanged(L"IsModified");
		if (isDisclosure) RaisePropertyChanged(L"DisclosureGlyph");
	}

	bool IsEnabled() const noexcept { return _isEnabled; }
	void IsEnabled(bool value) {
		if (_isEnabled == value) return;
		_isEnabled = value;
		RaisePropertyChanged(L"IsEnabled");
	}

	int32_t ChoiceValue() const noexcept {
		return std::isfinite(_value) && _value >= std::numeric_limits<int32_t>::min() &&
			_value <= std::numeric_limits<int32_t>::max() ? static_cast<int32_t>(_value) :
			std::numeric_limits<int32_t>::min();
	}

	void ChoiceValue(int32_t value) {
		if (!_isChoice || !_isEnabled) return;
		const auto choice = std::find(_choiceValues.begin(), _choiceValues.end(), value);
		if (choice != _choiceValues.end() && !IsChoiceAllowed(int32_t(choice - _choiceValues.begin()))) {
			RaisePropertyChanged(L"ChoiceIndex");
			return;
		}
		if (!_isEnabled || std::find(_choiceValues.begin(), _choiceValues.end(), value) ==
			_choiceValues.end() || _value == value) {
			return;
		}
		_value = value;
		RaisePropertyChanged(L"ChoiceValue");
		RaisePropertyChanged(L"ChoiceIndex");
		RaisePropertyChanged(L"IsModified");
	}

	int32_t ChoiceIndex() const noexcept {
		if (!std::isfinite(_value) || _value != std::floor(_value) ||
			_value < std::numeric_limits<int32_t>::min() || _value > std::numeric_limits<int32_t>::max()) return -1;
		const auto it = std::find(
			_choiceValues.begin(), _choiceValues.end(), ChoiceValue());
		return it == _choiceValues.end() ? -1 :
			static_cast<int32_t>(std::distance(_choiceValues.begin(), it));
	}

	void ChoiceIndex(int32_t index) {
		if (!_isChoice || !_isEnabled || index < 0 || static_cast<size_t>(index) >= _choiceValues.size()) {
			return;
		}
		ChoiceValue(_choiceValues[index]);
	}

	IObservableVector<hstring> Choices() const noexcept {
		return _choices;
	}
	void ChoiceAvailability(std::vector<bool> allowed, hstring reason) {
		_choiceAllowed = std::move(allowed); _choiceReason = std::move(reason);
	}
	bool IsChoiceAllowed(int32_t index) const noexcept {
		return index >= 0 && size_t(index) < _choiceValues.size() &&
			(_choiceAllowed.empty() || _choiceAllowed[size_t(index)]);
	}
	hstring ChoiceReason(int32_t index) const { return IsChoiceAllowed(index) ? hstring() : _choiceReason; }
	const std::vector<int>& ChoiceValues() const noexcept { return _choiceValues; }
	Magpie::ScalingModeParameter Companion() const noexcept { return _companion; }
	void Companion(Magpie::ScalingModeParameter value) { _companion = std::move(value); }
	bool HasCompanion() const noexcept { return bool(_companion); }

	double Value() const noexcept {
		return _value;
	}

	void Value(double value) {
		if (!IsFloat() || !_isEnabled) return;
		if (_descriptor) {
			value = _descriptor->inputStep > 0
				? ::Magpie::NormalizeEffectParameterInput(*_descriptor, float(value))
				: ::Magpie::NormalizeEffectParameterValue(*_descriptor, float(value));
		}
		if (!_isEnabled || _value == value) return;
		_value = value;
		RaisePropertyChanged(L"Value");
		RaisePropertyChanged(L"ValueText");
		RaisePropertyChanged(L"EditableValue");
		RaisePropertyChanged(L"SliderValue");
		RaisePropertyChanged(L"IsModified");
	}
	void ConfigureDescriptor(const ::Magpie::EffectParameterDesc& value) { _descriptor = value; }
	void AllowNumericTextInput(bool value) noexcept { _allowNumericTextInput = value; }
	void ValueSuffix(std::wstring_view suffix) { _valueSuffix = suffix; }
	bool IsPreciseInput() const noexcept { return (_descriptor && _descriptor->inputStep > 0) || _allowNumericTextInput; }
	bool IsLegacyNumeric() const noexcept { return !IsPreciseInput(); }
	hstring EditableValue() const noexcept;
	void EditableValue(hstring const& value);
	hstring InputError() const noexcept { return _inputError; }
	bool HasInputError() const noexcept { return !_inputError.empty(); }
	double SliderMinimum() const noexcept {
		// Keep every discrete slider on a 0-based tick range so XAML x:Bind
		// initialization (Maximum -> Minimum -> Value) never triggers RangeBase
		// coercion from default Value=0 back into TwoWay SliderValue when MIN>0 or MAX<0.
		return _UseSliderTicks() ? 0.0 : _minimum;
	}
	double SliderMaximum() const noexcept {
		int tick = 0, maximum = 0;
		if (_descriptor && ::Magpie::GetEffectParameterTicks(*_descriptor, float(_value), tick, maximum)) {
			return double(maximum);
		}
		return _maximum;
	}
	double SliderStep() const noexcept { return _UseSliderTicks() ? 1.0 : _step; }
	double SliderValue() const noexcept {
		int tick = 0, maximum = 0;
		if (_descriptor && ::Magpie::GetEffectParameterTicks(*_descriptor, float(_value), tick, maximum)) {
			return double(tick);
		}
		return _value;
	}
	void SliderValue(double value) {
		if (!IsFloat() || !_isEnabled || !std::isfinite(value)) return;
		int tick = 0, maximum = 0;
		if (_descriptor && ::Magpie::GetEffectParameterTicks(*_descriptor, float(_value), tick, maximum)) {
			// Binding initialization must not quantize an existing non-grid value.
			const int targetTick = int(std::lround(value));
			if (targetTick == tick) return;
			Value(::Magpie::GetEffectParameterValueFromTick(*_descriptor, targetTick, maximum));
			return;
		}
		Value(value);
	}
	void StepValue(bool up, bool coarse = false) {
		if (!IsPreciseInput()) return;
		if (_descriptor && _descriptor->inputStep > 0) {
			Value(::Magpie::StepEffectParameter(*_descriptor, float(_value), up, coarse));
		} else {
			const double delta = (up ? 1.0 : -1.0) * std::max(_step, 1e-6) * (coarse ? 10.0 : 1.0);
			Value(std::clamp(_value + delta, _minimum, _maximum));
		}
	}

	double DefaultValue() const noexcept { return _defaultValue; }
	bool IsModified() const noexcept {
		if (_isBoolean) return BooleanValue() != (_defaultValue != 0.0);
		return std::abs(_value - _defaultValue) > 1e-5;
	}
	void ResetToDefault() {
		if (!_isEnabled || !_isVisible) return;
		if (_isBoolean) BooleanValue(_defaultValue != 0.0);
		else if (_isChoice) ChoiceValue(static_cast<int32_t>(std::lround(_defaultValue)));
		else Value(_defaultValue);
	}

	void SynchronizeValue(float value) {
		if (_value == value) return;
		_value = value;
		if (_isBoolean) {
			RaisePropertyChanged(L"BooleanValue");
			if (isDisclosure) RaisePropertyChanged(L"DisclosureGlyph");
		}
		else if (_isChoice) {
			RaisePropertyChanged(L"ChoiceValue");
			RaisePropertyChanged(L"ChoiceIndex");
		} else {
			RaisePropertyChanged(L"Value");
			RaisePropertyChanged(L"ValueText");
			RaisePropertyChanged(L"EditableValue");
			RaisePropertyChanged(L"SliderValue");
		}
		RaisePropertyChanged(L"IsModified");
	}

	hstring ValueText() const noexcept;

	hstring Label() const noexcept {
		return _label;
	}
	hstring Tooltip() const noexcept { return _tooltip; }
	bool HasTooltip() const noexcept { return !_tooltip.empty(); }
	void Tooltip(hstring value) {
		if (_tooltip == value) return;
		const bool hadTooltip = !_tooltip.empty();
		_tooltip = std::move(value);
		RaisePropertyChanged(L"Tooltip");
		if (hadTooltip != !_tooltip.empty()) RaisePropertyChanged(L"HasTooltip");
	}
	hstring Subheader() const noexcept { return _subheader; }
	bool HasSubheader() const noexcept { return !_subheader.empty(); }
	void Subheader(hstring value) {
		if (_subheader == value) return;
		const bool hadSubheader = !_subheader.empty();
		_subheader = std::move(value);
		RaisePropertyChanged(L"Subheader");
		if (hadSubheader != !_subheader.empty()) RaisePropertyChanged(L"HasSubheader");
	}

	bool HasDescriptionLine() const noexcept {
		return std::wstring_view(_label).find(L'\n') != std::wstring_view::npos;
	}

	bool HasNoDescriptionLine() const noexcept {
		return !HasDescriptionLine();
	}

	hstring PrimaryLabel() const {
		const std::wstring_view label(_label);
		const size_t lineBreak = label.find(L'\n');
		return lineBreak == std::wstring_view::npos ?
			_label : hstring(label.substr(0, lineBreak));
	}

	hstring DescriptionLabel() const {
		const std::wstring_view label(_label);
		const size_t lineBreak = label.find(L'\n');
		return lineBreak == std::wstring_view::npos ?
			hstring() : hstring(label.substr(lineBreak + 1));
	}

	double Minimum() const noexcept {
		return _minimum;
	}

	double Maximum() const noexcept {
		return _maximum;
	}

	double Step() const noexcept {
		return _step;
	}

	double OKLabRowWidth() const noexcept {
		return _oklabRowWidth;
	}

	void OKLabRowWidth(double value) {
		if (std::abs(_oklabRowWidth - value) < 0.5) return;
		_oklabRowWidth = value;
		RaisePropertyChanged(L"OKLabRowWidth");
	}

private:
	bool _UseSliderTicks() const noexcept {
		int tick = 0, maximum = 0;
		return _descriptor && ::Magpie::GetEffectParameterTicks(*_descriptor, float(_value), tick, maximum);
	}

	const uint32_t _index;
	const hstring _label;
	hstring _tooltip;
	const bool _isBoolean = false;
	const bool _isChoice = false;
	bool _isVisible = true;
	bool _isEnabled = true;
	const double _minimum = 0.0;
	const double _maximum = 1.0;
	const double _step = 1.0;
	const double _defaultValue = 0.0;
	double _value;
	IObservableVector<hstring> _choices{ nullptr };
	std::vector<int> _choiceValues;
	std::vector<bool> _choiceAllowed;
	hstring _choiceReason;
	Magpie::ScalingModeParameter _companion{ nullptr };
	std::optional<::Magpie::EffectParameterDesc> _descriptor;
	hstring _inputError;
	hstring _subheader;
	bool _allowNumericTextInput = false;
	std::wstring _valueSuffix;
	double _oklabRowWidth = 300.0;
};

struct EffectParameterGroupViewModel :
		EffectParameterGroupViewModelT<EffectParameterGroupViewModel>,
		wil::notify_property_changed_base<EffectParameterGroupViewModel> {
	EffectParameterGroupViewModel(
		hstring label,
		std::vector<IInspectable>&& params,
		bool isCard = false
	);

	hstring Label() const noexcept { return _label; }
	bool HasLabel() const noexcept { return !_label.empty(); }
	bool IsVisible() const noexcept { return _isVisible; }
	bool ShowLeadingSeparator() const noexcept { return _showLeadingSeparator; }
	bool IsCard() const noexcept { return _isCard; }
	Thickness GroupPadding() const noexcept { return _isCard ? Thickness{ 14, 12, 14, 14 } : Thickness{ 0, 0, 0, 0 }; }
	Thickness GroupBorderThickness() const noexcept { return _isCard ? Thickness{ 1, 1, 1, 1 } : Thickness{ 0, 0, 0, 0 }; }
	IVector<IInspectable> Params() const noexcept { return _params; }
	void RefreshVisibility();
	void ShowLeadingSeparator(bool value);
	void UpdateParameters(const std::vector<IInspectable>& parameters);

private:
	hstring _label;
	IVector<IInspectable> _params{ nullptr };
	bool _isVisible = true;
	bool _showLeadingSeparator = false;
	bool _isCard = false;
};

struct OKLabSectionItem :
		OKLabSectionItemT<OKLabSectionItem>,
		wil::notify_property_changed_base<OKLabSectionItem> {
	OKLabSectionItem(int32_t sectionIndex, hstring name, hstring iconGlyph, hstring categoryHeader)
		: _sectionIndex(sectionIndex), _name(std::move(name)), _iconGlyph(std::move(iconGlyph)), _categoryHeader(std::move(categoryHeader)) {}

	int32_t SectionIndex() const noexcept { return _sectionIndex; }
	hstring Name() const noexcept { return _name; }
	hstring IconGlyph() const noexcept { return _iconGlyph; }
	hstring CategoryHeader() const noexcept { return _categoryHeader; }
	bool HasCategoryHeader() const noexcept { return !_categoryHeader.empty(); }
	bool IsModified() const noexcept { return _isModified; }
	void IsModified(bool value) {
		if (_isModified == value) return;
		_isModified = value;
		RaisePropertyChanged(L"IsModified");
	}
	bool IsSelected() const noexcept { return _isSelected; }
	void IsSelected(bool value) {
		if (_isSelected == value) return;
		_isSelected = value;
		RaisePropertyChanged(L"IsSelected");
	}

private:
	int32_t _sectionIndex = 0;
	hstring _name;
	hstring _iconGlyph;
	hstring _categoryHeader;
	bool _isModified = false;
	bool _isSelected = false;
};

struct OKLabNavGroup : OKLabNavGroupT<OKLabNavGroup> {
	OKLabNavGroup(hstring header, bool showDivider, IVector<IInspectable> items)
		: _header(std::move(header)), _showDivider(showDivider), _items(std::move(items)) {}

	hstring Header() const noexcept { return _header; }
	bool ShowDivider() const noexcept { return _showDivider; }
	IVector<IInspectable> Items() const noexcept { return _items; }

private:
	hstring _header;
	bool _showDivider = false;
	IVector<IInspectable> _items{ nullptr };
};

struct OKLabSwatchItem :
		OKLabSwatchItemT<OKLabSwatchItem>,
		wil::notify_property_changed_base<OKLabSwatchItem> {
	OKLabSwatchItem(int32_t index, hstring name, Media::SolidColorBrush brush)
		: _index(index), _name(std::move(name)), _swatchBrush(std::move(brush)) {}

	int32_t Index() const noexcept { return _index; }
	hstring Name() const noexcept { return _name; }
	Media::SolidColorBrush SwatchBrush() const noexcept { return _swatchBrush; }
	bool IsSelected() const noexcept { return _isSelected; }
	void IsSelected(bool value) {
		if (_isSelected == value) return;
		_isSelected = value;
		RaisePropertyChanged(L"IsSelected");
	}
	bool IsModified() const noexcept { return _isModified; }
	void IsModified(bool value) {
		if (_isModified == value) return;
		_isModified = value;
		RaisePropertyChanged(L"IsModified");
	}

private:
	int32_t _index = 0;
	hstring _name;
	Media::SolidColorBrush _swatchBrush{ nullptr };
	bool _isSelected = false;
	bool _isModified = false;
};

struct FrayxelCapabilityItem :
		FrayxelCapabilityItemT<FrayxelCapabilityItem>,
		wil::notify_property_changed_base<FrayxelCapabilityItem> {
	FrayxelCapabilityItem(hstring label, hstring statusText, bool isActive)
		: _label(std::move(label)), _statusText(std::move(statusText)), _isActive(isActive) {}

	hstring Label() const noexcept { return _label; }
	hstring StatusText() const noexcept { return _statusText; }
	bool IsActive() const noexcept { return _isActive; }
	bool IsInactive() const noexcept { return !_isActive; }

	void Update(hstring statusText, bool isActive) {
		if (_statusText != statusText) {
			_statusText = std::move(statusText);
			RaisePropertyChanged(L"StatusText");
		}
		if (_isActive != isActive) {
			_isActive = isActive;
			RaisePropertyChanged(L"IsActive");
			RaisePropertyChanged(L"IsInactive");
		}
	}

private:
	hstring _label;
	hstring _statusText;
	bool _isActive = false;
};

struct EffectParametersViewModel : EffectParametersViewModelT<EffectParametersViewModel>,
		wil::notify_property_changed_base<EffectParametersViewModel> {
	EffectParametersViewModel(uint32_t scalingModeIdx, uint32_t effectIdx);
	bool IsOKLab() const noexcept;
	bool IsNotOKLab() const noexcept { return !IsOKLab(); }
	bool IsDLSSNR() const noexcept;
	bool IsComplexEffect() const noexcept;
	bool ShowTopHeaderRow() const noexcept { return IsDLSSNR() || ShowTopResetAll(); }
	bool ShowTopResetAll() const noexcept { return !IsOKLab() && IsComplexEffect(); }
	bool ShowBottomResetAll() const noexcept { return !IsOKLab() && !IsComplexEffect() && _parameterImpls.size() >= 2; }
	double GroupSpacing() const noexcept { return IsDLSSNR() ? 12.0 : 24.0; }
	int32_t DLSSNRTab() const noexcept { return _dlssnrTab; }
	void DLSSNRTab(int32_t value);
	IVector<hstring> DLSSNRTabs() const;
	IVector<IInspectable> HeaderParams() const noexcept { return _headerParams; }
	bool HasHeaderParams() const noexcept { return _headerParams && _headerParams.Size() > 0; }
	bool HasModifiedParameters() const noexcept;
	void ResetAllParameters();
	bool OKCanUndo() const noexcept { return !_okUndoStack.empty(); }
	hstring OKUndoLabel() const;
	bool OKCanSwapAB() const noexcept { return !_okA.empty(); }
	hstring OKActiveSlotLabel() const;
	bool OKShowRawCurveCoords() const noexcept { return _okShowRawCurveCoords; }
	void OKShowRawCurveCoords(bool value);
	IVector<hstring> OKSectionLabels() const;
	IVector<IInspectable> OKNavItems();
	IVector<IInspectable> OKNavGroups();
	int32_t OKNavSelectedIndex() const noexcept;
	void OKNavSelectedIndex(int32_t value);
	IVector<IInspectable> OKColorSwatches();
	hstring OKCurrentSectionTitle() const;
	bool OKCurrentSectionModified() const noexcept { return _okCurrentSectionModified; }
	bool OKHasLut() const noexcept { return _okHasLut; }
	hstring OKLutSummary() const noexcept { return _okLutSummary; }
	int32_t OKSection() const noexcept { return _okSection; }
	int32_t OKColor() const noexcept { return _okColor; }
	int32_t OKSlot() const noexcept { return _okSlot; }
	int32_t OKCurve() const noexcept { return _okCurve; }
	int32_t OKPreset() const noexcept { return _okPreset; }
	void OKSection(int32_t value);
	void OKColor(int32_t value);
	void OKSlot(int32_t value);
	void OKCurve(int32_t value);
	void OKPreset(int32_t value) noexcept { if(value>=0)_okPreset=std::clamp(value,0,5); }
	int32_t OKWheel() const noexcept { return _okWheel; }
	void OKWheel(int32_t value);
	bool OKWheelVisible() const noexcept { return IsOKLab() && _okSection==4; }
	IVector<hstring> OKWheels() const;
	Media::ImageSource OKWheelImage();
	double OKWheelX() const;
	double OKWheelY() const;
	double OKWheelThumbCenterX() const;
	double OKWheelThumbCenterY() const;
	void OKWheelPressed(IInspectable const&, Input::PointerRoutedEventArgs const&);
	void OKWheelMoved(IInspectable const&, Input::PointerRoutedEventArgs const&);
	void OKWheelReleased(IInspectable const&, Input::PointerRoutedEventArgs const&);
	void OKWheelDoubleTapped(IInspectable const&, Input::DoubleTappedRoutedEventArgs const&);
	bool OKMixerVisible() const noexcept { return IsOKLab() && _okSection==3; }
	bool OKSelectionVisible() const noexcept { return IsOKLab() && _okSection==5; }
	bool OKCurveVisible() const noexcept { return IsOKLab() && _okSection==8; }
	bool OKCurveIsLightness() const noexcept { return IsOKLab() && _okSection==8 && _okCurve==0; }
	bool OKCurveIsHueX() const noexcept { return IsOKLab() && _okSection==8 && _okCurve>=1 && _okCurve<=3; }
	bool OKLutVisible() const noexcept { return IsOKLab() && _okSection==13; }
	IVector<hstring> OKSections() const;
	IVector<hstring> OKColors() const;
	IVector<hstring> OKSlots() const;
	IVector<hstring> OKCurves() const;
	IVector<hstring> OKPresets() const;
	hstring OKStatus() const noexcept { return _okStatus; }
	Media::PointCollection OKCurvePoints() const;
	Media::Geometry OKCurveGeometry() const;
	Media::Geometry OKCurveLineGeometry() const;
	Media::Geometry OKCurveNodeGeometry() const;
	void OKApplyPreset();
	void OKApplyPresetAt(int32_t index);
	void OKSelectColor(int32_t index);
	void OKResetGroup();
	void OKResetAll();
	void OKResetCurrentCurve();
	void OKStoreA();
	void OKSwapAB();
	void OKUndo();
	winrt::fire_and_forget OKImportLut();
	winrt::fire_and_forget OKExportLut();
	void OKClearLut();
	void OKCurvePressed(IInspectable const&, Input::PointerRoutedEventArgs const&);
	void OKCurveMoved(IInspectable const&, Input::PointerRoutedEventArgs const&);
	void OKCurveReleased(IInspectable const&, Input::PointerRoutedEventArgs const&);

	uint32_t ScalingModeIdx() const noexcept {
		return _scalingModeIdx;
	}

	void ScalingModeIdx(uint32_t value) noexcept {
		_scalingModeIdx = value;
	}

	uint32_t EffectIdx() const noexcept {
		return _effectIdx;
	}

	void EffectIdx(uint32_t value) noexcept {
		_effectIdx = value;
	}

	IVector<IInspectable> Groups() const noexcept {
		return _groups;
	}
	double ContentWidth() const noexcept { return _contentWidth; }
	double ContentMaxHeight() const noexcept { return _contentMaxHeight; }
	bool HasOKContextTools() const noexcept {
		return OKMixerVisible() || OKSelectionVisible() || OKWheelVisible() || OKCurveVisible() || OKLutVisible();
	}
	hstring ValidationMessage() const noexcept { return _validationMessage; }
	bool HasValidationMessage() const noexcept { return !_validationMessage.empty(); }
	hstring InfoMessage() const noexcept { return _infoMessage; }
	bool HasInfoMessage() const noexcept { return !_infoMessage.empty(); }
	bool ShowHdrAdvancedToggle() const noexcept { return _showHdrAdvancedToggle; }
	bool HdrAdvancedExpanded() const noexcept { return _hdrAdvancedExpanded; }
	void HdrAdvancedExpanded(bool value);
	void ToggleHdrAdvanced() { HdrAdvancedExpanded(!_hdrAdvancedExpanded); }
	bool ShowDlssNrHeaderParams() const noexcept { return IsDLSSNR() && HasHeaderParams(); }
	bool ShowHdrHeaderParams() const noexcept { return !IsDLSSNR() && HasHeaderParams(); }
	hstring HdrAdvancedGlyph() const { return _hdrAdvancedExpanded ? L"\uE70E" : L"\uE70D"; }
	bool ShowMatchDisplayWhite() const noexcept { return _showMatchDisplayWhite; }
	hstring MatchDisplayWhiteLabel() const noexcept { return _matchDisplayWhiteLabel; }
	void MatchDisplayWhite();
	bool IsFrayxelFG() const noexcept;
	bool IsFrayxelPresetStandard() const noexcept { return _frayxelPresetIndex == 0; }
	void IsFrayxelPresetStandard(bool value) { if (value) _SetFrayxelPresetIndex(0); }
	bool IsFrayxelPresetBalanced() const noexcept { return _frayxelPresetIndex == 1; }
	void IsFrayxelPresetBalanced(bool value) { if (value) _SetFrayxelPresetIndex(1); }
	bool IsFrayxelPresetPerformance() const noexcept { return _frayxelPresetIndex == 2; }
	void IsFrayxelPresetPerformance(bool value) { if (value) _SetFrayxelPresetIndex(2); }
	bool IsFrayxelPresetModified() const noexcept { return _frayxelPresetIndex != 1; }
	void ResetFrayxelPreset();
	hstring FrayxelPresetHeader() const;
	hstring FrayxelPresetTooltip() const;
	hstring FrayxelPresetStandardLabel() const;
	hstring FrayxelPresetBalancedLabel() const;
	hstring FrayxelPresetPerformanceLabel() const;
	IVector<IInspectable> FrayxelCapabilities() const noexcept { return _frayxelCapabilities; }

	void UpdateLayoutSize(double availableWidth, double availableHeight);
	void RefreshChainState() {
		if (_IsRemoved()) return;
		_RefreshConditionalVisibility();
		_RefreshVisibleGroups();
	}

private:
	bool _IsRemoved() const noexcept;

	void _ScalingModeParameter_PropertyChanged(
		IInspectable const& sender,
		PropertyChangedEventArgs const& args
	);

	phmap::flat_hash_map<std::wstring, float>& _Data() const;
	void _RefreshVisibleGroups();
	void _RefreshConditionalVisibility();

	IVector<IInspectable> _groups{ nullptr };
	IVector<IInspectable> _headerParams{ nullptr };
	std::vector<com_ptr<EffectParameterGroupViewModel>> _groupImpls;
	std::vector<com_ptr<EffectParameterGroupViewModel>> _sourceGroups;
	std::vector<uint32_t> _visibleParameters;
	std::vector<com_ptr<ScalingModeParameter>> _parameterImpls;
	std::vector<hstring> _cachedTooltips;
	void _RebuildDLSSNRGroups();
	::Magpie::Event<uint32_t, uint32_t>::EventRevoker _parameterChangedRevoker;
	::Magpie::Event<>::EventRevoker _runtimeStatusChangedRevoker;
	bool _synchronizing = false;
	hstring _validationMessage;
	hstring _infoMessage;
	bool _hdrAdvancedExpanded = false;
	bool _hdrAdvancedInitialized = false;
	bool _showHdrAdvancedToggle = false;
	float _detectedMonitorWhiteNits = 0.0f;
	bool _showMatchDisplayWhite = false;
	hstring _matchDisplayWhiteLabel;
	void _SynchronizeParameters();
	void _RefreshRuntimeResolution();
	void _RefreshDetectedMonitorWhite();

	double _contentWidth = 260.0;
	double _contentMaxHeight = 600.0;

	uint32_t _scalingModeIdx;
	uint32_t _effectIdx;
	const ::Magpie::EffectInfo* _effectInfo = nullptr;
	int32_t _okSection=0,_okColor=0,_okSlot=0,_okCurve=0,_okPreset=0,_okDragPoint=-1;
	int32_t _okWheel=0;
	int32_t _dlssnrTab=0;
	int32_t _frayxelPresetIndex = 1;
	IVector<IInspectable> _frayxelCapabilities{ nullptr };
	std::vector<com_ptr<FrayxelCapabilityItem>> _frayxelCapabilityImpls;
	void _SetFrayxelPresetIndex(int32_t value);
	void _InitFrayxelCapabilities();
	void _RefreshFrayxelCapabilities();
	bool _okWheelDragging=false;
	bool _okShowRawCurveCoords=false;
	bool _okViewingA=false;
	bool _okCurrentSectionModified=false;
	bool _okHasLut=false;
	hstring _okLutSummary;
	Media::ImageSource _okWheelImage{nullptr};
	double _okWheelImageScale = 1.0;
	void _OKNotifyVisuals();
	hstring _okStatus;
	std::vector<float> _okA;
	std::vector<std::vector<float>> _okUndoStack;
	std::chrono::steady_clock::time_point _okLastUndoPush{};
	uint32_t _okLastUndoParam = UINT32_MAX;
	IObservableVector<hstring> _okSectionLabels{ nullptr };
	IVector<IInspectable> _okNavItems{ nullptr };
	IVector<IInspectable> _okNavGroups{ nullptr };
	std::vector<com_ptr<OKLabSectionItem>> _okNavItemImpls;
	IVector<IInspectable> _okColorSwatches{ nullptr };
	std::vector<com_ptr<OKLabSwatchItem>> _okSwatchImpls;
	void _OKInitNavItems();
	void _OKUpdateNavItems();
	void _OKInitSwatches();
	void _OKUpdateSwatches();
	void _OKRefreshLutStatus();
	void _OKPushUndo(bool force = true, uint32_t paramIdx = UINT32_MAX);
	void _OKRebuildSectionLabels() const;
	std::vector<float> _OKSnapshot() const;
	void _OKApply(const std::vector<float>& values, bool remember=true);
	void _OKRefreshEditor();
	void _OKRefreshSourceGroup();
	static void _LazySaveAppSettings();
};

}
