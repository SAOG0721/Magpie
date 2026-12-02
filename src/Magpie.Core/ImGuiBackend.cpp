#include "pch.h"
#include "ImGuiBackend.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "shaders/ImGuiImplPS.h"
#include "shaders/ImGuiImplVS.h"
#include <cfloat>
#include <cmath>
#include <imgui.h>

namespace Magpie {

struct VERTEX_CONSTANT_BUFFER {
	float mvp[4][4];
};

struct PIXEL_CONSTANT_BUFFER {
	float hdrWhiteScale;
	float padding[3]{};
};
static_assert(sizeof(PIXEL_CONSTANT_BUFFER) == 16);

bool ImGuiBackend::Initialize(DeviceResources& deviceResources) noexcept {
	_deviceResources = &deviceResources;
	_cachedCmds.reserve(16);

	ImGuiIO& io = ImGui::GetIO();
	io.BackendRendererName = "Magpie";
	// 支持 ImDrawCmd::VtxOffset
	io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;

	if (!_CreateDeviceObjects()) {
		Logger::Get().Error("_CreateDeviceObjects 失败");
		return false;
	}

	return true;
}

void ImGuiBackend::ComputeDrawDataBounds(
	const ImDrawData& drawData,
	POINT viewportOffset,
	std::vector<RECT>& out
) noexcept {
	out.clear();
	if (drawData.DisplaySize.x <= 0.0f || drawData.DisplaySize.y <= 0.0f ||
		drawData.TotalVtxCount == 0 || drawData.TotalIdxCount == 0) {
		return;
	}

	const ImVec2& clipOff = drawData.DisplayPos;
	const float displayWidth = drawData.DisplaySize.x;
	const float displayHeight = drawData.DisplaySize.y;

	for (const ImDrawList* cmdList : drawData.CmdLists) {
		if (!cmdList || cmdList->CmdBuffer.empty() ||
			cmdList->IdxBuffer.empty() || cmdList->VtxBuffer.empty()) {
			continue;
		}

		const uint32_t idxBufferSize = static_cast<uint32_t>(cmdList->IdxBuffer.Size);
		const uint32_t vtxBufferSize = static_cast<uint32_t>(cmdList->VtxBuffer.Size);
		bool listHasRect = false;
		RECT listBounds{};

		for (const ImDrawCmd& drawCmd : cmdList->CmdBuffer) {
			if (drawCmd.UserCallback != nullptr || drawCmd.ElemCount == 0) {
				continue;
			}

			const float clipMinX = std::max(0.0f, drawCmd.ClipRect.x - clipOff.x);
			const float clipMinY = std::max(0.0f, drawCmd.ClipRect.y - clipOff.y);
			const float clipMaxX = std::min(displayWidth, drawCmd.ClipRect.z - clipOff.x);
			const float clipMaxY = std::min(displayHeight, drawCmd.ClipRect.w - clipOff.y);
			if (clipMaxX <= clipMinX || clipMaxY <= clipMinY) {
				continue;
			}

			const uint32_t idxStart = drawCmd.IdxOffset;
			if (idxStart >= idxBufferSize) {
				continue;
			}
			const uint32_t idxEnd = std::min<uint32_t>(idxStart + drawCmd.ElemCount, idxBufferSize);

			float minX = FLT_MAX;
			float minY = FLT_MAX;
			float maxX = -FLT_MAX;
			float maxY = -FLT_MAX;
			bool hasVertex = false;

			for (uint32_t i = idxStart; i < idxEnd; ++i) {
				const uint32_t vtxIdx = drawCmd.VtxOffset + static_cast<uint32_t>(cmdList->IdxBuffer[i]);
				if (vtxIdx >= vtxBufferSize) {
					continue;
				}
				const ImVec2& pos = cmdList->VtxBuffer[vtxIdx].pos;
				minX = std::min(minX, pos.x);
				minY = std::min(minY, pos.y);
				maxX = std::max(maxX, pos.x);
				maxY = std::max(maxY, pos.y);
				hasVertex = true;
			}

			if (!hasVertex) {
				continue;
			}

			const float tightMinX = std::max(minX - clipOff.x, clipMinX);
			const float tightMinY = std::max(minY - clipOff.y, clipMinY);
			const float tightMaxX = std::min(maxX - clipOff.x, clipMaxX);
			const float tightMaxY = std::min(maxY - clipOff.y, clipMaxY);
			if (tightMaxX <= tightMinX || tightMaxY <= tightMinY) {
				continue;
			}

			const RECT cmdRect{
				static_cast<LONG>(std::floor(tightMinX)) + viewportOffset.x,
				static_cast<LONG>(std::floor(tightMinY)) + viewportOffset.y,
				static_cast<LONG>(std::ceil(tightMaxX)) + viewportOffset.x,
				static_cast<LONG>(std::ceil(tightMaxY)) + viewportOffset.y
			};
			if (cmdRect.right <= cmdRect.left || cmdRect.bottom <= cmdRect.top) {
				continue;
			}

			if (!listHasRect) {
				listBounds = cmdRect;
				listHasRect = true;
			} else {
				listBounds.left = std::min(listBounds.left, cmdRect.left);
				listBounds.top = std::min(listBounds.top, cmdRect.top);
				listBounds.right = std::max(listBounds.right, cmdRect.right);
				listBounds.bottom = std::max(listBounds.bottom, cmdRect.bottom);
			}
		}

		if (listHasRect) {
			out.push_back(listBounds);
		}
	}
}

void ImGuiBackend::ClearCachedDrawData() noexcept {
	_cachedCmds.clear();
	_cachedBoundsRects.clear();
	_cachedDisplayPos = {};
	_cachedDisplaySize = {};
	_hasCachedDrawData = false;
}

bool ImGuiBackend::HasCachedDrawData(ImVec2 expectedDisplaySize) const noexcept {
	if (!_hasCachedDrawData) {
		return false;
	}
	if (_cachedDisplaySize.x != expectedDisplaySize.x || _cachedDisplaySize.y != expectedDisplaySize.y) {
		return false;
	}
	return _cachedCmds.empty() || (_vertexBuffer && _indexBuffer);
}

bool ImGuiBackend::HasCachedDrawData(ImVec2 expectedDisplayPos, ImVec2 expectedDisplaySize) const noexcept {
	return HasCachedDrawData(expectedDisplaySize) &&
		_cachedDisplayPos.x == expectedDisplayPos.x &&
		_cachedDisplayPos.y == expectedDisplayPos.y;
}

void ImGuiBackend::_SetupRenderState(ImVec2 displaySize, POINT viewportOffset) noexcept {
	ID3D11DeviceContext4* d3dDC = _deviceResources->GetD3DDC();

	D3D11_VIEWPORT vp{
		.TopLeftX = (FLOAT)viewportOffset.x,
		.TopLeftY = (FLOAT)viewportOffset.y,
		.Width = displaySize.x,
		.Height = displaySize.y,
		.MinDepth = 0.0f,
		.MaxDepth = 1.0f
	};
	d3dDC->RSSetViewports(1, &vp);

	d3dDC->IASetInputLayout(_inputLayout.get());
	{
		UINT stride = sizeof(ImDrawVert);
		UINT offset = 0;

		ID3D11Buffer* t = _vertexBuffer.get();
		d3dDC->IASetVertexBuffers(0, 1, &t, &stride, &offset);
	}

	d3dDC->IASetIndexBuffer(_indexBuffer.get(),
		sizeof(ImDrawIdx) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
	d3dDC->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	d3dDC->VSSetShader(_vertexShader.get(), nullptr, 0);
	{
		ID3D11Buffer* t = _vertexConstantBuffer.get();
		d3dDC->VSSetConstantBuffers(0, 1, &t);
	}
	d3dDC->PSSetShader(_pixelShader.get(), nullptr, 0);
	{
		ID3D11Buffer* t = _pixelConstantBuffer.get();
		d3dDC->PSSetConstantBuffers(0, 1, &t);
	}
	{
		// 默认需要线性采样。设置 "io.Fonts->Flags |= ImFontAtlasFlags_NoBakedLines" 或
		// "style.AntiAliasedLinesUseTex = false" 来允许最近邻采样
		ID3D11SamplerState* t = _deviceResources->GetSampler(
			D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP);
		d3dDC->PSSetSamplers(0, 1, &t);
	}

	static constexpr float blendFactor[4]{};
	d3dDC->OMSetBlendState(_blendState.get(), blendFactor, 0xffffffff);
	d3dDC->RSSetState(_rasterizerState.get());
}

bool ImGuiBackend::_UpdateConstantBuffers(ImVec2 displayPos, ImVec2 displaySize, float hdrWhiteScale) noexcept {
	ID3D11DeviceContext4* d3dDC = _deviceResources->GetD3DDC();

	// Setup orthographic projection matrix into our constant buffer
	// Our visible imgui space lies from DisplayPos (top left) to DisplayPos+DisplaySize (bottom right).
	{
		const float left = displayPos.x;
		const float right = displayPos.x + displaySize.x;
		const float top = displayPos.y;
		const float bottom = displayPos.y + displaySize.y;
		const VERTEX_CONSTANT_BUFFER data{
			.mvp{
				{ 2.0f / (right - left), 0.0f, 0.0f, 0.0f },
				{ 0.0f, 2.0f / (top - bottom), 0.0f, 0.0f },
				{ 0.0f, 0.0f, 0.5f, 0.0f },
				{ (right + left) / (left - right), (top + bottom) / (bottom - top), 0.5f, 1.0f },
			}
		};

		D3D11_MAPPED_SUBRESOURCE ms;
		HRESULT hr = d3dDC->Map(_vertexConstantBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
		if (FAILED(hr)) {
			Logger::Get().ComError("Map 失败", hr);
			return false;
		}

		std::memcpy(ms.pData, &data, sizeof(data));
		d3dDC->Unmap(_vertexConstantBuffer.get(), 0);
	}

	{
		const PIXEL_CONSTANT_BUFFER data{ hdrWhiteScale };
		D3D11_MAPPED_SUBRESOURCE mapped;
		const HRESULT hr = d3dDC->Map(_pixelConstantBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		if (FAILED(hr)) {
			Logger::Get().ComError("Map UI color constants failed", hr);
			return false;
		}
		std::memcpy(mapped.pData, &data, sizeof(data));
		d3dDC->Unmap(_pixelConstantBuffer.get(), 0);
	}

	return true;
}

void ImGuiBackend::RenderDrawData(const ImDrawData& drawData, POINT viewportOffset, float hdrWhiteScale) noexcept {
	ClearCachedDrawData();
	if (drawData.DisplaySize.x <= 0.0f || drawData.DisplaySize.y <= 0.0f) {
		return;
	}
	if (drawData.TotalVtxCount == 0 || drawData.TotalIdxCount == 0) {
		_cachedDisplayPos = drawData.DisplayPos;
		_cachedDisplaySize = drawData.DisplaySize;
		_hasCachedDrawData = true;
		return;
	}
	ID3D11DeviceContext4* d3dDC = _deviceResources->GetD3DDC();
	ID3D11Device5* d3dDevice = _deviceResources->GetD3DDevice();

	// 按需创建和增长顶点和索引缓冲区
	if (!_vertexBuffer || _vertexBufferSize < drawData.TotalVtxCount) {
		_vertexBufferSize = drawData.TotalVtxCount + 5000;

		D3D11_BUFFER_DESC desc{
			.ByteWidth = UINT(_vertexBufferSize * sizeof(ImDrawVert)),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_VERTEX_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		HRESULT hr = d3dDevice->CreateBuffer(&desc, nullptr, _vertexBuffer.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateBuffer 失败", hr);
			return;
		}
	}
	if (!_indexBuffer || _indexBufferSize < drawData.TotalIdxCount) {
		_indexBufferSize = drawData.TotalIdxCount + 10000;

		D3D11_BUFFER_DESC desc{
			.ByteWidth = UINT(_indexBufferSize * sizeof(ImDrawIdx)),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_INDEX_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		HRESULT hr = d3dDevice->CreateBuffer(&desc, nullptr, _indexBuffer.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateBuffer 失败", hr);
			return;
		}
	}

	// 上传顶点数据
	{
		D3D11_MAPPED_SUBRESOURCE vtxResource;
		HRESULT hr = d3dDC->Map(_vertexBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vtxResource);
		if (FAILED(hr)) {
			Logger::Get().ComError("Map 失败", hr);
			return;
		}

		ImDrawVert* vtxDst = (ImDrawVert*)vtxResource.pData;
		for (const ImDrawList* cmdList : drawData.CmdLists) {
			std::memcpy(vtxDst, cmdList->VtxBuffer.Data, cmdList->VtxBuffer.Size * sizeof(ImDrawVert));
			vtxDst += cmdList->VtxBuffer.Size;
		}

		d3dDC->Unmap(_vertexBuffer.get(), 0);
	}
	// 上传索引数据
	{
		D3D11_MAPPED_SUBRESOURCE idxResource;
		HRESULT hr = d3dDC->Map(_indexBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &idxResource);
		if (FAILED(hr)) {
			Logger::Get().ComError("Map 失败", hr);
			return;
		}

		ImDrawIdx* idxDst = (ImDrawIdx*)idxResource.pData;
		for (const ImDrawList* cmdList : drawData.CmdLists) {
			std::memcpy(idxDst, cmdList->IdxBuffer.Data, cmdList->IdxBuffer.Size * sizeof(ImDrawIdx));
			idxDst += cmdList->IdxBuffer.Size;
		}

		d3dDC->Unmap(_indexBuffer.get(), 0);
	}

	if (!_UpdateConstantBuffers(drawData.DisplayPos, drawData.DisplaySize, hdrWhiteScale)) {
		return;
	}

	_SetupRenderState(drawData.DisplaySize, viewportOffset);

	// Render command lists
	// (Because we merged all buffers into a single one, we maintain our own offset into them)
	int globalIdxOffset = 0;
	int globalVtxOffset = 0;
	bool sawUserCallback = false;
	const ImVec2& clipOff = drawData.DisplayPos;
	for (const ImDrawList* cmdList : drawData.CmdLists) {
		for (const ImDrawCmd& drawCmd : cmdList->CmdBuffer) {
			if (drawCmd.UserCallback) {
				sawUserCallback = true;
				// User callback, registered via ImDrawList::AddCallback()
				// (ImDrawCallback_ResetRenderState is a special callback value used by the user to request the renderer to reset render state.)
				if (drawCmd.UserCallback == ImDrawCallback_ResetRenderState) {
					_SetupRenderState(drawData.DisplaySize, viewportOffset);
				} else {
					drawCmd.UserCallback(cmdList, &drawCmd);
				}
			} else {
				// Project scissor/clipping rectangles into framebuffer space
				ImVec2 clipMin(drawCmd.ClipRect.x - clipOff.x, drawCmd.ClipRect.y - clipOff.y);
				ImVec2 clipMax(drawCmd.ClipRect.z - clipOff.x, drawCmd.ClipRect.w - clipOff.y);
				if (clipMax.x <= clipMin.x || clipMax.y <= clipMin.y)
					continue;

				// Apply scissor/clipping rectangle
				const D3D11_RECT r = {
					(LONG)clipMin.x + viewportOffset.x,
					(LONG)clipMin.y + viewportOffset.y,
					(LONG)clipMax.x + viewportOffset.x,
					(LONG)clipMax.y + viewportOffset.y
				};
				d3dDC->RSSetScissorRects(1, &r);

				// Bind texture, Draw
				ID3D11ShaderResourceView* textureSrv = (ID3D11ShaderResourceView*)drawCmd.GetTexID();
				const UINT idxOffset = static_cast<UINT>(drawCmd.IdxOffset + globalIdxOffset);
				const INT vtxOffset = static_cast<INT>(drawCmd.VtxOffset + globalVtxOffset);
				d3dDC->PSSetShaderResources(0, 1, &textureSrv);
				d3dDC->DrawIndexed(drawCmd.ElemCount, idxOffset, vtxOffset);

				if (!sawUserCallback) {
					CachedDrawCmd cached{};
					cached.clipRect = drawCmd.ClipRect;
					cached.textureSrv.copy_from(textureSrv);
					cached.elemCount = drawCmd.ElemCount;
					cached.idxOffset = idxOffset;
					cached.vtxOffset = vtxOffset;
					_cachedCmds.push_back(std::move(cached));
				}
			}
		}
		
		globalIdxOffset += cmdList->IdxBuffer.Size;
		globalVtxOffset += cmdList->VtxBuffer.Size;
	}

	if (!sawUserCallback) {
		_cachedDisplayPos = drawData.DisplayPos;
		_cachedDisplaySize = drawData.DisplaySize;
		ComputeDrawDataBounds(drawData, POINT{ 0, 0 }, _cachedBoundsRects);
		_hasCachedDrawData = true;
	} else {
		_cachedCmds.clear();
		_cachedBoundsRects.clear();
	}
}

bool ImGuiBackend::RenderCachedDrawData(POINT viewportOffset, float hdrWhiteScale) noexcept {
	if (!_hasCachedDrawData) {
		return false;
	}
	if (_cachedCmds.empty()) {
		return true;
	}
	if (!_deviceResources || !_vertexBuffer || !_indexBuffer) {
		return false;
	}
	if (!_UpdateConstantBuffers(_cachedDisplayPos, _cachedDisplaySize, hdrWhiteScale)) {
		return false;
	}

	_SetupRenderState(_cachedDisplaySize, viewportOffset);

	ID3D11DeviceContext4* d3dDC = _deviceResources->GetD3DDC();
	const ImVec2& clipOff = _cachedDisplayPos;
	for (const CachedDrawCmd& cmd : _cachedCmds) {
		const ImVec2 clipMin(cmd.clipRect.x - clipOff.x, cmd.clipRect.y - clipOff.y);
		const ImVec2 clipMax(cmd.clipRect.z - clipOff.x, cmd.clipRect.w - clipOff.y);
		if (clipMax.x <= clipMin.x || clipMax.y <= clipMin.y) {
			continue;
		}
		const D3D11_RECT r = {
			(LONG)clipMin.x + viewportOffset.x,
			(LONG)clipMin.y + viewportOffset.y,
			(LONG)clipMax.x + viewportOffset.x,
			(LONG)clipMax.y + viewportOffset.y
		};
		d3dDC->RSSetScissorRects(1, &r);

		ID3D11ShaderResourceView* textureSrv = cmd.textureSrv.get();
		d3dDC->PSSetShaderResources(0, 1, &textureSrv);
		d3dDC->DrawIndexed(cmd.elemCount, cmd.idxOffset, cmd.vtxOffset);
	}

	return true;
}

bool ImGuiBackend::_CreateDeviceObjects() noexcept {
	ClearCachedDrawData();
	ID3D11Device5* d3dDevice = _deviceResources->GetD3DDevice();

	HRESULT hr = d3dDevice->CreateVertexShader(ImGuiImplVS, std::size(ImGuiImplVS), nullptr, _vertexShader.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateVertexShader 失败", hr);
		return false;
	}

	static constexpr D3D11_INPUT_ELEMENT_DESC LOCAL_LAYOUT[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, (UINT)IM_OFFSETOF(ImDrawVert, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, (UINT)IM_OFFSETOF(ImDrawVert, uv),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, (UINT)IM_OFFSETOF(ImDrawVert, col), D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
	hr = d3dDevice->CreateInputLayout(LOCAL_LAYOUT, 3, ImGuiImplVS, std::size(ImGuiImplVS), _inputLayout.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateInputLayout 失败", hr);
		return false;
	}

	{
		D3D11_BUFFER_DESC desc{
			.ByteWidth = sizeof(VERTEX_CONSTANT_BUFFER),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		d3dDevice->CreateBuffer(&desc, nullptr, _vertexConstantBuffer.put());
	}

	hr = d3dDevice->CreatePixelShader(ImGuiImplPS, std::size(ImGuiImplPS), nullptr, _pixelShader.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreatePixelShader 失败", hr);
		return false;
	}

	{
		const D3D11_BUFFER_DESC desc{
			.ByteWidth = sizeof(PIXEL_CONSTANT_BUFFER),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		hr = d3dDevice->CreateBuffer(&desc, nullptr, _pixelConstantBuffer.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("Create UI color constants failed", hr);
			return false;
		}
	}

	{
		D3D11_BLEND_DESC desc{
			.AlphaToCoverageEnable = false,
			.RenderTarget{
				D3D11_RENDER_TARGET_BLEND_DESC{
					.BlendEnable = true,
					.SrcBlend = D3D11_BLEND_SRC_ALPHA,
					.DestBlend = D3D11_BLEND_INV_SRC_ALPHA,
					.BlendOp = D3D11_BLEND_OP_ADD,
					.SrcBlendAlpha = D3D11_BLEND_ONE,
					.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA,
					.BlendOpAlpha = D3D11_BLEND_OP_ADD,
					.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL
				}
			}
		};
		hr = d3dDevice->CreateBlendState(&desc, _blendState.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateBlendState 失败", hr);
			return false;
		}
	}

	// 创建光栅化器状态对象
	D3D11_RASTERIZER_DESC desc{
		.FillMode = D3D11_FILL_SOLID,
		.CullMode = D3D11_CULL_NONE,
		.ScissorEnable = true
	};
	hr = d3dDevice->CreateRasterizerState(&desc, _rasterizerState.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateRasterizerState 失败", hr);
		return false;
	}

	return true;
}

bool ImGuiBackend::BuildFonts() noexcept {
	ClearCachedDrawData();
	ID3D11Device5* d3dDevice = _deviceResources->GetD3DDevice();
	ImGuiIO& io = ImGui::GetIO();

	// 字体纹理使用 R8_UNORM 格式
	unsigned char* pixels;
	int width, height;
	io.Fonts->GetTexDataAsAlpha8(&pixels, &width, &height);

	// 上传纹理数据
	const D3D11_SUBRESOURCE_DATA initData{
		.pSysMem = pixels,
		.SysMemPitch = (UINT)width
	};
	winrt::com_ptr<ID3D11Texture2D> texture = DirectXHelper::CreateTexture2D(
		d3dDevice,
		DXGI_FORMAT_R8_UNORM,
		width,
		height,
		D3D11_BIND_SHADER_RESOURCE,
		D3D11_USAGE_DEFAULT,
		0,
		&initData
	);
	if (!texture) {
		Logger::Get().Error("创建字体纹理失败");
		return false;
	}

	winrt::com_ptr<ID3D11ShaderResourceView> fontTextureView;
	HRESULT hr = d3dDevice->CreateShaderResourceView(texture.get(), nullptr, fontTextureView.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateShaderResourceView 失败", hr);
		return false;
	}
	_fontTextureView = std::move(fontTextureView);

	// 设置纹理 ID
	io.Fonts->SetTexID((ImTextureID)_fontTextureView.get());

	// 清理不再需要的数据降低内存占用
	io.Fonts->ClearTexData();
	// Debug 配置下保留 ConfigData 以方便调试
#ifndef _DEBUG
	io.Fonts->ClearInputData();
#endif
	return true;
}

}
