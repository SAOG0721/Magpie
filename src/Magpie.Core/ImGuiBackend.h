#pragma once
#include <imgui.h>
#include <span>
#include <vector>

namespace Magpie {

class DeviceResources;

class ImGuiBackend {
public:
	ImGuiBackend() = default;
	ImGuiBackend(const ImGuiBackend&) = delete;
	ImGuiBackend(ImGuiBackend&&) = delete;

	bool Initialize(DeviceResources& deviceResources) noexcept;

	bool BuildFonts() noexcept;

	// hdrWhiteScale == 0 preserves SDR; positive values select linear scRGB.
	void RenderDrawData(const ImDrawData& drawData, POINT viewportOffset, float hdrWhiteScale) noexcept;

	static void ComputeDrawDataBounds(
		const ImDrawData& drawData,
		POINT viewportOffset,
		std::vector<RECT>& out
	) noexcept;

	void ClearCachedDrawData() noexcept;
	bool HasCachedDrawData(ImVec2 expectedDisplaySize) const noexcept;
	bool HasCachedDrawData(ImVec2 expectedDisplayPos, ImVec2 expectedDisplaySize) const noexcept;
	bool RenderCachedDrawData(POINT viewportOffset, float hdrWhiteScale) noexcept;
	std::span<const RECT> CachedBounds() const noexcept { return _cachedBoundsRects; }

private:
	struct CachedDrawCmd {
		ImVec4 clipRect{};
		winrt::com_ptr<ID3D11ShaderResourceView> textureSrv;
		UINT elemCount = 0;
		UINT idxOffset = 0;
		INT vtxOffset = 0;
	};

	bool _CreateDeviceObjects() noexcept;

	void _SetupRenderState(ImVec2 displaySize, POINT viewportOffset) noexcept;
	bool _UpdateConstantBuffers(ImVec2 displayPos, ImVec2 displaySize, float hdrWhiteScale) noexcept;

	DeviceResources* _deviceResources = nullptr;

	winrt::com_ptr<ID3D11Buffer> _vertexBuffer;
	int _vertexBufferSize = 5000;

	winrt::com_ptr<ID3D11Buffer> _indexBuffer;
	int _indexBufferSize = 10000;

	winrt::com_ptr<ID3D11VertexShader> _vertexShader;
	winrt::com_ptr<ID3D11InputLayout> _inputLayout;
	winrt::com_ptr<ID3D11Buffer> _vertexConstantBuffer;
	winrt::com_ptr<ID3D11PixelShader> _pixelShader;
	winrt::com_ptr<ID3D11Buffer> _pixelConstantBuffer;
	winrt::com_ptr<ID3D11ShaderResourceView> _fontTextureView;
	winrt::com_ptr<ID3D11BlendState> _blendState;
	winrt::com_ptr<ID3D11RasterizerState> _rasterizerState;

	std::vector<CachedDrawCmd> _cachedCmds;
	std::vector<RECT> _cachedBoundsRects;
	ImVec2 _cachedDisplayPos{};
	ImVec2 _cachedDisplaySize{};
	bool _hasCachedDrawData = false;
};

}
