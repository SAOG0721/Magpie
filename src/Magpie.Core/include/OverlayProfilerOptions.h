#pragma once
#include <algorithm>
#include <cmath>

namespace Magpie {

struct OverlayProfilerOptions {
	bool windowCollapsed = false;
	bool timingsExpanded = true;
	bool graphsExpanded = false;
	bool developerExpanded = true;
	bool debugExpanded = true;
	bool showPasses = false;
	bool compactHud = false;
	bool compactShowGpu = true;
	bool showGpuHeadroomHints = true;
	bool clickThrough = false;
	float opacity = 0.90f;
};

template<class Writer>
void WriteOverlayProfilerOptions(Writer& writer, const OverlayProfilerOptions& options) {
	writer.StartObject();
	writer.Key("windowCollapsed"); writer.Bool(options.windowCollapsed);
	writer.Key("timingsExpanded"); writer.Bool(options.timingsExpanded);
	writer.Key("graphsExpanded"); writer.Bool(options.graphsExpanded);
	writer.Key("developerExpanded"); writer.Bool(options.developerExpanded);
	writer.Key("debugExpanded"); writer.Bool(options.debugExpanded);
	writer.Key("showPasses"); writer.Bool(options.showPasses);
	writer.Key("compactHud"); writer.Bool(options.compactHud);
	writer.Key("compactShowGpu"); writer.Bool(options.compactShowGpu);
	writer.Key("showGpuHeadroomHints"); writer.Bool(options.showGpuHeadroomHints);
	writer.Key("opacity"); writer.Double(std::clamp(double(options.opacity), 0.35, 1.0));
	writer.EndObject();
}

template<class Object>
void ReadOverlayProfilerOptions(const Object& object, OverlayProfilerOptions& options) {
	auto read = [&](const char* name, bool& value) {
		const auto it = object.FindMember(name);
		if (it != object.MemberEnd() && it->value.IsBool()) value = it->value.GetBool();
	};
	read("windowCollapsed", options.windowCollapsed);
	read("timingsExpanded", options.timingsExpanded);
	read("graphsExpanded", options.graphsExpanded);
	read("developerExpanded", options.developerExpanded);
	read("debugExpanded", options.debugExpanded);
	read("showPasses", options.showPasses);
	read("compactHud", options.compactHud);
	read("compactShowGpu", options.compactShowGpu);
	read("showGpuHeadroomHints", options.showGpuHeadroomHints);
	const auto op = object.FindMember("opacity");
	if (op != object.MemberEnd() && op->value.IsNumber()) {
		const float val = float(op->value.GetDouble());
		if (std::isfinite(val)) options.opacity = std::clamp(val, 0.35f, 1.0f);
	}
}

}
