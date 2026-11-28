#pragma once
#include "EffectPickerModel.h"
#include "EffectHelper.h"

namespace Magpie {

class EffectCatalog {
public:
	static const EffectCatalog& Get();
	const EffectPickerEntry* Find(std::wstring_view id) const;
	std::wstring_view DisplayName(std::wstring_view id) const noexcept {
		if (const auto* entry = Find(id); entry && !entry->name.empty()) {
			return entry->name;
		}
		return EffectHelper::GetDisplayName(id);
	}
	const std::vector<EffectPickerCategory>& Categories() const { return _categories; }
private:
	EffectCatalog();
	std::vector<EffectPickerEntry> _entries;
	std::vector<EffectPickerCategory> _categories;
};

}
