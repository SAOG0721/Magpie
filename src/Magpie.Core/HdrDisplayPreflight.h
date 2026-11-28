#pragma once
#include "HdrDisplayStatus.h"
#include "ScalingOptions.h"
#include "Win32Helper.h"
#include "Logger.h"
#include "StrHelper.h"

namespace Magpie {

inline ScalingError CheckHdrComponentSourcePrerequisites(
	HMONITOR source, const ScalingOptions& options, std::string* outContext = nullptr
) noexcept {
	const auto& plan = options.hdrComponents;
	auto setCtx = [&](std::string msg) {
		if (outContext && outContext->empty()) *outContext = std::move(msg);
	};
	switch (plan.error) {
	case HdrComponentError::ExpectedHdr: setCtx("HDR component expects HDR input"); return ScalingError::HdrComponentExpectedHdr;
	case HdrComponentError::ExpectedSdr: setCtx("HDR component expects SDR input"); return ScalingError::HdrComponentExpectedSdr;
	case HdrComponentError::MissingPair: setCtx("Unpaired HDR conversion component"); return ScalingError::HdrComponentMissingPair;
	case HdrComponentError::InvalidParameters: setCtx("Invalid HDR conversion parameters"); return ScalingError::HdrComponentInvalidParameters;
	default: break;
	}
	for (const auto& stage : plan.stages) {
		if (stage.kind != HdrComponentKind::RtxVideoHdr) continue;
		const auto directory = Win32Helper::GetExePath().parent_path();
#ifdef MP_ENABLE_NVIDIA_VFX
		constexpr const wchar_t* required[] = { L"nvngxruntime.dll", L"NVCVImage.dll",
			L"NVVideoEffects.dll", L"nvngx_truehdr.dll", L"nvVFXTrueHDR.dll" };
#else
		constexpr const wchar_t* required[] = { L"Magpie.RtxVideo.dll", L"nvngx_truehdr.dll" };
#endif
		for (const auto* component : required) {
			if (Win32Helper::FileExists((directory / component).c_str())) continue;
			const std::string name = StrHelper::UTF16ToUTF8(component);
			Logger::Get().Error("HDR component missing: " + name);
			setCtx("Missing DLL: " + name);
			return ScalingError::RtxHdrUnavailable;
		}
		break;
	}
	if (plan.captureHdr) {
		if (options.captureMethod != CaptureMethod::GraphicsCapture) {
			setCtx("HDR capture requires Graphics Capture");
			return ScalingError::HdrCaptureMethodRequired;
		}
		if (!IsHdrMonitorActive(source)) {
			setCtx("Source monitor HDR is not enabled");
			return ScalingError::HdrCaptureRequired;
		}
	}
	return ScalingError::NoError;
}

inline ScalingError CheckMonitorHdrComponentPrerequisites(
	HMONITOR source, HMONITOR output, const ScalingOptions& options, std::string* outContext = nullptr
) noexcept {
	const auto& plan = options.hdrComponents;
	if (!plan.enabled) return ScalingError::NoError;
	if (const auto error = CheckHdrComponentSourcePrerequisites(source, options, outContext); error != ScalingError::NoError)
		return error;
	if (plan.outputHdr && !IsHdrMonitorActive(output)) {
		if (outContext && outContext->empty()) *outContext = "Output monitor HDR is not enabled";
		return ScalingError::HdrDisplayRequired;
	}
	return ScalingError::NoError;
}

inline ScalingError CheckHdrComponentPrerequisites(
	HWND source, const ScalingOptions& options, std::string* outContext = nullptr
) noexcept {
	const auto& plan = options.hdrComponents;
	if (!plan.enabled) return ScalingError::NoError;
	const HMONITOR sourceMonitor = MonitorFromWindow(source, MONITOR_DEFAULTTONEAREST);
	if (const auto error = CheckHdrComponentSourcePrerequisites(sourceMonitor, options, outContext); error != ScalingError::NoError)
		return error;
	if (!plan.outputHdr) return ScalingError::NoError;
	if (options.IsWindowedMode() || options.multiMonitorUsage == MultiMonitorUsage::Closest) {
		if (!IsHdrMonitorActive(sourceMonitor)) {
			if (outContext && outContext->empty()) *outContext = "Target monitor HDR is not enabled";
			return ScalingError::HdrDisplayRequired;
		}
		return ScalingError::NoError;
	}
	RECT sourceRect{};
	if (!GetWindowRect(source, &sourceRect)) return ScalingError::DisplayLayoutFailed;
	bool checked = false;
	for (const auto& monitor : Win32Helper::GetDisplayMonitors()) {
		bool selected = options.multiMonitorUsage == MultiMonitorUsage::All;
		if (options.multiMonitorUsage == MultiMonitorUsage::Specific)
			selected = _wcsicmp(monitor.deviceId.c_str(), options.preferredMonitorId.c_str()) == 0;
		if (options.multiMonitorUsage == MultiMonitorUsage::Intersected)
			selected = Win32Helper::IsRectOverlap(monitor.rect, sourceRect);
		if (!selected) continue;
		checked = true;
		if (!IsHdrMonitorActive(monitor.handle)) {
			if (outContext && outContext->empty()) *outContext = "Selected output monitor HDR is not enabled";
			return ScalingError::HdrDisplayRequired;
		}
	}
	return checked ? ScalingError::NoError : ScalingError::DisplayLayoutFailed;
}

}
