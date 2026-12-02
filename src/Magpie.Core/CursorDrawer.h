#pragma once
#include "CursorRefreshPolicy.h"
#include <parallel_hashmap/phmap.h>

namespace Magpie {

class DeviceResources;

class CursorDrawer {
public:
	CursorDrawer() noexcept = default;
	CursorDrawer(const CursorDrawer&) = delete;
	CursorDrawer(CursorDrawer&&) = delete;

	bool Initialize(DeviceResources& deviceResources) noexcept;
	void Disable() noexcept {
		_refreshPolicy.Disable();
		_isBackgroundDependent = false;
		_drawSucceeded = false;
		_lastDrawRenderedCursor = false;
		_hasPublishedCursorState = false;
		_publishedCursorState = {};
		_pendingCursorState = {};
	}
	bool IsEnabled() const noexcept { return _refreshPolicy.IsEnabled(); }
	void SetDisplayRate(double value) noexcept { _refreshPolicy.SetDisplayRate(value); }
	void SetSharedSwapChainFrameGen(bool sharedFg) noexcept { _refreshPolicy.SetSharedSwapChainFrameGen(sharedFg); }
	void SetIndependentOverlay(bool value) noexcept;
	void ResetVisual() noexcept {
		_refreshPolicy.ResetVisual();
		_hasPublishedCursorState = false;
		_publishedCursorState = {};
		_pendingCursorState = {};
	}
	std::chrono::nanoseconds PollInterval() const noexcept;
	std::optional<std::chrono::nanoseconds> TimeUntilRedraw(std::chrono::steady_clock::time_point now) const noexcept;
	void ObserveContent(CursorContentIdentity identity, bool generated) noexcept {
		_refreshPolicy.ObserveContent(identity, generated);
	}
	void OnContentPresented(CursorContentIdentity identity, bool generated) noexcept;
	void OnPresent(bool success, bool independentLayer = false) noexcept;
	bool IsMinimumRefreshDue() noexcept;
	bool HasVisibilityTransition() noexcept;
	bool HasOriginalRefreshPending() noexcept { return _refreshPolicy.HasNewOriginal() && NeedRedraw(); }

	// sceneTexture is the destination-sized scene underneath an independent or native UI surface.
	void Draw(ID3D11Texture2D* backBuffer, POINT drawOffset,
		ID3D11Texture2D* sceneTexture = nullptr, float hdrWhiteScale = 0.0f) noexcept;
	// Record that no software cursor needed to draw on this frame so OnPresent(true)
	// still commits hidden/off-viewport cursor state without leaving Transition() stuck.
	void SkipDraw() noexcept;

	bool HasVisibleCursor() const noexcept;
	std::optional<RECT> CalcCurrentRect(POINT drawOffset) const noexcept;

	bool IsBackgroundDependent() const noexcept { return _isBackgroundDependent; }
	bool HasRenderedCursor() const noexcept { return _lastDrawRenderedCursor; }

	void IsCursorVisible(bool value) noexcept {
		_isCursorVisible = value;
	}

	bool IsCursorVisible() const noexcept {
		return _isCursorVisible;
	}

	bool NeedRedraw() noexcept;

private:
	CursorVisualState _SampleVisualState() const noexcept;
	CursorVisualState _SampleCursorState() noexcept;
	bool _Draw(ID3D11Texture2D* backBuffer, POINT drawOffset, ID3D11Texture2D* sceneTexture, float hdrWhiteScale) noexcept;
	CursorRefreshPolicy _refreshPolicy;
	CursorVisualState _pendingCursorState{};
	CursorVisualState _publishedCursorState{};
	bool _hasPublishedCursorState = false;
	bool _drawSucceeded = false;
	bool _lastDrawRenderedCursor = false;

	enum class _CursorType {
		// 彩色光标：RGB 已预乘 A，A 为标准覆盖率（0 透明，1 不透明），支持双线性插值。
		// FinalColor = CursorColor + ScreenColor * (1 - CursorColor.a)
		// FinalAlpha = CursorColor.a + ScreenAlpha * (1 - CursorColor.a)
		// 纹理格式: DXGI_FORMAT_R8G8B8A8_UNORM
		Color = 0,
		// 彩色掩码光标，此时 A 通道可能为 0 或 255
		// 为 0 时表示 RGB 通道取代屏幕颜色，为 255 时表示 RGB 通道和屏幕颜色进行异或操作
		// 纹理格式: DXGI_FORMAT_R8G8B8A8_UNORM
		MaskedColor,
		// 单色光标，此时 R 通道为 AND 掩码，G 通道为 XOR 掩码，其他通道不使用
		// RG 通道的值只能是 0 或 255
		// 纹理格式: DXGI_FORMAT_R8G8_UNORM
		Monochrome
	};

	struct _CursorInfo {
		POINT hotSpot{};
		SIZE size{};
		winrt::com_ptr<ID3D11ShaderResourceView> textureSrv = nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> hdrTextureSrv = nullptr;
		float hdrTextureWhiteScale = 0.0f;
		// Unpremultiplied RGBA8 sRGB pixels for building an FP16 linear scRGB SRV in HDR.
		std::vector<uint8_t> colorSrgbPixels;
		_CursorType type = _CursorType::Color;
	};

	_CursorInfo* _ResolveCursor(HCURSOR hCursor) noexcept;
	ID3D11ShaderResourceView* _GetColorCursorSrv(_CursorInfo& cursorInfo, float hdrWhiteScale) noexcept;

	bool _SetPremultipliedAlphaBlend() noexcept;

	DeviceResources* _deviceResources = nullptr;

	phmap::flat_hash_map<HCURSOR, _CursorInfo> _cursorInfos;

	winrt::com_ptr<ID3D11VertexShader> _simpleVS;
	winrt::com_ptr<ID3D11InputLayout> _simpleIL;
	winrt::com_ptr<ID3D11Buffer> _vtxBuffer;
	winrt::com_ptr<ID3D11PixelShader> _simplePS;
	winrt::com_ptr<ID3D11BlendState> premultipliedAlphaBlendBlendState;
	winrt::com_ptr<ID3D11PixelShader> _maskedCursorPS;
	winrt::com_ptr<ID3D11PixelShader> _monochromeCursorPS;

	// 用于渲染彩色掩码光标和单色光标的临时纹理
	winrt::com_ptr<ID3D11Texture2D> _tempCursorTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> _tempCursorTextureRtv;
	SIZE _tempCursorTextureSize{};
	DXGI_FORMAT _tempCursorTextureFormat = DXGI_FORMAT_UNKNOWN;
	winrt::com_ptr<ID3D11Texture2D> _tempSceneTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> _tempSceneSrv;
	SIZE _tempSceneTextureSize{};
	DXGI_FORMAT _tempSceneTextureFormat = DXGI_FORMAT_UNKNOWN;
	bool _isBackgroundDependent = false;

	// 这两个成员用于检查自动隐藏光标
	HCURSOR _lastRawCursorHandle = NULL;
	std::chrono::steady_clock::time_point _lastCursorActiveTime;
	// Input activity is sampled even when its visual snapshot is held back.
	POINT _lastRawCursorPos{ std::numeric_limits<LONG>::max(), std::numeric_limits<LONG>::max() };

	bool _isCursorVisible = true;
};

}
