#pragma once
#include "PresenterBase.h"
#include "ScalingOptions.h"
#include <memory>
#include <string>

namespace Magpie {

enum class XeSSFGVariant : uint8_t {
	X2,
	MultiFrame
};

// XeSS-FG is exposed as an effect, but Intel's API generates frames inside a
// D3D12 proxy swap chain. This presenter owns the UI-thread D3D11 handoff and
// shared IndependentOverlayLayer, delegating D3D12/XeLL/XeFG to XeSSFGWorker.
class XeSSFGPresenter final : public PresenterBase {
public:
	struct Impl;

	explicit XeSSFGPresenter(
		XeSSFGVariant variant = XeSSFGVariant::X2,
		uint32_t requestedMultiplier = 2,
		bool useExternalMotion = false
	);
	~XeSSFGPresenter() noexcept override;

	bool PrepareFrame() noexcept override;

	bool BeginFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept override;

	bool BeginIdleFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept override;

	bool EndFrame(bool waitForGpu = false) noexcept override;
	void SetProfilerEnabled(bool enabled) noexcept override;
	PresentationIntervals TakePresentationIntervals() noexcept override;
	float LastFrameGenGpuMilliseconds() const noexcept override;
	uint32_t LastFrameGenSubFrames() const noexcept override;
	bool IsFrameGenTimingEstimated() const noexcept override { return true; }
	bool SetBaseFrameRateLimit(double baseFPS) noexcept override;
	bool HasFatalError() const noexcept override;
	const PresenterFailure* GetFailure() const noexcept override;
	bool WaitForFrameCapacity(DWORD timeout) noexcept override;
	bool WasFrameCapacityBusy() const noexcept override;
	void SetSourceTiming(uint64_t frameId, uint64_t sequence, uint64_t generation, int64_t timestamp100ns) noexcept override;
	void SetFrameGuidance(
		ID3D11Texture2D* motion,
		FrameGuidanceFrameId frameId,
		bool requiresHistoryReset,
		const RECT& destinationRect
	) noexcept override;
	bool HasIndependentOverlay() const noexcept override;
	bool BeginOverlayFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept override;
	void PrepareOverlayDirtyClear(
		std::span<const RECT> currentRects,
		bool forceFull
	) noexcept override;
	bool EndOverlayFrame() noexcept override;
	void SetOverlayContentVisible(bool visible) noexcept override;
	void SyncOverlayWindow() noexcept override;

	bool UsesFrameLatencyWaitableObject() const noexcept override {
		return false;
	}

	bool OnResize() noexcept override;
	void BeginShutdown() noexcept override;
	void StopWorker() noexcept override;

	ScalingError InitializationError() const noexcept {
		return _initializationError;
	}
	const std::string& InitializationContext() const noexcept {
		return _initializationContext;
	}

protected:
	bool _Initialize(HWND hwndAttach) noexcept override;
	// Intel XeSS-FG Developer Guide 1.3 requires SyncInterval = 0 because
	// libxess_fg.dll forwards SyncInterval to NativePresent on every subframe.
	UINT _PresentSyncInterval(UINT) const noexcept override { return 0u; }
	void _OnOutputEnvironmentChanged() noexcept override;

private:
	bool _BeginFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset,
		bool idle
	) noexcept;
	bool _CheckFrameCapacity() noexcept;
	void _ConsumeWorkerFeedback() noexcept;
	static HRESULT _CompleteWorkerPresent(
		void* context,
		IDXGISwapChain4* swapChain,
		const AsyncVRRPresentPlan& plan,
		bool& outRejectedPresentFlags
	) noexcept;

	// Only used under MP_ENABLE_XESS_FRAME_GENERATION; [[maybe_unused]] keeps disabled-SDK builds warning-free.
	[[maybe_unused]] std::unique_ptr<Impl> _impl;
	[[maybe_unused]] XeSSFGVariant _variant = XeSSFGVariant::X2;
	[[maybe_unused]] uint32_t _requestedMultiplier = 2;
	[[maybe_unused]] bool _useExternalMotion = false;
	ScalingError _initializationError = ScalingError::ScalingFailedGeneral;
	std::string _initializationContext;
};

}
