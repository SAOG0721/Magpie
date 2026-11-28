#pragma once
#include "OKLabParameters.h"
#include "OKLabColor.h"
#include "ParameterPanelLayout.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <imgui.h>

namespace Magpie {

struct OKLabEditorState {
	int section = 0, color = 0, slot = 0, curve = 0, wheel = 0, preset = 0, drag = -1;
	std::vector<float> a, undo;
	std::vector<std::vector<float>> undoStack;
	std::string lastUndoParam;
	std::chrono::steady_clock::time_point lastUndoTime{};
	bool viewingA = false;
	bool showRawCurveCoords = false;
	bool resetAllConfirmPending = false;
	bool picking = false;
	bool pickArmed = false;
	int pickSlot = 0;
	bool compactToolsExpanded = false;
	std::optional<std::array<float, 3>> lastPickedRgb;
	std::shared_ptr<OKLab::PickResult> pickResult;

	bool HasSectionTools() const noexcept {
		return section == 3 || section == 4 || section == 5 || section == 8 || section == 13;
	}

	bool CanUndo() const noexcept { return !undoStack.empty() || !undo.empty(); }

	void PushUndo(std::vector<float> snap, std::string_view paramKey = {}) {
		if (snap.size() != std::size(OKLab::Parameters)) return;
		if (!undoStack.empty() && undoStack.back() == snap) return;
		const auto now = std::chrono::steady_clock::now();
		if (!paramKey.empty() && paramKey == lastUndoParam && !undoStack.empty() &&
			(now - lastUndoTime) < std::chrono::milliseconds(350)) {
			lastUndoTime = now;
			return;
		}
		if (undoStack.size() >= 30) {
			undoStack.erase(undoStack.begin());
		}
		undoStack.push_back(std::move(snap));
		undo = undoStack.back();
		lastUndoParam.assign(paramKey);
		lastUndoTime = now;
	}

	bool PopUndo(std::vector<float>& out) {
		if (!undoStack.empty()) {
			out = std::move(undoStack.back());
			undoStack.pop_back();
			undo = undoStack.empty() ? std::vector<float>{} : undoStack.back();
			lastUndoParam.clear();
			return true;
		}
		if (!undo.empty()) {
			out = std::move(undo);
			undo.clear();
			lastUndoParam.clear();
			return true;
		}
		return false;
	}
};

template<class Get>
inline std::vector<float> OKLabSnapshot(Get&& get) {
	std::vector<float> values;
	values.reserve(std::size(OKLab::Parameters));
	for (const auto& p : OKLab::Parameters) {
		values.push_back(get(p.name, p.value));
	}
	return values;
}

template<class Get>
inline bool OKLabIsSectionModified(int sectionIdx, Get&& get, bool hasLut = false) {
	if (sectionIdx < 0 || sectionIdx >= int(std::size(OKLab::Sections))) return false;
	if (sectionIdx == 13 && hasLut) return true;
	const std::string_view group = OKLab::Sections[sectionIdx];
	for (const auto& p : OKLab::Parameters) {
		if (p.group != group) continue;
		const float cur = OKLab::Normalize(p, get(p.name, p.value));
		if (std::abs(cur - p.value) > 1e-4f) return true;
	}
	return false;
}

// Render the actual Oklab a/b plane. The cached mesh is independent of DPI,
// and pointer/keyboard numeric controls share the same hue/chroma values.
inline bool DrawOKLabWheel(float& hue, float& chroma, bool& activated) {
	const float scale = ImGui::GetFontSize() / 18.f;
	const float availX = ImGui::GetContentRegionAvail().x;
	const float diameter = std::min(180.f * scale, availX);
	const float radius = diameter * .5f;
	if (availX > diameter) {
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availX - diameter) * 0.5f);
	}
	const auto origin = ImGui::GetCursorScreenPos();
	ImGui::InvisibleButton("##oklabWheel", { diameter, diameter });
	auto* draw = ImGui::GetWindowDrawList();
	struct Vertex { ImVec2 pos; ImU32 color; };
	static const auto vertices = []() {
		std::vector<Vertex> result;
		auto vertex = [](int ring, int sector) {
			const float angle = sector * 6.283185307f / 96, r = ring / 12.f;
			const float x = r * std::cos(angle), y = r * std::sin(angle);
			const auto c = OKLab::PreviewColor(.1f * x, .1f * y);
			return Vertex{ { x, -y }, ImGui::ColorConvertFloat4ToU32({ c[0], c[1], c[2], 1 }) };
		};
		for (int r = 0; r < 12; ++r) {
			for (int s = 0; s < 96; ++s) {
				auto a = vertex(r, s), b = vertex(r + 1, s), c = vertex(r + 1, s + 1), d = vertex(r, s + 1);
				result.insert(result.end(), { a, b, c, a, c, d });
			}
		}
		return result;
	}();
	const auto uv = ImGui::GetFontTexUvWhitePixel();
	draw->PrimReserve(int(vertices.size()), int(vertices.size()));
	for (const auto& v : vertices) {
		draw->PrimWriteIdx(ImDrawIdx(draw->_VtxCurrentIdx));
		draw->PrimWriteVtx({ origin.x + radius * (1 + v.pos.x), origin.y + radius * (1 + v.pos.y) }, uv, v.color);
	}
	const ImVec2 center{ origin.x + radius, origin.y + radius };
	const float borderStroke = std::max(1.f, scale);
	draw->AddCircle(center, radius, IM_COL32(255, 255, 255, 58), 64, borderStroke);
	const float cross = 5.f * scale;
	draw->AddLine({ center.x - cross, center.y }, { center.x + cross, center.y }, IM_COL32(255, 255, 255, 110), borderStroke);
	draw->AddLine({ center.x, center.y - cross }, { center.x, center.y + cross }, IM_COL32(255, 255, 255, 110), borderStroke);
	const float angle = hue * .01745329252f, length = std::clamp(chroma / .1f, 0.f, 1.f) * radius;
	const ImVec2 marker{ center.x + length * std::cos(angle), center.y - length * std::sin(angle) };
	if (length > 2.f * scale) {
		draw->AddLine(center, marker, IM_COL32(255, 255, 255, 195), std::max(1.f, 1.5f * scale));
	}
	const float thumbR = std::max(4.f, 5.f * scale);
	draw->AddCircle(marker, thumbR, IM_COL32(0, 0, 0, 255), 16, std::max(2.f, 3.f * scale));
	draw->AddCircle(marker, thumbR, IM_COL32(255, 255, 255, 255), 16, borderStroke);

	const auto mouse = ImGui::GetIO().MousePos;
	const float distFromCenter = std::hypot(mouse.x - center.x, mouse.y - center.y);
	if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
		distFromCenter <= radius + 4.f * scale) {
		const bool changed = hue != 0.f || chroma != 0.f;
		activated = changed;
		hue = 0.f;
		chroma = 0.f;
		ImGui::ClearActiveID();
		return changed;
	}
	if (ImGui::IsItemActivated()) {
		if (distFromCenter > radius + 4.f * scale) {
			ImGui::ClearActiveID();
			return false;
		}
		activated = true;
	}
	if (!ImGui::IsItemActive()) return false;
	auto value = OKLab::WheelValue((mouse.x - center.x) / radius, -(mouse.y - center.y) / radius, hue);
	const bool changed = value[0] != hue || value[1] != chroma;
	hue = value[0];
	chroma = value[1];
	return changed;
}

// All writes go through the caller's existing parameter mailbox / save path.
// These editor selections are session state and never shader parameters.
template<class Get, class Set, class Label, class BeginSection>
bool DrawOKLabEditor(
	OKLabEditorState& state,
	Get&& get,
	Set&& set,
	Label&& label,
	BeginSection&& beginSection,
	bool compact = false,
	bool hasLut = false
) {
	bool ui = false;
	const float scale = ImGui::GetFontSize() / 18.f;
	const auto& style = ImGui::GetStyle();

	struct CategorySpec {
		const wchar_t* labelKey;
		uint8_t count;
		std::array<int, 4> sections;
		constexpr std::span<const int> Span() const noexcept {
			return { sections.data(), count };
		}
	};
	static constexpr std::array<CategorySpec, 4> kCategories{{
		{ L"OKLabUI_Cat_Tone",   3, { 0, 1, 8, -1 } },
		{ L"OKLabUI_Cat_Color",  4, { 2, 3, 4, 6 } },
		{ L"OKLabUI_Cat_Local",  3, { 5, 7, 9, -1 } },
		{ L"OKLabUI_Cat_Output", 4, { 10, 11, 12, 13 } },
	}};
	static constexpr std::array<ImU32, 8> kMixerColors{{
		IM_COL32(224,  82,  82, 255),
		IM_COL32(232, 140,  56, 255),
		IM_COL32(223, 196,  61, 255),
		IM_COL32( 82, 184, 100, 255),
		IM_COL32( 59, 182, 196, 255),
		IM_COL32( 75, 130, 230, 255),
		IM_COL32(155, 100, 224, 255),
		IM_COL32(223,  89, 168, 255)
	}};

	auto sectionName = [&](int idx) -> const std::string& {
		const std::string_view raw = OKLab::Sections[idx];
		return label(L"EffectParam_OKLabImageAdjustment_Group_" + std::wstring(raw.begin(), raw.end()));
	};
	auto snapshot = [&]() { return OKLabSnapshot(get); };
	auto apply = [&](const std::vector<float>& values) {
		if (values.size() != std::size(OKLab::Parameters)) return;
		for (size_t i = 0; i < values.size(); ++i) {
			set(OKLab::Parameters[i].name, values[i]);
		}
	};

	auto combo = [&](const char* title, const char* idSuffix, int& index, int count, auto text) {
		ImGui::TextUnformatted(title);
		ImGui::SetNextItemWidth(-1.f);
		const std::string controlId = std::string("##") + idSuffix;
		if (ImGui::BeginCombo(controlId.c_str(), text(index).c_str())) {
			for (int i = 0; i < count; ++i) {
				if (ImGui::Selectable(text(i).c_str(), i == index)) {
					index = i;
					state.resetAllConfirmPending = false;
					ui = true;
				}
			}
			ImGui::EndCombo();
		}
	};

	auto selectSection = [&](int targetIdx) {
		if (state.section != targetIdx) {
			state.section = targetIdx;
			state.drag = -1;
			state.picking = false;
			state.pickArmed = false;
			state.resetAllConfirmPending = false;
			ui = true;
		}
	};

	if (compact) {
		// Find category containing active section
		int activeCat = 0;
		for (int c = 0; c < int(kCategories.size()); ++c) {
			for (int s : kCategories[c].Span()) {
				if (s == state.section) activeCat = c;
			}
		}
		const float availW = ImGui::GetContentRegionAvail().x;
		// Category pills row
		float x = 0.f;
		for (int c = 0; c < int(kCategories.size()); ++c) {
			const std::string& catLabel = label(kCategories[c].labelKey);
			const float btnW = ImGui::CalcTextSize(catLabel.c_str()).x + style.FramePadding.x * 2;
			if (c > 0 && x + style.ItemSpacing.x + btnW <= availW) {
				ImGui::SameLine();
				x += style.ItemSpacing.x + btnW;
			} else {
				x = btnW;
			}
			const bool active = c == activeCat;
			if (active) {
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.90f));
			}
			if (ImGui::Button((catLabel + "##cat_" + std::to_string(c)).c_str())) {
				if (!active) selectSection(kCategories[c].sections[0]);
			}
			if (active) ImGui::PopStyleColor();
		}
		// Section pills row for active category
		x = 0.f;
		for (int s : kCategories[activeCat].Span()) {
			const bool dirty = OKLabIsSectionModified(s, get, hasLut);
			const std::string pill = (dirty ? "\xE2\x97\x8F " : "") + sectionName(s);
			const float btnW = ImGui::CalcTextSize(pill.c_str()).x + style.FramePadding.x * 2;
			if (x > 0.f && x + style.ItemSpacing.x + btnW <= availW) {
				ImGui::SameLine();
				x += style.ItemSpacing.x + btnW;
			} else {
				x = btnW;
			}
			const bool active = s == state.section;
			if (active) {
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.72f));
			}
			if (ImGui::Button((pill + "##sec_" + std::to_string(s)).c_str())) {
				selectSection(s);
			}
			if (active) ImGui::PopStyleColor();
		}
		ImGui::Spacing();
	} else {
		// Left navigation rail: 4 grouped categories with dirty indicator dot
		for (int c = 0; c < int(kCategories.size()); ++c) {
			if (c > 0) ImGui::Spacing();
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextUnformatted(label(kCategories[c].labelKey).c_str());
			ImGui::PopStyleColor();
			for (int s : kCategories[c].Span()) {
				const bool dirty = OKLabIsSectionModified(s, get, hasLut);
				const std::string rowLabel = (dirty ? "\xE2\x97\x8F " : "  ") + sectionName(s) + "##sec_" + std::to_string(s);
				if (ImGui::Selectable(rowLabel.c_str(), s == state.section)) {
					selectSection(s);
				}
			}
		}
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
	}

	// Undo + A/B compare + Preset + Resets
	const float available = ImGui::GetContentRegionAvail().x;
	const float half = std::max(1.f, (available - style.ItemSpacing.x) * .5f);
	const int undoCount = !state.undoStack.empty() ? int(state.undoStack.size()) : (state.undo.empty() ? 0 : 1);
	const std::string undoText = undoCount > 0
		? label(L"OKLabUI_UndoShort") + " (" + std::to_string(undoCount) + ")"
		: label(L"OKLabUI_UndoShort");
	const std::string storeAText = label(L"OKLab_StoreA");
	const std::string swapABText = label(L"OKLab_SwapAB");
	const std::string resetGroupText = label(L"OKLab_ResetGroup");
	const std::string resetAllText = state.resetAllConfirmPending
		? label(L"OKLab_ResetAllConfirm/Text") : label(L"OKLab_ResetAll");

	if (compact) {
		// Compact action bar so sliders appear immediately without scrolling a full screen.
		float rowX = 0.f;
		auto nextRowBtn = [&](const std::string& text, const char* idSuffix, bool disabled, bool danger = false) {
			const float w = ImGui::CalcTextSize(text.c_str()).x + style.FramePadding.x * 2.f;
			if (rowX > 0.f && rowX + style.ItemSpacing.x + w <= available) {
				ImGui::SameLine();
				rowX += style.ItemSpacing.x + w;
			} else {
				rowX = w;
			}
			ImGui::BeginDisabled(disabled);
			if (danger) {
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.18f, 0.16f, 0.92f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.84f, 0.24f, 0.22f, 1.00f));
			}
			const bool clicked = ImGui::Button((text + idSuffix).c_str());
			if (danger) ImGui::PopStyleColor(2);
			ImGui::EndDisabled();
			return clicked;
		};
		if (nextRowBtn(undoText, "##okUndo", !state.CanUndo())) {
			std::vector<float> restored;
			if (state.PopUndo(restored)) {
				state.resetAllConfirmPending = false;
				apply(restored);
				ui = true;
			}
		}
		if (nextRowBtn(storeAText, "##okStoreA", false)) {
			state.a = snapshot();
			state.viewingA = false;
			state.resetAllConfirmPending = false;
			ui = true;
		}
		if (nextRowBtn(swapABText, "##okSwapAB", state.a.empty())) {
			auto current = snapshot();
			if (!state.a.empty()) {
				state.PushUndo(current);
				apply(state.a);
				state.a = std::move(current);
				state.viewingA = !state.viewingA;
				state.resetAllConfirmPending = false;
				ui = true;
			}
		}
		if (nextRowBtn(resetGroupText, "##okResetGrp", false)) {
			state.PushUndo(snapshot());
			state.resetAllConfirmPending = false;
			OKLab::Defaults(set, OKLab::Sections[state.section]);
			ui = true;
		}
		if (nextRowBtn(resetAllText, "##okResetAll", false, state.resetAllConfirmPending)) {
			if (!state.resetAllConfirmPending) {
				state.resetAllConfirmPending = true;
				ui = true;
			} else {
				state.PushUndo(snapshot());
				state.resetAllConfirmPending = false;
				OKLab::Defaults(set);
				ui = true;
			}
		}
		if (!state.a.empty()) {
			const std::string& slotStatus = label(state.viewingA ? L"OKLab_ActiveSlot_ViewingA" : L"OKLab_ActiveSlot_ViewingB");
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("%s", slotStatus.c_str());
			ImGui::PopStyleColor();
		}
		if (ImGui::CollapsingHeader((label(L"OKLab_Preset") + "##okPresetFold").c_str())) {
			ImGui::SetNextItemWidth(-1.f);
			if (ImGui::BeginCombo("##oklabPreset", label(L"OKLab_Preset_" + std::to_wstring(state.preset)).c_str())) {
				for (int i = 0; i < 6; ++i) {
					if (ImGui::Selectable(label(L"OKLab_Preset_" + std::to_wstring(i)).c_str(), i == state.preset)) {
						state.preset = i;
						state.resetAllConfirmPending = false;
						ui = true;
					}
				}
				ImGui::EndCombo();
			}
			if (ParameterButton((label(L"OKLab_ApplyPreset") + "##okApplyPreset").c_str(), ImGui::GetContentRegionAvail().x)) {
				state.PushUndo(snapshot());
				state.resetAllConfirmPending = false;
				OKLab::Preset(state.preset, set);
				ui = true;
			}
		}
	} else {
		// Preset selector + Apply
		combo(label(L"OKLab_Preset").c_str(), "oklabPreset", state.preset, 6,
			[&](int i) { return label(L"OKLab_Preset_" + std::to_wstring(i)); });
		if (ParameterButton((label(L"OKLab_ApplyPreset") + "##okApplyPreset").c_str(), ImGui::GetContentRegionAvail().x)) {
			state.PushUndo(snapshot());
			state.resetAllConfirmPending = false;
			OKLab::Preset(state.preset, set);
			ui = true;
		}

		ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();

		const float pairMin = std::max({
			ImGui::CalcTextSize(storeAText.c_str()).x,
			ImGui::CalcTextSize(swapABText.c_str()).x,
			ImGui::CalcTextSize(resetGroupText.c_str()).x,
			ImGui::CalcTextSize(resetAllText.c_str()).x
		}) + style.FramePadding.x * 2;
		const bool pairs = half >= pairMin;
		const float btnW = pairs ? half : available;

		ImGui::BeginDisabled(!state.CanUndo());
		if (ParameterButton((undoText + "##okUndo").c_str(), available)) {
			std::vector<float> restored;
			if (state.PopUndo(restored)) {
				state.resetAllConfirmPending = false;
				apply(restored);
				ui = true;
			}
		}
		ImGui::EndDisabled();

		if (ParameterButton((storeAText + "##okStoreA").c_str(), btnW)) {
			state.a = snapshot();
			state.viewingA = false;
			state.resetAllConfirmPending = false;
			ui = true;
		}
		if (pairs) ImGui::SameLine();
		ImGui::BeginDisabled(state.a.empty());
		if (ParameterButton((swapABText + "##okSwapAB").c_str(), btnW)) {
			auto current = snapshot();
			if (!state.a.empty()) {
				state.PushUndo(current);
				apply(state.a);
				state.a = std::move(current);
				state.viewingA = !state.viewingA;
				state.resetAllConfirmPending = false;
				ui = true;
			}
		}
		ImGui::EndDisabled();

		const std::string& slotStatus = state.a.empty()
			? label(L"OKLab_ActiveSlot_None")
			: label(state.viewingA ? L"OKLab_ActiveSlot_ViewingA" : L"OKLab_ActiveSlot_ViewingB");
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", slotStatus.c_str());
		ImGui::PopStyleColor();

		if (ParameterButton((resetGroupText + "##okResetGrp").c_str(), btnW)) {
			state.PushUndo(snapshot());
			state.resetAllConfirmPending = false;
			OKLab::Defaults(set, OKLab::Sections[state.section]);
			ui = true;
		}
		if (pairs) ImGui::SameLine();
		if (state.resetAllConfirmPending) {
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.18f, 0.16f, 0.92f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.84f, 0.24f, 0.22f, 1.00f));
		}
		if (ParameterButton((resetAllText + "##okResetAll").c_str(), btnW)) {
			if (!state.resetAllConfirmPending) {
				state.resetAllConfirmPending = true;
				ui = true;
			} else {
				state.PushUndo(snapshot());
				state.resetAllConfirmPending = false;
				OKLab::Defaults(set);
				ui = true;
			}
		}
		if (state.resetAllConfirmPending) {
			ImGui::PopStyleColor(2);
		}
	}

	// Switch to section content area (right column when wide, new row when narrow)
	beginSection();

	// Inline tool cards per section
	if (state.section == 3) {
		ImGui::TextUnformatted(label(L"OKLabUI_ColorRange/Text").c_str());
		const float swatchW = ImGui::GetContentRegionAvail().x;
		float lineX = 0.f;
		for (int c = 0; c < 8; ++c) {
			const std::string& cName = label(L"OKLab_Color_" + std::to_wstring(c));
			const std::string prefix = "mix" + std::to_string(c);
			bool cDirty = false;
			for (const auto& p : OKLab::Parameters) {
				if (p.group == "Mixer" && p.name.starts_with(prefix) &&
					std::abs(OKLab::Normalize(p, get(p.name, p.value)) - p.value) > 1e-4f) {
					cDirty = true;
					break;
				}
			}
			const float pillW = 14.f * scale + style.ItemInnerSpacing.x + ImGui::CalcTextSize(cName.c_str()).x +
				style.FramePadding.x * 2 + (cDirty ? 10.f * scale : 0.f);
			if (c > 0 && lineX + style.ItemSpacing.x + pillW <= swatchW) {
				ImGui::SameLine();
				lineX += style.ItemSpacing.x + pillW;
			} else {
				lineX = pillW;
			}
			const bool selected = state.color == c;
			if (selected) {
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.78f));
			}
			const std::string btnId = "##swatch_" + std::to_string(c);
			const ImVec2 btnPos = ImGui::GetCursorScreenPos();
			if (ImGui::Button(btnId.c_str(), { pillW, ImGui::GetFrameHeight() })) {
				state.color = c;
				ui = true;
			}
			if (selected) ImGui::PopStyleColor();
			auto* draw = ImGui::GetWindowDrawList();
			const float dotR = 5.5f * scale;
			const ImVec2 dotCenter{ btnPos.x + style.FramePadding.x + dotR, btnPos.y + ImGui::GetFrameHeight() * .5f };
			draw->AddCircleFilled(dotCenter, dotR, kMixerColors[c], 16);
			draw->AddCircle(dotCenter, dotR, IM_COL32(255, 255, 255, 110), 16, std::max(1.f, scale));
			draw->AddText({ dotCenter.x + dotR + style.ItemInnerSpacing.x, btnPos.y + style.FramePadding.y },
				ImGui::GetColorU32(ImGuiCol_Text), cName.c_str());
			if (cDirty) {
				draw->AddCircleFilled({ btnPos.x + pillW - style.FramePadding.x * .6f, btnPos.y + ImGui::GetFrameHeight() * .5f },
					2.5f * scale, IM_COL32(76, 194, 255, 255), 10);
			}
		}
		ImGui::Spacing();
	}

	if (state.section == 5) {
		ImGui::TextUnformatted(label(L"OKLab_Slot").c_str());
		for (int i = 0; i < 2; ++i) {
			if (i > 0) ImGui::SameLine();
			const bool selected = state.slot == i;
			if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.85f));
			const std::string slotLabel = i ? "B##okSlotB" : "A##okSlotA";
			if (ImGui::Button(slotLabel.c_str(), { 44.f * scale, 0.f })) {
				state.slot = i;
				ui = true;
			}
			if (selected) ImGui::PopStyleColor();
		}
		ImGui::Spacing();
	}

	if (state.section == 4) {
		ImGui::TextUnformatted(label(L"OKLab_Wheel").c_str());
		for (int i = 0; i < 3; ++i) {
			if (i > 0) ImGui::SameLine();
			const bool selected = state.wheel == i;
			if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.85f));
			if (ImGui::Button((label(L"OKLab_Wheel_" + std::to_wstring(i)) + "##okWheel_" + std::to_string(i)).c_str())) {
				state.wheel = i;
				ui = true;
			}
			if (selected) ImGui::PopStyleColor();
		}
		const std::string prefix = "wheel" + std::to_string(state.wheel);
		float hue = get(prefix + "Hue", 0.f), chroma = get(prefix + "Chroma", 0.f);
		bool activated = false;
		const bool changed = DrawOKLabWheel(hue, chroma, activated);
		if (activated) state.PushUndo(snapshot(), prefix + "_wheel");
		if (changed) {
			set(prefix + "Hue", hue);
			set(prefix + "Chroma", chroma);
			ui = true;
		}
		ImGui::TextDisabled("%.1f\xC2\xB0  |  C %.3f", hue, chroma);
		ImGui::TextWrapped("%s", label(L"OKLab_WheelHelp").c_str());
	}

	if (state.section == 8) {
		const int prevCurve = state.curve;
		combo(label(L"OKLab_Curve").c_str(), "oklabCurve", state.curve, 6,
			[&](int i) { return label(L"OKLab_Curve_" + std::to_wstring(i)); });
		if (state.curve != prevCurve) state.drag = -1;
		const auto origin = ImGui::GetCursorScreenPos();
		const ImVec2 size(std::min(420.f * scale, ImGui::GetContentRegionAvail().x), 160.f * scale);
		ImGui::InvisibleButton("##oklabCurve", size);
		auto* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(origin, { origin.x + size.x, origin.y + size.y }, IM_COL32(28, 31, 37, 255), 4.f * scale);
		for (int g = 1; g < 4; ++g) {
			const float t = g * .25f;
			const ImU32 gridCol = IM_COL32(255, 255, 255, g == 2 ? 36 : 18);
			draw->AddLine({ origin.x + size.x * t, origin.y }, { origin.x + size.x * t, origin.y + size.y }, gridCol);
			draw->AddLine({ origin.x, origin.y + size.y * t }, { origin.x + size.x, origin.y + size.y * t }, gridCol);
		}
		if (state.curve == 0) {
			draw->AddLine({ origin.x, origin.y + size.y }, { origin.x + size.x, origin.y }, IM_COL32(255, 255, 255, 48), std::max(1.f, scale));
		} else {
			draw->AddLine({ origin.x, origin.y + size.y * .5f }, { origin.x + size.x, origin.y + size.y * .5f }, IM_COL32(255, 255, 255, 62), std::max(1.f, scale));
		}
		if (state.curve >= 1 && state.curve <= 3) {
			const float barH = std::max(4.f, 5.f * scale);
			for (int b = 0; b < 32; ++b) {
				const float x0 = origin.x + size.x * (b / 32.f);
				const float x1 = origin.x + size.x * ((b + 1) / 32.f);
				const float angle = ((b + 0.5f) / 32.f) * 6.283185307f;
				const auto rgb = OKLab::PreviewColor(0.1f * std::cos(angle), 0.1f * std::sin(angle));
				draw->AddRectFilled({ x0, origin.y + size.y - barH }, { x1, origin.y + size.y },
					ImGui::ColorConvertFloat4ToU32({ rgb[0], rgb[1], rgb[2], 0.85f }));
			}
		}
		const std::string prefix = "curve" + std::to_string(state.curve);
		std::array<float, 8> xs{}, ys{};
		std::array<ImVec2, 8> points{};
		for (int k = 0; k < 8; ++k) {
			xs[k] = k == 0 ? 0.f : k == 7 ? 1.f
				: std::clamp(get(prefix + "x" + std::to_string(k), k / 7.f), xs[k - 1] + .001f, 1.f - (7 - k) * .001f);
			ys[k] = get(prefix + "y" + std::to_string(k), state.curve == 0 ? k / 7.f : 0.f);
			if (state.curve == 0) ys[k] = k == 0 ? 0.f : k == 7 ? 1.f : std::clamp(ys[k], ys[k - 1], 1.f);
			if (state.curve >= 1 && state.curve <= 3 && k == 7) ys[k] = ys[0];
			points[k] = {
				origin.x + xs[k] * size.x,
				origin.y + (1.f - (state.curve == 0 ? ys[k] : (ys[k] + 1.f) * .5f)) * size.y
			};
			if (k) draw->AddLine(points[k - 1], points[k], IM_COL32(76, 194, 255, 255), std::max(1.5f, 2.f * scale));
		}
		int hoverK = -1;
		if (ImGui::IsItemHovered() && state.drag < 0) {
			const auto mouse = ImGui::GetIO().MousePos;
			float best = std::numeric_limits<float>::max();
			for (int k = 0; k < 8; ++k) {
				if (state.curve == 0 && (k == 0 || k == 7)) continue;
				const float dx = mouse.x - points[k].x, dy = mouse.y - points[k].y;
				const float d2 = dx * dx + dy * dy;
				if (d2 < best) { best = d2; hoverK = k; }
			}
		}
		for (int k = 0; k < 8; ++k) {
			const bool locked = state.curve == 0 && (k == 0 || k == 7);
			const bool activeNode = state.drag == k;
			const bool hoveredNode = !activeNode && hoverK == k;
			const float nodeR = std::max(3.5f, (activeNode ? 5.5f : hoveredNode ? 4.8f : 4.2f) * scale);
			draw->AddCircleFilled(points[k], nodeR,
				locked ? IM_COL32(160, 175, 195, 210) : (activeNode ? IM_COL32(255, 255, 255, 255) : IM_COL32(180, 226, 255, 255)));
			if (activeNode || hoveredNode) {
				draw->AddCircle(points[k], nodeR + 2.f * scale,
					activeNode ? IM_COL32(76, 194, 255, 255) : IM_COL32(76, 194, 255, 150), 16, std::max(1.f, 1.5f * scale));
			}
		}
		if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hoverK >= 0) {
			const int k = hoverK;
			state.PushUndo(snapshot(), prefix + "_nodeReset" + std::to_string(k));
			const float defX = k / 7.f;
			const float defY = state.curve == 0 ? k / 7.f : 0.f;
			set(prefix + "x" + std::to_string(k), defX);
			set(prefix + "y" + std::to_string(k), defY);
			if (state.curve >= 1 && state.curve <= 3 && (k == 0 || k == 7)) {
				set(prefix + "y0", defY);
				set(prefix + "y7", defY);
			}
			state.drag = -1;
			ImGui::ClearActiveID();
			ui = true;
		} else if (ImGui::IsItemActivated()) {
			const auto mouse = ImGui::GetIO().MousePos;
			float best = std::numeric_limits<float>::max();
			int bestK = -1;
			for (int k = 0; k < 8; ++k) {
				if (state.curve == 0 && (k == 0 || k == 7)) continue;
				const float dx = mouse.x - points[k].x, dy = mouse.y - points[k].y;
				const float d2 = dx * dx + dy * dy;
				if (d2 < best) { best = d2; bestK = k; }
			}
			if (bestK >= 0) {
				state.PushUndo(snapshot(), prefix + "_node" + std::to_string(bestK));
				state.drag = bestK;
			} else {
				state.drag = -1;
			}
		}
		if (ImGui::IsItemActive() && state.drag >= 0) {
			const int k = state.drag;
			const auto mouse = ImGui::GetIO().MousePos;
			float x = std::clamp((mouse.x - origin.x) / size.x, 0.f, 1.f);
			float y = std::clamp(1.f - (mouse.y - origin.y) / size.y, 0.f, 1.f);
			if (state.curve != 0) y = y * 2.f - 1.f;
			x = k == 0 ? 0.f : k == 7 ? 1.f : std::clamp(x, xs[k - 1] + .001f, xs[k + 1] - .001f);
			if (state.curve == 0) y = k == 0 ? 0.f : k == 7 ? 1.f : std::clamp(y, ys[k - 1], ys[k + 1]);
			set(prefix + "Enabled", 1.f);
			set(prefix + "x" + std::to_string(k), x);
			set(prefix + "y" + std::to_string(k), y);
			if (state.curve >= 1 && state.curve <= 3 && (k == 0 || k == 7)) {
				set(prefix + "y0", y);
				set(prefix + "y7", y);
			}
			ui = true;
		}
		if (ImGui::IsItemDeactivated()) state.drag = -1;
		ImGui::TextWrapped("%s", label(L"OKLab_CurveHelp").c_str());

		if (ParameterButton((label(L"Overlay_OKLab_ResetCurve") + "##okResetCurve").c_str(), ImGui::GetContentRegionAvail().x)) {
			state.PushUndo(snapshot());
			for (const auto& p : OKLab::Parameters) {
				if (p.name.starts_with(prefix)) set(p.name, p.value);
			}
			ui = true;
		}
		ParameterCheckbox((label(L"Overlay_OKLab_ShowRawCoords") + "##okRawCurve").c_str(), &state.showRawCurveCoords);
	}

	if (state.section == 13) {
		ImGui::TextWrapped("%s", label(L"OKLab_LutRestart").c_str());
	}
	return ui;
}

}
