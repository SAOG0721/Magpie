#pragma once
#include "D3D12UavClearHeaps.h"
#include "Logger.h"
#include "Win32Helper.h"
#include <array>
#include <cstdint>
#include <cwchar>
#include <d3d12.h>
#include <fmt/format.h>
#include <winrt/base.h>

namespace Magpie {

// Creates a D3D12 command queue honoring MAGPIE_D3D12_QUEUE_PRIORITY
// ("realtime" [default], "high", or "normal") with automatic fallback so
// unsupported privileges or drivers never fail initialization.
inline HRESULT CreatePrioritizedD3D12CommandQueue(
	ID3D12Device* device,
	D3D12_COMMAND_LIST_TYPE type,
	winrt::com_ptr<ID3D12CommandQueue>& outQueue,
	const char* ownerName
) noexcept {
	outQueue = nullptr;
	if (!device) {
		return E_INVALIDARG;
	}

	enum class RequestedPriority : uint8_t {
		Realtime,
		High,
		Normal
	};

	RequestedPriority requested = RequestedPriority::Realtime;
	const char* requestedName = "realtime";
	wchar_t envBuf[32]{};
	const DWORD envLen = GetEnvironmentVariableW(
		L"MAGPIE_D3D12_QUEUE_PRIORITY", envBuf, static_cast<DWORD>(std::size(envBuf)));
	if (envLen > 0 && envLen < std::size(envBuf)) {
		if (_wcsicmp(envBuf, L"realtime") == 0) {
			requested = RequestedPriority::Realtime;
			requestedName = "realtime";
		} else if (_wcsicmp(envBuf, L"high") == 0) {
			requested = RequestedPriority::High;
			requestedName = "high";
		} else if (_wcsicmp(envBuf, L"normal") == 0) {
			requested = RequestedPriority::Normal;
			requestedName = "normal";
		} else {
			Logger::Get().Warn(fmt::format(
				"{} ignoring unknown MAGPIE_D3D12_QUEUE_PRIORITY value; defaulting to realtime",
				ownerName ? ownerName : "D3D12"));
		}
	}

	bool realtimePrivilegeUnavailable = false;
	if (requested == RequestedPriority::Realtime &&
		!Win32Helper::EnableIncreaseBasePriorityPrivilege()) {
		realtimePrivilegeUnavailable = true;
	}

	struct Candidate {
		D3D12_COMMAND_QUEUE_PRIORITY priority;
		const char* name;
	};

	std::array<Candidate, 3> candidates{};
	size_t candidateCount = 0;
	if (requested == RequestedPriority::Realtime && !realtimePrivilegeUnavailable) {
		candidates[candidateCount++] = { D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME, "global_realtime" };
	}
	if (requested == RequestedPriority::Realtime || requested == RequestedPriority::High) {
		candidates[candidateCount++] = { D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "high" };
	}
	candidates[candidateCount++] = { D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, "normal" };

	D3D12_COMMAND_QUEUE_DESC desc{};
	desc.Type = type;

	HRESULT lastHr = E_FAIL;
	for (size_t i = 0; i < candidateCount; ++i) {
		outQueue = nullptr;
		desc.Priority = candidates[i].priority;
		lastHr = device->CreateCommandQueue(&desc, IID_PPV_ARGS(outQueue.put()));
		if (SUCCEEDED(lastHr)) {
			const char* label = ownerName ? ownerName : "D3D12";
			if (realtimePrivilegeUnavailable) {
				Logger::Get().Info(fmt::format(
					"{} D3D12 queue priority: requested={} granted={} (SeIncreaseBasePriorityPrivilege unavailable)",
					label, requestedName, candidates[i].name));
			} else {
				Logger::Get().Info(fmt::format(
					"{} D3D12 queue priority: requested={} granted={}",
					label, requestedName, candidates[i].name));
			}
			if (candidates[i].priority == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL &&
				requested != RequestedPriority::Normal) {
				Logger::Get().Warn(fmt::format(
					"{} D3D12 queue fell back to normal priority", label));
			}
			return lastHr;
		}
	}

	return lastHr;
}

} // namespace Magpie
