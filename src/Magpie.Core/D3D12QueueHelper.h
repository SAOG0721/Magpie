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

// Creates a D3D12 command queue honoring optional per-owner env var override,
// then global MAGPIE_D3D12_QUEUE_PRIORITY ("realtime", "high", or "normal"),
// then caller-supplied defaultPriority, with automatic fallback so unsupported
// privileges or drivers never fail initialization.
inline HRESULT CreatePrioritizedD3D12CommandQueue(
	ID3D12Device* device,
	D3D12_COMMAND_LIST_TYPE type,
	winrt::com_ptr<ID3D12CommandQueue>& outQueue,
	const char* ownerName,
	D3D12_COMMAND_QUEUE_PRIORITY defaultPriority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME,
	const wchar_t* ownerEnvVar = nullptr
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

	const char* label = ownerName ? ownerName : "D3D12";

	RequestedPriority requested = RequestedPriority::Normal;
	const char* requestedName = "normal";
	if (defaultPriority == D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME) {
		requested = RequestedPriority::Realtime;
		requestedName = "realtime";
	} else if (defaultPriority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH) {
		requested = RequestedPriority::High;
		requestedName = "high";
	}

	auto tryParsePriorityEnv = [label](
		const wchar_t* envVarName,
		const char* envLabel,
		RequestedPriority& outPriority,
		const char*& outName
	) noexcept -> bool {
		if (!envVarName || !*envVarName) {
			return false;
		}
		wchar_t envBuf[32]{};
		const DWORD envLen = GetEnvironmentVariableW(
			envVarName, envBuf, static_cast<DWORD>(std::size(envBuf)));
		if (envLen == 0) {
			return false;
		}
		if (envLen < std::size(envBuf)) {
			if (_wcsicmp(envBuf, L"realtime") == 0) {
				outPriority = RequestedPriority::Realtime;
				outName = "realtime";
				return true;
			}
			if (_wcsicmp(envBuf, L"high") == 0) {
				outPriority = RequestedPriority::High;
				outName = "high";
				return true;
			}
			if (_wcsicmp(envBuf, L"normal") == 0) {
				outPriority = RequestedPriority::Normal;
				outName = "normal";
				return true;
			}
		}
		Logger::Get().Warn(fmt::format(
			"{} ignoring unknown {} value; falling back to next priority source",
			label, envLabel));
		return false;
	};

	const char* prioritySource = "default";
	if (tryParsePriorityEnv(ownerEnvVar, "per-owner queue priority override", requested, requestedName)) {
		prioritySource = "owner_env";
	} else if (tryParsePriorityEnv(L"MAGPIE_D3D12_QUEUE_PRIORITY", "MAGPIE_D3D12_QUEUE_PRIORITY", requested, requestedName)) {
		prioritySource = "global_env";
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
			if (realtimePrivilegeUnavailable) {
				Logger::Get().Info(fmt::format(
					"{} D3D12 queue priority: requested={} granted={} source={} (SeIncreaseBasePriorityPrivilege unavailable)",
					label, requestedName, candidates[i].name, prioritySource));
			} else {
				Logger::Get().Info(fmt::format(
					"{} D3D12 queue priority: requested={} granted={} source={}",
					label, requestedName, candidates[i].name, prioritySource));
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
