#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "OverlayColor.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>
using namespace Magpie;
struct Window {
	const Window& Options() const { return *this; }
	bool IsHdrCompatibilityEnabled() const { return true; }
	static Window& Get() { static Window window; return window; }
};
using ScalingWindow = Window;
struct Cursor {
	bool NeedRedraw() const { return false; }
	bool IsBackgroundDependent() const { return false; }
	bool HasOriginalRefreshPending() const { return false; }
	bool IsMinimumRefreshDue() const { return false; }
	bool HasVisibilityTransition() const { return false; }
	void AcknowledgeUnchangedOriginal() {}
};
struct Overlay {
	bool NeedRedraw(int) const { return false; }
	bool HasUrgentInput() const { return false; }
};
struct OverlayClock {
	bool IsDue(std::chrono::steady_clock::time_point, bool) const { return true; }
	void ContentPresented(std::chrono::steady_clock::time_point) {}
};
struct Timer { int FPS() const { return 60; } };
struct Reference { void OnPresented() {} };
enum class FrameGenerationEffectKind { None, FSR3, XeSSX2, XeSSMultiFrame };
struct EffectDescStub { std::string name; };
static FrameGenerationEffectKind ClassifyFrameGenerationEffect(const std::string&) { return FrameGenerationEffectKind::None; }
struct EffectsProfilerStub { void SetExternalEffectTiming(uint32_t, float, uint32_t, bool) {} };
struct PresentationRateStub { bool Profiling() const { return false; } void RecordIntervals(int) {} };
struct PresenterStub {
	float LastFrameGenGpuMilliseconds() const { return 0.0f; }
	uint32_t LastFrameGenSubFrames() const { return 1; }
	bool IsFrameGenTimingEstimated() const { return false; }
	int TakePresentationIntervals() { return 0; }
};
struct Renderer {
	std::unique_ptr<int> _frontendPresentedBaseTexture=std::make_unique<int>(), _frontendBaseTexture=std::make_unique<int>();
	HdrFrameMetadata _frontendFrameMetadata, _frontendPresentedFrameMetadata;
	float _overlayMonitorSdrWhiteNits=203, visibleScale=203.f/80;
	bool _frontendPresentedBaseValid=false, _frontendBaseIsPresented=false, _isPassThroughActive=false;
	std::atomic<uint32_t> _frontendPinnedSlot{ std::numeric_limits<uint32_t>::max() };
	Cursor _cursorDrawer; Overlay _overlayDrawer; OverlayClock _overlayPresentationClock;
	Timer _stepTimer; Reference _passThroughFrames;
	PresenterStub* _presenter = nullptr;
	std::vector<EffectDescStub*> _activeEffectDescs;
	EffectsProfilerStub _effectsProfiler;
	PresentationRateStub _presentationRate;
	unsigned overlayDraws=0;
	uint64_t _overlayActionRevision=0, _presentedOverlayActionRevision=0;
	bool overlayAvailable=true;
	bool _HasProxyFrameGenerator() const { return false; }
	bool _HasPendingOverlayAction() const { return _overlayActionRevision!=_presentedOverlayActionRevision; }
	bool _FrontendOverlayRender(bool, bool = false) {
		if (!overlayAvailable) return false;
		++overlayDraws;
		visibleScale=ResolveOverlayWhiteScale(true,DXGI_FORMAT_R16G16B16A16_FLOAT,_frontendPresentedFrameMetadata,_overlayMonitorSdrWhiteNits);
		_presentedOverlayActionRevision=_overlayActionRevision;
		return true;
	}
	void Submit(bool submitted, bool stableBaseOnly=false, bool uiInIndependentLayer=true) {
		const bool directContent = false;
		const bool contentFrame = !stableBaseOnly;
		const bool hasCursorDrawer = false;
#include "OverlaySubmitProduction.inc"
	}
};
int main() {
	Renderer renderer;
	renderer._frontendPresentedFrameMetadata.overlayReferenceWhiteNits=203;
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=280;
	*renderer._frontendBaseTexture=17;
	renderer.Submit(false); // Failed submission leaves the last visible UI/scene intact.
	assert(renderer.overlayDraws==0 && renderer.visibleScale==203.f/80);
	assert(!renderer._frontendBaseIsPresented && *renderer._frontendPresentedBaseTexture==0);
	renderer.Submit(true);
	assert(renderer.overlayDraws==1 && renderer.visibleScale==3.5f);
	assert(renderer._frontendBaseIsPresented && *renderer._frontendPresentedBaseTexture==17);
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=160;
	*renderer._frontendBaseTexture=41;
	renderer._frontendBaseIsPresented=false;
	renderer.Submit(true,true); // Stable replay must not consume a newer pending white point.
	assert(renderer.overlayDraws==1 && renderer.visibleScale==3.5f);
	assert(!renderer._frontendBaseIsPresented && *renderer._frontendPresentedBaseTexture==17);
	renderer.Submit(true);
	assert(renderer.overlayDraws==2 && renderer.visibleScale==2);
	assert(*renderer._frontendPresentedBaseTexture==41);
	renderer.Submit(true); // Same white point needs no independent UI update.
	assert(renderer.overlayDraws==2);
	assert(*renderer._frontendPresentedBaseTexture==41);
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=203; // Applied reset.
	renderer.Submit(true);
	assert(renderer.overlayDraws==3 && renderer.visibleScale==203.f/80);
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=500;
	renderer.Submit(true);
	assert(renderer.overlayDraws==4 && renderer.visibleScale==3.75f);
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=4000;
	renderer.Submit(true);
	assert(renderer.overlayDraws==4); // Identical capped result, no pumping with scene peaks.
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=160;
	renderer._frontendBaseIsPresented=false;
	*renderer._frontendBaseTexture=73;
	renderer.Submit(false,false,false); // Failed single-swapchain/native-UI submit keeps previous presented metadata.
	assert(renderer.overlayDraws==4 && !renderer._HasPendingOverlayAction());
	assert(renderer._frontendPresentedFrameMetadata.overlayReferenceWhiteNits==4000);
	assert(!renderer._frontendBaseIsPresented && *renderer._frontendPresentedBaseTexture==41);
	renderer.Submit(true,false,false); // Main-surface / native-UI path already drew UI with that frame.
	assert(renderer.overlayDraws==4 && !renderer._HasPendingOverlayAction());
	assert(renderer._frontendPresentedFrameMetadata.overlayReferenceWhiteNits==160);
	assert(renderer._frontendBaseIsPresented && *renderer._frontendPresentedBaseTexture==73);
	renderer._frontendFrameMetadata.overlayReferenceWhiteNits=240;
	renderer.overlayAvailable=false;
	renderer.Submit(true);
	assert(renderer.overlayDraws==4 && renderer._HasPendingOverlayAction());
	renderer.overlayAvailable=true;
	renderer.Submit(true); // Same scene metadata, retry retained after independent target failure.
	assert(renderer.overlayDraws==5 && renderer.visibleScale==3 && !renderer._HasPendingOverlayAction());
	std::cout << "PASS submitted color snapshots: failed submit, stable replay, live edit/reset, same/capped white and main-surface/native-UI path\n";
}
