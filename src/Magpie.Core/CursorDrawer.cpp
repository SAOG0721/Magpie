#include "pch.h"
#include "CursorDrawer.h"
#include "CursorManager.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "FrameTrace.h"
#include "Logger.h"
#include "Renderer.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "shaders/MaskedCursorPS.h"
#include "shaders/MonochromeCursorPS.h"
#include "shaders/SimplePS.h"
#include "shaders/SimpleVS.h"
#include "Win32Helper.h"
#include <DirectXMath.h>
#include <DirectXPackedVector.h>

using namespace DirectX;

namespace Magpie {

static float DecodeSrgbCursorChannel(float value) noexcept {
	return value <= 0.04045f ? value / 12.92f : std::pow(std::max((value + 0.055f) / 1.055f, 0.0f), 2.4f);
}

struct VertexPositionTexture {
	VertexPositionTexture() = default;

	VertexPositionTexture(const VertexPositionTexture&) = default;
	VertexPositionTexture& operator=(const VertexPositionTexture&) = default;

	VertexPositionTexture(VertexPositionTexture&&) = default;
	VertexPositionTexture& operator=(VertexPositionTexture&&) = default;

	VertexPositionTexture(XMFLOAT2 const& iposition, XMFLOAT2 const& itextureCoordinate) noexcept
		: position(iposition), textureCoordinate(itextureCoordinate) {
	}

	VertexPositionTexture(FXMVECTOR iposition, FXMVECTOR itextureCoordinate) noexcept {
		XMStoreFloat2(&this->position, iposition);
		XMStoreFloat2(&this->textureCoordinate, itextureCoordinate);
	}

	XMFLOAT2 position;
	XMFLOAT2 textureCoordinate;

	static constexpr D3D11_INPUT_ELEMENT_DESC InputElements[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD",    0, DXGI_FORMAT_R32G32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
};

bool CursorDrawer::Initialize(DeviceResources& deviceResources) noexcept {
	_deviceResources = &deviceResources;
	_refreshPolicy.Configure(ScalingWindow::Get().Options().cursorRefresh, 60.0);
	_lastCursorActiveTime = std::chrono::steady_clock::now();

	ID3D11Device* d3dDevice = deviceResources.GetD3DDevice();

	HRESULT hr = d3dDevice->CreateVertexShader(
		SimpleVS, std::size(SimpleVS), nullptr, _simpleVS.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("创建顶点着色器失败", hr);
		return false;
	}

	hr = d3dDevice->CreateInputLayout(
		VertexPositionTexture::InputElements,
		(UINT)std::size(VertexPositionTexture::InputElements),
		SimpleVS,
		std::size(SimpleVS),
		_simpleIL.put()
	);
	if (FAILED(hr)) {
		Logger::Get().ComError("创建输入布局失败", hr);
		return false;
	}

	D3D11_BUFFER_DESC bd{};
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.ByteWidth = sizeof(VertexPositionTexture) * 4;
	bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

	hr = d3dDevice->CreateBuffer(&bd, nullptr, _vtxBuffer.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("创建顶点缓冲区失败", hr);
		return false;
	}

	return true;
}

void CursorDrawer::Draw(ID3D11Texture2D* backBuffer, POINT drawOffset,
	ID3D11Texture2D* sceneTexture, float hdrWhiteScale) noexcept {
	_lastDrawRenderedCursor = false;
	if (!_refreshPolicy.IsEnabled() || !_deviceResources) {
		_drawSucceeded = false;
		_isBackgroundDependent = false;
		return;
	}
	_drawSucceeded = _Draw(backBuffer, drawOffset, sceneTexture, hdrWhiteScale);
}

void CursorDrawer::SkipDraw() noexcept {
	_lastDrawRenderedCursor = false;
	_isBackgroundDependent = false;
	if (!_refreshPolicy.IsEnabled()) {
		_drawSucceeded = false;
		return;
	}
	_pendingCursorState = _refreshPolicy.Prepare(_SampleCursorState(), std::chrono::steady_clock::now());
	_drawSucceeded = true;
}

bool CursorDrawer::HasVisibleCursor() const noexcept {
	if (!_refreshPolicy.IsEnabled() || !_isCursorVisible) {
		return false;
	}
	return CalcCurrentRect(POINT{ 0, 0 }).has_value();
}

bool CursorDrawer::_Draw(ID3D11Texture2D* backBuffer, POINT drawOffset,
	ID3D11Texture2D* sceneTexture, float hdrWhiteScale) noexcept {
	_isBackgroundDependent = false;
	_lastDrawRenderedCursor = false;
	if (!backBuffer) {
		return false;
	}
	const ScalingWindow& scalingWindow = ScalingWindow::Get();
	const auto state = _refreshPolicy.Prepare(_SampleCursorState(), std::chrono::steady_clock::now());
	_pendingCursorState = state;
	const HCURSOR cursorHandle = reinterpret_cast<HCURSOR>(state.handle);
	const POINT cursorPos{ state.x, state.y };

	if (!cursorHandle) {
		return true;
	}

	_CursorInfo* cursorInfo = _ResolveCursor(cursorHandle);
	if (!cursorInfo) {
		return false;
	}

	const ScalingOptions& options = scalingWindow.Options();

	float cursorScaling = options.cursorScaling;
	if (scalingWindow.Renderer().VirtualCursorPos().has_value()) {
		// 3D interactive overlay uses a crisp 1x native-DPI soft cursor
		cursorScaling = 1.0f;
	} else if (cursorScaling < FLOAT_EPSILON<float>) {
		// 光标缩放和源窗口相同
		const Renderer& renderer = scalingWindow.Renderer();
		const SIZE srcSize = Win32Helper::GetSizeOfRect(renderer.SrcRect());
		const SIZE destSize = Win32Helper::GetSizeOfRect(renderer.DestRect());
		cursorScaling = (((float)destSize.cx / srcSize.cx) + ((float)destSize.cy / srcSize.cy)) / 2;
	}

	const SIZE cursorSize{
		lroundf(cursorInfo->size.cx * cursorScaling),
		lroundf(cursorInfo->size.cy * cursorScaling)
	};
	RECT cursorRect{
		.left = lroundf(cursorPos.x - cursorInfo->hotSpot.x * cursorScaling),
		.top = lroundf(cursorPos.y - cursorInfo->hotSpot.y * cursorScaling),
		.right = cursorRect.left + cursorSize.cx,
		.bottom = cursorRect.top + cursorSize.cy
	};

	RECT viewportRect;
	{
		const RECT& rendererRect = scalingWindow.RendererRect();
		const RECT& destRect = scalingWindow.Renderer().DestRect();

		viewportRect = {
			destRect.left - rendererRect.left,
			destRect.top - rendererRect.top,
			destRect.right - rendererRect.left,
			destRect.bottom - rendererRect.top
		};
	}

	if (cursorRect.left >= viewportRect.right ||
		cursorRect.top >= viewportRect.bottom ||
		cursorRect.right <= viewportRect.left ||
		cursorRect.bottom <= viewportRect.top
	) {
		return true;
	}

	const SIZE viewportSize = Win32Helper::GetSizeOfRect(viewportRect);
	float left = (cursorRect.left - viewportRect.left) / (float)viewportSize.cx * 2 - 1.0f;
	float top = 1.0f - (cursorRect.top - viewportRect.top) / (float)viewportSize.cy * 2;
	float right = left + cursorSize.cx / (float)viewportSize.cx * 2;
	float bottom = top - cursorSize.cy / (float)viewportSize.cy * 2;

	ID3D11DeviceContext* d3dDC = _deviceResources->GetD3DDC();
	d3dDC->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	d3dDC->IASetInputLayout(_simpleIL.get());
	d3dDC->VSSetShader(_simpleVS.get(), nullptr, 0);

	// 配置顶点缓冲区
	{
		const VertexPositionTexture data[] = {
			{ XMFLOAT2(left, top), XMFLOAT2(0.0f, 0.0f) },
			{ XMFLOAT2(right, top), XMFLOAT2(1.0f, 0.0f) },
			{ XMFLOAT2(left, bottom), XMFLOAT2(0.0f, 1.0f) },
			{ XMFLOAT2(right, bottom), XMFLOAT2(1.0f, 1.0f) }
		};

		D3D11_MAPPED_SUBRESOURCE ms;
		HRESULT hr = d3dDC->Map(_vtxBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
		if (FAILED(hr)) {
			Logger::Get().ComError("Map 失败", hr);
			return false;
		}

		std::memcpy(ms.pData, data, sizeof(data));
		d3dDC->Unmap(_vtxBuffer.get(), 0);

		ID3D11Buffer* vtxBuffer = _vtxBuffer.get();
		UINT stride = sizeof(VertexPositionTexture);
		UINT offset = 0;
		d3dDC->IASetVertexBuffers(0, 1, &vtxBuffer, &stride, &offset);
	}

	// 配置渲染视口
	{
		D3D11_VIEWPORT vp{
			float(viewportRect.left + drawOffset.x),
			float(viewportRect.top + drawOffset.y),
			float(viewportSize.cx),
			float(viewportSize.cy),
			0.0f,
			1.0f
		};
		d3dDC->RSSetViewports(1, &vp);
		d3dDC->RSSetState(nullptr);
	}

	D3D11_TEXTURE2D_DESC backBufferDesc{};
	backBuffer->GetDesc(&backBufferDesc);

	if (cursorInfo->type == _CursorType::Color) {
		// 配置像素着色器
		if (!_simplePS) {
			HRESULT hr = _deviceResources->GetD3DDevice()->CreatePixelShader(
				SimplePS, sizeof(SimplePS), nullptr, _simplePS.put());
			if (FAILED(hr)) {
				Logger::Get().ComError("创建像素着色器失败", hr);
				return false;
			}
		}

		d3dDC->PSSetShader(_simplePS.get(), nullptr, 0);
		d3dDC->PSSetConstantBuffers(0, 0, nullptr);
		const float effectiveHdrScale =
			(backBufferDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && hdrWhiteScale > 0.0f)
				? hdrWhiteScale : 0.0f;
		ID3D11ShaderResourceView* cursorSrv = _GetColorCursorSrv(*cursorInfo, effectiveHdrScale);
		d3dDC->PSSetShaderResources(0, 1, &cursorSrv);

		const bool useBilinear = options.cursorInterpolationMode == CursorInterpolationMode::Bilinear &&
			std::abs(options.cursorScaling - 1.0f) > 1e-3;
		ID3D11SamplerState* cursorSampler = _deviceResources->GetSampler(
			useBilinear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT,
			D3D11_TEXTURE_ADDRESS_CLAMP
		);
		d3dDC->PSSetSamplers(0, 1, &cursorSampler);

		// 预乘 alpha
		if (!_SetPremultipliedAlphaBlend()) {
			return false;
		}
	} else {
		_isBackgroundDependent = true;
		// These shaders resolve the final cursor pixel themselves; never inherit
		// the color cursor or Overlay blend state.
		d3dDC->OMSetBlendState(nullptr, nullptr, 0xffffffff);
		if (_tempCursorTextureSize != cursorSize ||
			_tempCursorTextureFormat != backBufferDesc.Format ||
			!_tempCursorTextureRtv) {
			_tempCursorTexture = nullptr;
			_tempCursorTextureRtv = nullptr;
			_tempCursorTextureSize = {};
			_tempCursorTextureFormat = DXGI_FORMAT_UNKNOWN;

			ID3D11Device* d3dDevice = _deviceResources->GetD3DDevice();

			// Match backBuffer format (e.g. R16G16B16A16_FLOAT in HDR, R8G8B8A8_UNORM in SDR)
			// so CopySubresourceRegion never silently fails due to format mismatch.
			_tempCursorTexture = DirectXHelper::CreateTexture2D(
				d3dDevice,
				backBufferDesc.Format,
				cursorSize.cx,
				cursorSize.cy,
				D3D11_BIND_SHADER_RESOURCE
			);
			if (!_tempCursorTexture) {
				Logger::Get().Error("创建光标纹理失败");
				return false;
			}

			HRESULT hr = d3dDevice->CreateShaderResourceView(
				_tempCursorTexture.get(), nullptr, _tempCursorTextureRtv.put());
			if (FAILED(hr)) {
				Logger::Get().ComError("CreateShaderResourceView 失败", hr);
				_tempCursorTexture = nullptr;
				return false;
			}

			_tempCursorTextureSize = cursorSize;
			_tempCursorTextureFormat = backBufferDesc.Format;
		}
		D3D11_TEXTURE2D_DESC sceneDesc{};
		if (sceneTexture) {
			sceneTexture->GetDesc(&sceneDesc);
			if (_tempSceneTextureSize != cursorSize ||
				_tempSceneTextureFormat != sceneDesc.Format ||
				!_tempSceneSrv) {
				_tempSceneTexture = nullptr;
				_tempSceneSrv = nullptr;
				_tempSceneTextureSize = {};
				_tempSceneTextureFormat = DXGI_FORMAT_UNKNOWN;

				// Match sceneTexture format (e.g. R10G10B10A2_UNORM for XeSS-FG HDR,
				// R16G16B16A16_FLOAT for FSR3/regular HDR, R8G8B8A8_UNORM for SDR).
				_tempSceneTexture = DirectXHelper::CreateTexture2D(
					_deviceResources->GetD3DDevice(), sceneDesc.Format,
					cursorSize.cx, cursorSize.cy, D3D11_BIND_SHADER_RESOURCE);
				if (!_tempSceneTexture) {
					return false;
				}
				HRESULT hr = _deviceResources->GetD3DDevice()->CreateShaderResourceView(
					_tempSceneTexture.get(), nullptr, _tempSceneSrv.put());
				if (FAILED(hr)) {
					Logger::Get().ComError("Create cursor scene SRV failed", hr);
					_tempSceneTexture = nullptr;
					return false;
				}
				_tempSceneTextureSize = cursorSize;
				_tempSceneTextureFormat = sceneDesc.Format;
			}
		}

		{
			const LONG srcLeft = std::max(cursorRect.left, viewportRect.left) + drawOffset.x;
			const LONG srcTop = std::max(cursorRect.top, viewportRect.top) + drawOffset.y;
			const LONG srcRight = std::min(cursorRect.right, viewportRect.right) + drawOffset.x;
			const LONG srcBottom = std::min(cursorRect.bottom, viewportRect.bottom) + drawOffset.y;
			UINT destLeft = UINT(std::max(0l, viewportRect.left - cursorRect.left));
			UINT destTop = UINT(std::max(0l, viewportRect.top - cursorRect.top));

			if (srcLeft >= 0 && srcTop >= 0 &&
				srcRight > srcLeft && srcBottom > srcTop &&
				UINT(srcRight) <= backBufferDesc.Width && UINT(srcBottom) <= backBufferDesc.Height) {
				D3D11_BOX srcBox{
					UINT(srcLeft),
					UINT(srcTop),
					0,
					UINT(srcRight),
					UINT(srcBottom),
					1
				};
				assert(LONG(destLeft + srcBox.right - srcBox.left) <= cursorSize.cx);
				assert(LONG(destTop + srcBox.bottom - srcBox.top) <= cursorSize.cy);
				d3dDC->CopySubresourceRegion(_tempCursorTexture.get(),
					0, destLeft, destTop, 0, backBuffer, 0, &srcBox);
			}
			if (sceneTexture) {
				// Unlike the DComp atlas, sceneTexture starts at the destination's
				// top-left. Preserve clipping and cursor-local offsets at all edges.
				const UINT sceneLeft = UINT(std::max(cursorRect.left, viewportRect.left) - viewportRect.left);
				const UINT sceneTop = UINT(std::max(cursorRect.top, viewportRect.top) - viewportRect.top);
				const UINT sceneRight = std::min<UINT>(
					UINT(std::min(cursorRect.right, viewportRect.right) - viewportRect.left),
					sceneDesc.Width);
				const UINT sceneBottom = std::min<UINT>(
					UINT(std::min(cursorRect.bottom, viewportRect.bottom) - viewportRect.top),
					sceneDesc.Height);
				if (sceneRight > sceneLeft && sceneBottom > sceneTop) {
					D3D11_BOX sceneBox{ sceneLeft, sceneTop, 0, sceneRight, sceneBottom, 1 };
					d3dDC->CopySubresourceRegion(_tempSceneTexture.get(),
						0, destLeft, destTop, 0, sceneTexture, 0, &sceneBox);
				}
			}
		}

		if (cursorInfo->type == _CursorType::MaskedColor) {
			if (!_maskedCursorPS) {
				HRESULT hr = _deviceResources->GetD3DDevice()->CreatePixelShader(
					MaskedCursorPS, sizeof(MaskedCursorPS), nullptr, _maskedCursorPS.put());
				if (FAILED(hr)) {
					Logger::Get().ComError("创建像素着色器失败", hr);
					return false;
				}
			}
			d3dDC->PSSetShader(_maskedCursorPS.get(), nullptr, 0);
		} else {
			if (!_monochromeCursorPS) {
				HRESULT hr = _deviceResources->GetD3DDevice()->CreatePixelShader(
					MonochromeCursorPS, sizeof(MonochromeCursorPS), nullptr, _monochromeCursorPS.put());
				if (FAILED(hr)) {
					Logger::Get().ComError("创建像素着色器失败", hr);
					return false;
				}
			}
			d3dDC->PSSetShader(_monochromeCursorPS.get(), nullptr, 0);
		}

		d3dDC->PSSetConstantBuffers(0, 0, nullptr);

		{
			ID3D11ShaderResourceView* srvs[3]{ _tempCursorTextureRtv.get(),
				cursorInfo->textureSrv.get(), sceneTexture ? _tempSceneSrv.get() : nullptr };
			d3dDC->PSSetShaderResources(0, 3, srvs);
		}
		
		{
			// 支持双线性插值的单色光标和彩色掩码光标会转换为彩色光标，这里只需要最近邻插值
			ID3D11SamplerState* t = _deviceResources->GetSampler(
				D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP);
			d3dDC->PSSetSamplers(0, 1, &t);
		}
	}

	_lastDrawRenderedCursor = true;
	d3dDC->Draw(4, 0);
	return true;
}

std::optional<RECT> CursorDrawer::CalcCurrentRect(POINT drawOffset) const noexcept {
	if (!_refreshPolicy.IsEnabled()) {
		return std::nullopt;
	}

	const ScalingWindow& scalingWindow = ScalingWindow::Get();
	const CursorManager* cursorManagerPtr = scalingWindow.TryGetCursorManager();
	if (!cursorManagerPtr || cursorManagerPtr->IsNativeHardwareCursorActive()) {
		return std::nullopt;
	}

	const CursorVisualState sampled = _SampleVisualState();
	const CursorVisualState state =
		(_hasPublishedCursorState && !_refreshPolicy.NeedsRedraw(sampled, std::chrono::steady_clock::now()))
			? _publishedCursorState
			: sampled;
	const HCURSOR cursorHandle = reinterpret_cast<HCURSOR>(state.handle);
	if (!cursorHandle) {
		return std::nullopt;
	}

	POINT hotSpot{};
	SIZE baseSize{};
	if (auto it = _cursorInfos.find(cursorHandle); it != _cursorInfos.end()) {
		hotSpot = it->second.hotSpot;
		baseSize = it->second.size;
	} else {
		ICONINFO iconInfo{};
		if (!GetIconInfo(cursorHandle, &iconInfo)) {
			return std::nullopt;
		}
		wil::unique_hbitmap hbmpColor(iconInfo.hbmColor);
		wil::unique_hbitmap hbmpMask(iconInfo.hbmMask);

		BITMAP bmp{};
		if (!GetObject(iconInfo.hbmMask, sizeof(bmp), &bmp)) {
			return std::nullopt;
		}
		hotSpot = { static_cast<LONG>(iconInfo.xHotspot), static_cast<LONG>(iconInfo.yHotspot) };
		baseSize = { bmp.bmWidth, iconInfo.hbmColor ? bmp.bmHeight : bmp.bmHeight / 2 };
	}

	const ScalingOptions& options = scalingWindow.Options();
	const Renderer& renderer = scalingWindow.Renderer();

	float cursorScaling = options.cursorScaling;
	if (renderer.VirtualCursorPos().has_value()) {
		cursorScaling = 1.0f;
	} else if (cursorScaling < FLOAT_EPSILON<float>) {
		const SIZE srcSize = Win32Helper::GetSizeOfRect(renderer.SrcRect());
		const SIZE destSize = Win32Helper::GetSizeOfRect(renderer.DestRect());
		if (srcSize.cx <= 0 || srcSize.cy <= 0) {
			return std::nullopt;
		}
		cursorScaling = (((float)destSize.cx / srcSize.cx) + ((float)destSize.cy / srcSize.cy)) / 2;
	}

	const SIZE cursorSize{
		lroundf(baseSize.cx * cursorScaling),
		lroundf(baseSize.cy * cursorScaling)
	};
	if (cursorSize.cx <= 0 || cursorSize.cy <= 0) {
		return std::nullopt;
	}

	const POINT cursorPos{ state.x, state.y };
	const LONG cursorLeft = lroundf(cursorPos.x - hotSpot.x * cursorScaling);
	const LONG cursorTop = lroundf(cursorPos.y - hotSpot.y * cursorScaling);
	const RECT cursorRect{
		cursorLeft,
		cursorTop,
		cursorLeft + cursorSize.cx,
		cursorTop + cursorSize.cy
	};

	const RECT& rendererRect = scalingWindow.RendererRect();
	const RECT& destRect = renderer.DestRect();
	const RECT viewportRect{
		destRect.left - rendererRect.left,
		destRect.top - rendererRect.top,
		destRect.right - rendererRect.left,
		destRect.bottom - rendererRect.top
	};

	if (cursorRect.left >= viewportRect.right ||
		cursorRect.top >= viewportRect.bottom ||
		cursorRect.right <= viewportRect.left ||
		cursorRect.bottom <= viewportRect.top) {
		return std::nullopt;
	}

	static constexpr LONG MARGIN = 2;
	const RECT clamped{
		std::max(cursorRect.left - MARGIN, viewportRect.left) + drawOffset.x,
		std::max(cursorRect.top - MARGIN, viewportRect.top) + drawOffset.y,
		std::min(cursorRect.right + MARGIN, viewportRect.right) + drawOffset.x,
		std::min(cursorRect.bottom + MARGIN, viewportRect.bottom) + drawOffset.y
	};
	if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
		return std::nullopt;
	}
	return clamped;
}

void CursorDrawer::SetIndependentOverlay(bool value) noexcept {
	_refreshPolicy.SetIndependentOverlay(value);
}

std::optional<std::chrono::nanoseconds> CursorDrawer::TimeUntilRedraw(
	std::chrono::steady_clock::time_point now) const noexcept {
	if (!_refreshPolicy.IsEnabled()) {
		return std::nullopt;
	}
	return _refreshPolicy.RemainingUntilDue(_SampleVisualState(), now);
}

std::chrono::nanoseconds CursorDrawer::PollInterval() const noexcept {
	if (!_refreshPolicy.IsEnabled()) {
		return std::chrono::nanoseconds::max();
	}
	if (const CursorManager* cm = ScalingWindow::Get().TryGetCursorManager();
		cm && cm->IsNativeHardwareCursorActive() && !_refreshPolicy.Changed(CursorVisualState{})) {
		return std::chrono::nanoseconds::max();
	}
	const auto now = std::chrono::steady_clock::now();
	const CursorVisualState state = _SampleVisualState();
	if (_refreshPolicy.NeedsRedraw(state, now)) {
		return std::chrono::nanoseconds::zero();
	}
	if (_refreshPolicy.Changed(state)) {
		return _refreshPolicy.PollInterval(now);
	}
	return std::min(
		_refreshPolicy.SmoothInterval(),
		std::chrono::nanoseconds(std::chrono::milliseconds(8))
	);
}

bool CursorDrawer::NeedRedraw() noexcept {
	if (!_refreshPolicy.IsEnabled()) return false;
	return _refreshPolicy.NeedsRedraw(_SampleCursorState(), std::chrono::steady_clock::now());
}

void CursorDrawer::OnPresent(bool success, bool independentLayer) noexcept {
	if (!_refreshPolicy.IsEnabled()) {
		_drawSucceeded = false;
		return;
	}
	const bool original = _refreshPolicy.HasNewOriginal();
	const bool presented = success && _drawSucceeded;
	if (_refreshPolicy.Presented(presented, std::chrono::steady_clock::now())) {
		// Count changed cursor states, not every cached redraw or input sample.
		FrameTrace::Mark(FrameTrace::Event::CursorPublish, original, independentLayer);
	}
	if (presented) {
		_publishedCursorState = _pendingCursorState;
		_hasPublishedCursorState = true;
	}
	// A successful surface commit after a cursor draw/resource failure may
	// have cleared the old cursor. Rebuild its visual snapshot on the next pass.
	if (success && !_drawSucceeded) {
		_refreshPolicy.ResetVisual();
		_hasPublishedCursorState = false;
		_publishedCursorState = {};
	}
	_drawSucceeded = false;
}

bool CursorDrawer::IsMinimumRefreshDue() noexcept {
	if (!_refreshPolicy.IsEnabled()) return false;
	return _refreshPolicy.MinimumDue(_SampleCursorState(), std::chrono::steady_clock::now());
}

bool CursorDrawer::HasVisibilityTransition() noexcept {
	if (!_refreshPolicy.IsEnabled()) return false;
	return _refreshPolicy.Transition(_SampleCursorState());
}

void CursorDrawer::OnContentPresented(CursorContentIdentity identity, bool generated) noexcept {
	if (!_refreshPolicy.IsEnabled()) return;
	_refreshPolicy.ObserveContent(identity, generated);
	_refreshPolicy.AcknowledgeUnchangedOriginal(_SampleCursorState());
}

CursorVisualState CursorDrawer::_SampleVisualState() const noexcept {
	using namespace std::chrono;

	const ScalingWindow& scalingWindow = ScalingWindow::Get();
	const ScalingOptions& options = scalingWindow.Options();

	const CursorManager* cursorManagerPtr = scalingWindow.TryGetCursorManager();
	if (!cursorManagerPtr || cursorManagerPtr->IsNativeHardwareCursorActive()) {
		return {};
	}
	const CursorManager& cursorManager = *cursorManagerPtr;
	const Renderer& renderer = scalingWindow.Renderer();
	HCURSOR cursorHandle = cursorManager.CursorHandle();
	if (renderer.IsOKLabColorPicking()) {
		cursorHandle = LoadCursor(nullptr, IDC_CROSS);
	} else if (cursorHandle && renderer.IsToolbarMoveCursor()) {
		cursorHandle = LoadCursor(nullptr, IDC_SIZEALL);
	}
	POINT cursorPos = cursorManager.CursorPos();
	// 转换为渲染矩形局部坐标
	const RECT& rendererRect = scalingWindow.RendererRect();
	cursorPos.x -= rendererRect.left;
	cursorPos.y -= rendererRect.top;

	const auto now = steady_clock::now();
	const bool captured = cursorManager.IsCursorCaptured();
	const bool toolbarMove = renderer.IsToolbarMoveCursor();
	const bool in3DInteractive = renderer.VirtualCursorPos().has_value();
	const bool active = _lastRawCursorPos != cursorPos ||
		(cursorHandle && _lastRawCursorHandle != cursorHandle) || !captured ||
		in3DInteractive || renderer.IsOKLabColorPicking() ||
		scalingWindow.IsResizingOrMoving() || scalingWindow.SrcTracker().IsMoving() || toolbarMove;

	if (options.autoHideCursorDelay.has_value() && !active) {
		const duration<float> hideDelay(*options.autoHideCursorDelay);
		if (now - _lastCursorActiveTime > hideDelay) {
			cursorHandle = NULL;
		}
	}

	// 截屏时暂时不渲染光标
	if (!_isCursorVisible) {
		cursorHandle = NULL;
	}

	const bool interactive = cursorManager.IsCursorOnOverlay() || cursorManager.IsCursorCapturedOnOverlay() ||
		toolbarMove || renderer.IsEditingParameters() || renderer.IsOKLabColorPicking() || in3DInteractive;
	return { reinterpret_cast<uintptr_t>(cursorHandle), cursorPos.x, cursorPos.y,
		captured, toolbarMove, !_isCursorVisible, interactive };
}

CursorVisualState CursorDrawer::_SampleCursorState() noexcept {
	using namespace std::chrono;

	const ScalingWindow& scalingWindow = ScalingWindow::Get();
	const ScalingOptions& options = scalingWindow.Options();

	const CursorManager* cursorManagerPtr = scalingWindow.TryGetCursorManager();
	if (!cursorManagerPtr || cursorManagerPtr->IsNativeHardwareCursorActive()) {
		return {};
	}
	const CursorManager& cursorManager = *cursorManagerPtr;
	const Renderer& renderer = scalingWindow.Renderer();
	HCURSOR cursorHandle = cursorManager.CursorHandle();
	if (renderer.IsOKLabColorPicking()) {
		cursorHandle = LoadCursor(nullptr, IDC_CROSS);
	} else if (cursorHandle && renderer.IsToolbarMoveCursor()) {
		cursorHandle = LoadCursor(nullptr, IDC_SIZEALL);
	}
	POINT cursorPos = cursorManager.CursorPos();
	// 转换为渲染矩形局部坐标
	const RECT& rendererRect = scalingWindow.RendererRect();
	cursorPos.x -= rendererRect.left;
	cursorPos.y -= rendererRect.top;

	const auto now = steady_clock::now();
	const bool captured = cursorManager.IsCursorCaptured();
	const bool toolbarMove = renderer.IsToolbarMoveCursor();
	const bool in3DInteractive = renderer.VirtualCursorPos().has_value();
	const bool active = _lastRawCursorPos != cursorPos ||
		(cursorHandle && _lastRawCursorHandle != cursorHandle) || !captured ||
		in3DInteractive || renderer.IsOKLabColorPicking() ||
		scalingWindow.IsResizingOrMoving() || scalingWindow.SrcTracker().IsMoving() || toolbarMove;
	if (active) _lastCursorActiveTime = now;
	_lastRawCursorPos = cursorPos;
	if (cursorHandle) _lastRawCursorHandle = cursorHandle;

	// Activity follows real input, not the last published cursor snapshot.
	if (options.autoHideCursorDelay.has_value()) {
		// 光标在叠加层上或拖动窗口时禁用自动隐藏。光标处于隐藏状态视为形状不变，考虑形状
		// 变化：箭头->隐藏->箭头，只要位置不变，自动隐藏功能应让光标始终隐藏；反之如果光
		// 标隐藏时移动了或显示时形状变化了应正常显示。
		if (!active) {
			const duration<float> hideDelay(*options.autoHideCursorDelay);
			if (now - _lastCursorActiveTime > hideDelay) {
				cursorHandle = NULL;
			}
		}
	}

	// 截屏时暂时不渲染光标
	if (!_isCursorVisible) {
		cursorHandle = NULL;
	}

	const bool interactive = cursorManager.IsCursorOnOverlay() || cursorManager.IsCursorCapturedOnOverlay() ||
		toolbarMove || renderer.IsEditingParameters() || renderer.IsOKLabColorPicking() || in3DInteractive;
	return { reinterpret_cast<uintptr_t>(cursorHandle), cursorPos.x, cursorPos.y,
		captured, toolbarMove, !_isCursorVisible, interactive };
}

CursorDrawer::_CursorInfo* CursorDrawer::_ResolveCursor(HCURSOR hCursor) noexcept {
	if (auto it = _cursorInfos.find(hCursor); it != _cursorInfos.end()) {
		return &it->second;
	}

	ICONINFO iconInfo{};
	if (!GetIconInfo(hCursor, &iconInfo)) {
		Logger::Get().Win32Error("GetIconInfo 失败");
		return nullptr;
	}

	wil::unique_hbitmap hbmpColor(iconInfo.hbmColor);
	wil::unique_hbitmap hbmpMask(iconInfo.hbmMask);

	BITMAP bmp{};
	if (!GetObject(iconInfo.hbmMask, sizeof(bmp), &bmp)) {
		Logger::Get().Win32Error("GetObject 失败");
		return nullptr;
	}

	// 获取位图数据
	BITMAPINFO bi{
		.bmiHeader{
			.biSize = sizeof(BITMAPINFOHEADER),
			.biWidth = bmp.bmWidth,
			.biHeight = -bmp.bmHeight,
			.biPlanes = 1,
			.biBitCount = 32,
			.biCompression = BI_RGB,
			.biSizeImage = DWORD(bmp.bmWidth * bmp.bmHeight * 4)
		}
	};

	std::unique_ptr<uint8_t[]> pixels(std::make_unique<uint8_t[]>(bi.bmiHeader.biSizeImage));
	wil::unique_hdc_window hdcScreen(wil::window_dc(GetDC(NULL)));
	if (GetDIBits(hdcScreen.get(), iconInfo.hbmColor ? iconInfo.hbmColor : iconInfo.hbmMask,
		0, bmp.bmHeight, pixels.get(), &bi, DIB_RGB_COLORS) != bmp.bmHeight
	) {
		Logger::Get().Win32Error("GetDIBits 失败");
		return nullptr;
	}

	_CursorInfo cursorInfo{
		.hotSpot = { (LONG)iconInfo.xHotspot, (LONG)iconInfo.yHotspot },
		// 单色光标的 hbmMask 高度为实际高度的两倍
		.size = { bmp.bmWidth, iconInfo.hbmColor ? bmp.bmHeight : bmp.bmHeight / 2 }
	};
	winrt::com_ptr<ID3D11Texture2D> cursorTexture;

	ID3D11Device* d3dDevice = _deviceResources->GetD3DDevice();

	if (iconInfo.hbmColor) {
		// 彩色光标或彩色掩码光标

		// 若颜色掩码有 A 通道，则是彩色光标，否则是彩色掩码光标
		bool hasAlpha = false;
		for (uint32_t i = 3; i < bi.bmiHeader.biSizeImage; i += 4) {
			if (pixels[i] != 0) {
				hasAlpha = true;
				break;
			}
		}

		if (hasAlpha) {
			// 彩色光标
			cursorInfo.type = _CursorType::Color;
			cursorInfo.colorSrgbPixels.resize(bi.bmiHeader.biSizeImage);

			for (uint32_t i = 0; i < bi.bmiHeader.biSizeImage; i += 4) {
				// Preserve unpremultiplied RGBA8 sRGB for HDR linear scRGB conversion.
				cursorInfo.colorSrgbPixels[i] = pixels[size_t(i + 2)];
				cursorInfo.colorSrgbPixels[size_t(i + 1)] = pixels[size_t(i + 1)];
				cursorInfo.colorSrgbPixels[size_t(i + 2)] = pixels[i];
				cursorInfo.colorSrgbPixels[size_t(i + 3)] = pixels[size_t(i + 3)];

				// 预乘 Alpha 通道
				double alpha = pixels[size_t(i + 3)] / 255.0f;

				uint8_t b = (uint8_t)std::lround(pixels[i] * alpha);
				pixels[i] = (uint8_t)std::lround(pixels[size_t(i + 2)] * alpha);
				pixels[size_t(i + 1)] = (uint8_t)std::lround(pixels[size_t(i + 1)] * alpha);
				pixels[size_t(i + 2)] = b;
			}
		} else {
			// 彩色掩码光标
			std::unique_ptr<uint8_t[]> maskPixels(std::make_unique<uint8_t[]>(bi.bmiHeader.biSizeImage));
			if (GetDIBits(hdcScreen.get(), iconInfo.hbmMask, 0, bmp.bmHeight,
				maskPixels.get(), &bi, DIB_RGB_COLORS) != bmp.bmHeight
			) {
				Logger::Get().Win32Error("GetDIBits 失败");
				return nullptr;
			}

			// 计算此彩色掩码光标是否可以转换为彩色光标
			bool canConvertToColor = true;
			for (uint32_t i = 0; i < bi.bmiHeader.biSizeImage; i += 4) {
				if (maskPixels[i] != 0 &&
					(pixels[i] != 0 || pixels[size_t(i + 1)] != 0 || pixels[size_t(i + 2)] != 0)
				) {
					// 掩码不为 0 则不能转换为彩色光标
					canConvertToColor = false;
					break;
				}
			}

			if (canConvertToColor) {
				// 转换为彩色光标以获得更好的插值效果和渲染性能
				cursorInfo.type = _CursorType::Color;

				for (uint32_t i = 0; i < bi.bmiHeader.biSizeImage; i += 4) {
					if (maskPixels[i] == 0) {
						// 保留光标颜色
						pixels[size_t(i + 3)] = 255;
						std::swap(pixels[i], pixels[size_t(i + 2)]);
					} else {
						// 透明像素
						std::memset(&pixels[i], 0, 3);
						pixels[size_t(i + 3)] = 0;
					}
				}
				cursorInfo.colorSrgbPixels.assign(pixels.get(), pixels.get() + bi.bmiHeader.biSizeImage);
			} else {
				cursorInfo.type = _CursorType::MaskedColor;

				// 将 XOR 掩码复制到透明通道中
				for (uint32_t i = 0; i < bi.bmiHeader.biSizeImage; i += 4) {
					std::swap(pixels[i], pixels[size_t(i + 2)]);
					pixels[size_t(i + 3)] = maskPixels[i];
				}
			}
		}
	} else {
		// 单色光标
		const uint32_t halfSize = bi.bmiHeader.biSizeImage / 2;

		// 计算此单色光标是否可以转换为彩色光标
		bool canConvertToColor = true;
		for (uint32_t i = 0; i < halfSize; i += 4) {
			// 上半部分是 AND 掩码，下半部分是 XOR 掩码
			if (pixels[i] != 0 && pixels[size_t(i + halfSize)] != 0) {
				// 存在反色像素则不能转换为彩色光标
				canConvertToColor = false;
				break;
			}
		}

		if (canConvertToColor) {
			// 转换为彩色光标以获得更好的插值效果和渲染性能
			cursorInfo.type = _CursorType::Color;

			for (uint32_t i = 0; i < halfSize; i += 4) {
				// 上半部分是 AND 掩码，下半部分是 XOR 掩码
				// https://learn.microsoft.com/en-us/windows-hardware/drivers/display/drawing-monochrome-pointers
				if (pixels[i] == 0) {
					if (pixels[size_t(i + halfSize)] == 0) {
						// 黑色
						std::memset(&pixels[i], 0, 4);
						pixels[size_t(i + 3)] = 255;
					} else {
						// 白色
						std::memset(&pixels[i], 255, 3);
						pixels[size_t(i + 3)] = 255;
					}
				} else {
					// 透明
					std::memset(&pixels[i], 0, 3);
					pixels[size_t(i + 3)] = 0;
				}
			}
			cursorInfo.colorSrgbPixels.assign(pixels.get(), pixels.get() + halfSize);
		} else {
			cursorInfo.type = _CursorType::Monochrome;

			// 红色通道是 AND 掩码，绿色通道是 XOR 掩码
			// 构造 DXGI_FORMAT_R8G8_UNORM 的初始数据
			uint8_t* upPtr = &pixels[0];
			uint8_t* downPtr = &pixels[halfSize];
			uint8_t* targetPtr = &pixels[0];
			for (uint32_t i = 0; i < halfSize; i += 4) {
				*targetPtr++ = *upPtr;
				*targetPtr++ = *downPtr;

				upPtr += 4;
				downPtr += 4;
			}
		}
	}

	{
		const bool isMonochrome = cursorInfo.type == _CursorType::Monochrome;
		const D3D11_SUBRESOURCE_DATA initData{
			.pSysMem = pixels.get(),
			.SysMemPitch = UINT(bmp.bmWidth * (isMonochrome ? 2 : 4))
		};
		cursorTexture = DirectXHelper::CreateTexture2D(
			d3dDevice,
			isMonochrome ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM,
			bmp.bmWidth,
			iconInfo.hbmColor ? bmp.bmHeight : bmp.bmHeight / 2,
			D3D11_BIND_SHADER_RESOURCE,
			D3D11_USAGE_IMMUTABLE,
			0,
			&initData
		);
		if (!cursorTexture) {
			Logger::Get().Error("创建光标纹理失败");
			return nullptr;
		}
	}

	HRESULT hr = d3dDevice->CreateShaderResourceView(cursorTexture.get(), nullptr, cursorInfo.textureSrv.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateShaderResourceView 失败", hr);
		return nullptr;
	}

	return &_cursorInfos.emplace(hCursor, std::move(cursorInfo)).first->second;
}

ID3D11ShaderResourceView* CursorDrawer::_GetColorCursorSrv(_CursorInfo& cursorInfo, float hdrWhiteScale) noexcept {
	if (hdrWhiteScale <= 0.0f || cursorInfo.colorSrgbPixels.empty() ||
		cursorInfo.size.cx <= 0 || cursorInfo.size.cy <= 0) {
		return cursorInfo.textureSrv.get();
	}
	if (cursorInfo.hdrTextureSrv && std::abs(cursorInfo.hdrTextureWhiteScale - hdrWhiteScale) <= 1e-4f) {
		return cursorInfo.hdrTextureSrv.get();
	}

	const size_t pixelCount = size_t(cursorInfo.size.cx) * size_t(cursorInfo.size.cy);
	if (cursorInfo.colorSrgbPixels.size() < pixelCount * 4) {
		return cursorInfo.textureSrv.get();
	}

	std::vector<PackedVector::HALF> halfPixels(pixelCount * 4);
	for (size_t i = 0; i < pixelCount; ++i) {
		const size_t base = i * 4;
		const float a = cursorInfo.colorSrgbPixels[base + 3] / 255.0f;
		const float r = DecodeSrgbCursorChannel(cursorInfo.colorSrgbPixels[base] / 255.0f) * hdrWhiteScale * a;
		const float g = DecodeSrgbCursorChannel(cursorInfo.colorSrgbPixels[base + 1] / 255.0f) * hdrWhiteScale * a;
		const float b = DecodeSrgbCursorChannel(cursorInfo.colorSrgbPixels[base + 2] / 255.0f) * hdrWhiteScale * a;
		halfPixels[base] = PackedVector::XMConvertFloatToHalf(r);
		halfPixels[base + 1] = PackedVector::XMConvertFloatToHalf(g);
		halfPixels[base + 2] = PackedVector::XMConvertFloatToHalf(b);
		halfPixels[base + 3] = PackedVector::XMConvertFloatToHalf(a);
	}

	const D3D11_SUBRESOURCE_DATA initData{
		.pSysMem = halfPixels.data(),
		.SysMemPitch = UINT(cursorInfo.size.cx * 8)
	};
	ID3D11Device* d3dDevice = _deviceResources->GetD3DDevice();
	winrt::com_ptr<ID3D11Texture2D> hdrTexture = DirectXHelper::CreateTexture2D(
		d3dDevice,
		DXGI_FORMAT_R16G16B16A16_FLOAT,
		cursorInfo.size.cx,
		cursorInfo.size.cy,
		D3D11_BIND_SHADER_RESOURCE,
		D3D11_USAGE_IMMUTABLE,
		0,
		&initData
	);
	if (!hdrTexture) {
		return cursorInfo.textureSrv.get();
	}
	winrt::com_ptr<ID3D11ShaderResourceView> hdrSrv;
	HRESULT hr = d3dDevice->CreateShaderResourceView(hdrTexture.get(), nullptr, hdrSrv.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("Create HDR cursor SRV failed", hr);
		return cursorInfo.textureSrv.get();
	}
	cursorInfo.hdrTextureSrv = std::move(hdrSrv);
	cursorInfo.hdrTextureWhiteScale = hdrWhiteScale;
	return cursorInfo.hdrTextureSrv.get();
}

bool CursorDrawer::_SetPremultipliedAlphaBlend() noexcept {
	if (!premultipliedAlphaBlendBlendState) {
		// Cursor textures use standard premultiplied coverage alpha. Preserve the
		// same RGB on opaque targets and compose valid alpha for XeSSFG's
		// transparent DirectComposition overlay (transparent cursor padding must
		// not become an opaque black rectangle).
		D3D11_BLEND_DESC desc{};
		desc.RenderTarget[0].BlendEnable = TRUE;
		desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		desc.RenderTarget[0].BlendOp = desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

		HRESULT hr = _deviceResources->GetD3DDevice()->CreateBlendState(
			&desc, premultipliedAlphaBlendBlendState.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("创建混合状态失败", hr);
			return false;
		}
	}

	_deviceResources->GetD3DDC()->OMSetBlendState(premultipliedAlphaBlendBlendState.get(), nullptr, 0xffffffff);
	return true;
}

}
