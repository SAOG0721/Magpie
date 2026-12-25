#include "pch.h"
#include "DlssNrRuntime.h"
#include "DeviceResources.h"
#include "Logger.h"
#include "NgxRuntimeGuard.h"
#include "StrHelper.h"
#include <ShlObj.h>
#include <winver.h>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <vector>

#pragma comment(lib, "version.lib")

namespace Magpie {

namespace {

constexpr wchar_t EXTERNAL_DLL_OVERRIDE_ENV[] = L"MAGPIE_DLSSNR_EXTERNAL_DLL";
constexpr wchar_t AMD_SHADER_DIR_ENV[] = L"MAGPIE_DLSSNR_AMD_SHADER_DIR";
constexpr wchar_t AMD_MODEL_DIR_ENV[] = L"MAGPIE_DLSSNR_AMD_MODEL_DIR";
constexpr wchar_t AMD_CACHE_DIR_ENV[] = L"MAGPIE_DLSSNR_AMD_CACHE_DIR";

constexpr wchar_t AMD_RUNTIME_DIR_NAME[] = L"dlssnr-amd";
constexpr wchar_t AMD_CORE_DLL_NAME[] = L"dlssnr_core.dll";
constexpr char AMD_D3D12_HOOK_EXPORT_NAME[] = "NR_OrigD3D12DeviceCreateCL";
constexpr wchar_t AMD_EXTRACTOR_EXE_NAME[] = L"dlssnr_extract_model.exe";
constexpr wchar_t NVIDIA_SNIPPET_DLL_NAME[] = L"nvngx_dlssnr.dll";
constexpr wchar_t AMD_MODELS_SUBDIR_NAME[] = L"models";
constexpr wchar_t AMD_PRIMARY_MODEL_FILE[] = L"CC_SMALL_FP8.bin";
constexpr wchar_t AMD_SECONDARY_MODEL_FILE[] = L"CC_SILVER_AARDWOLD.bin";
constexpr wchar_t EXTRACT_MUTEX_NAME[] = L"Local\\Magpie_DlssNrAmdModelExtract";
constexpr unsigned long long EXTERNAL_APPLICATION_ID = 0x0876232Cull;

std::wstring ReadEnvString(const wchar_t* name) noexcept {
	DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
	if (!required) return {};
	std::wstring value(required, L'\0');
	const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
	if (!written || written >= required) return {};
	value.resize(written);
	while (!value.empty() && std::iswspace(value.front())) value.erase(value.begin());
	while (!value.empty() && std::iswspace(value.back())) value.pop_back();
	return value;
}

std::wstring NormalizePathKey(const std::filesystem::path& path) noexcept {
	std::error_code ec;
	std::filesystem::path normalized = std::filesystem::weakly_canonical(path, ec);
	if (ec || normalized.empty()) {
		normalized = path.lexically_normal();
	}
	std::wstring key = normalized.native();
	std::transform(key.begin(), key.end(), key.begin(), [](wchar_t ch) {
		return ch == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(ch));
	});
	return key;
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i) {
		if (std::towlower(a[i]) != std::towlower(b[i])) return false;
	}
	return true;
}

std::filesystem::path ResolveLocalAppDataDir() noexcept {
	PWSTR raw = nullptr;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw)) && raw) {
		std::filesystem::path result(raw);
		CoTaskMemFree(raw);
		return result;
	}
	if (raw) CoTaskMemFree(raw);
	const std::wstring env = ReadEnvString(L"LOCALAPPDATA");
	return env.empty() ? std::filesystem::path{} : std::filesystem::path(env);
}

std::string QueryFileVersionString(const std::filesystem::path& path) {
	DWORD unused = 0;
	const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &unused);
	if (!size) return "unavailable";
	std::vector<uint8_t> data(size);
	VS_FIXEDFILEINFO* version = nullptr;
	UINT bytes = 0;
	if (GetFileVersionInfoW(path.c_str(), 0, size, data.data()) &&
		VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&version), &bytes) &&
		bytes >= sizeof(VS_FIXEDFILEINFO) && version->dwSignature == 0xFEEF04BD) {
		return fmt::format("{}.{}.{}.{}",
			HIWORD(version->dwFileVersionMS), LOWORD(version->dwFileVersionMS),
			HIWORD(version->dwFileVersionLS), LOWORD(version->dwFileVersionLS));
	}
	return "unavailable";
}

std::string DescribeLoadedExternalModule(HMODULE module, const DXGI_ADAPTER_DESC1& adapterDesc) {
	std::wstring buffer(32768, L'\0');
	const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
	if (!length || length >= buffer.size()) {
		return "Loaded External DLSSNR path/version: unavailable";
	}
	buffer.resize(length);
	const std::filesystem::path loadedPath(buffer);
	return fmt::format("Loaded External DLSSNR: {} / FileVersion: {} / Adapter: {:04X}:{:04X}",
		StrHelper::UTF16ToUTF8(loadedPath.native()),
		QueryFileVersionString(loadedPath),
		adapterDesc.VendorId, adapterDesc.DeviceId);
}

bool FileExistsNonEmpty(const std::filesystem::path& path) noexcept {
	std::error_code ec;
	return std::filesystem::is_regular_file(path, ec) && !ec &&
		std::filesystem::file_size(path, ec) > 0 && !ec;
}

std::wstring QuoteCommandLineArg(const std::wstring& arg) {
	std::wstring result = L"\"";
	size_t backslashes = 0;
	for (wchar_t ch : arg) {
		if (ch == L'\\') {
			++backslashes;
		} else if (ch == L'"') {
			result.append(backslashes * 2 + 1, L'\\');
			result.push_back(L'"');
			backslashes = 0;
		} else {
			result.append(backslashes, L'\\');
			backslashes = 0;
			result.push_back(ch);
		}
	}
	result.append(backslashes * 2, L'\\');
	result.push_back(L'"');
	return result;
}

std::string ReadLogSnippet(const std::filesystem::path& logPath) noexcept {
	try {
		std::ifstream stream(logPath, std::ios::binary);
		if (!stream) return {};
		std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
		while (!content.empty() && (content.back() == '\r' || content.back() == '\n' || content.back() == ' ')) {
			content.pop_back();
		}
		constexpr size_t MAX_SNIPPET = 400;
		if (content.size() > MAX_SNIPPET) {
			content = "..." + content.substr(content.size() - MAX_SNIPPET);
		}
		return content;
	} catch (...) {
		return {};
	}
}

#ifdef MP_ENABLE_DLSSNR

template <typename T>
T GetExport(HMODULE module, const char* name) noexcept {
	return reinterpret_cast<T>(GetProcAddress(module, name));
}

bool NgxSucceeded(NVSDK_NGX_Result result) noexcept {
	return NVSDK_NGX_SUCCEED(result);
}

std::mutex g_externalSessionMutex;
std::weak_ptr<DlssNrExternalSession> g_externalSession;

#endif

} // namespace

DlssNrAdapterKind ClassifyDlssNrAdapter(
	IDXGIAdapter* adapter,
	DXGI_ADAPTER_DESC1* outDesc
) noexcept {
	if (!adapter) return DlssNrAdapterKind::Unknown;
	winrt::com_ptr<IDXGIAdapter1> adapter1;
	if (FAILED(adapter->QueryInterface(IID_PPV_ARGS(adapter1.put())))) {
		return DlssNrAdapterKind::Unknown;
	}
	DXGI_ADAPTER_DESC1 desc{};
	if (FAILED(adapter1->GetDesc1(&desc))) {
		return DlssNrAdapterKind::Unknown;
	}
	if (outDesc) *outDesc = desc;
	if (desc.VendorId == 0x10DE) return DlssNrAdapterKind::Nvidia;
	if (desc.VendorId == 0x1002) return DlssNrAdapterKind::Amd;
	return DlssNrAdapterKind::Other;
}

DlssNrExternalPaths ResolveExternalDlssNrPaths(
	const std::filesystem::path& applicationDirectory
) noexcept {
	DlssNrExternalPaths paths;
	const std::wstring overrideDll = ReadEnvString(EXTERNAL_DLL_OVERRIDE_ENV);
	if (!overrideDll.empty()) {
		paths.dllPath = std::filesystem::path(overrideDll);
		paths.runtimeDir = paths.dllPath.parent_path();
		paths.isOverride = true;
	} else {
		paths.runtimeDir = applicationDirectory / AMD_RUNTIME_DIR_NAME;
		paths.dllPath = paths.runtimeDir / AMD_CORE_DLL_NAME;
		paths.isOverride = false;
	}
	paths.extractorPath = paths.runtimeDir / AMD_EXTRACTOR_EXE_NAME;
	paths.sourceWeightsDllPath = applicationDirectory / NVIDIA_SNIPPET_DLL_NAME;

	const std::wstring overrideModelDir = ReadEnvString(AMD_MODEL_DIR_ENV);
	if (!overrideModelDir.empty()) {
		paths.modelDir = std::filesystem::path(overrideModelDir);
		paths.cacheDir = paths.modelDir.parent_path().empty() ? paths.modelDir : paths.modelDir.parent_path();
	} else {
		const std::filesystem::path localAppData = ResolveLocalAppDataDir();
		if (!localAppData.empty()) {
			paths.cacheDir = localAppData / L"Magpie" / AMD_RUNTIME_DIR_NAME;
		} else {
			paths.cacheDir = paths.runtimeDir;
		}
		paths.modelDir = paths.cacheDir / AMD_MODELS_SUBDIR_NAME;
	}
	paths.modelFilePath = paths.modelDir / AMD_PRIMARY_MODEL_FILE;
	return paths;
}

bool ShouldUseExternalDlssNr(
	IDXGIAdapter* adapter,
	const std::filesystem::path& applicationDirectory,
	bool& unsupportedAdapter
) noexcept {
	unsupportedAdapter = false;
	const DlssNrAdapterKind kind = ClassifyDlssNrAdapter(adapter);
	// NVIDIA adapters stay 100% locked to the built-in NVIDIA NGX path.
	if (kind == DlssNrAdapterKind::Nvidia) {
		return false;
	}
	if (kind == DlssNrAdapterKind::Amd) {
		return true;
	}
	// Non-NVIDIA / non-AMD adapters (e.g. Intel, WARP) require an explicit
	// MAGPIE_DLSSNR_EXTERNAL_DLL override; otherwise fail cleanly as unsupported.
	const DlssNrExternalPaths paths = ResolveExternalDlssNrPaths(applicationDirectory);
	if (paths.isOverride) {
		return true;
	}
	unsupportedAdapter = true;
	return false;
}

bool IsDisallowedExternalDlssNrPath(
	const std::filesystem::path& candidatePath,
	const std::filesystem::path& applicationDirectory
) noexcept {
	if (candidatePath.empty()) return true;
	const std::wstring fileName = candidatePath.filename().native();
	if (EqualsIgnoreCase(fileName, NVIDIA_SNIPPET_DLL_NAME)) {
		return true;
	}
	const std::filesystem::path bundledNvidiaDll = applicationDirectory / NVIDIA_SNIPPET_DLL_NAME;
	return NormalizePathKey(candidatePath) == NormalizePathKey(bundledNvidiaDll);
}

bool EnsureExternalDlssNrModelWeights(
	const DlssNrExternalPaths& paths,
	DlssNrFailure& failure,
	uint32_t timeoutMs
) noexcept {
	if (FileExistsNonEmpty(paths.modelFilePath)) {
		return true;
	}

	// Custom dev/test DLL overrides without a bundled extractor beside them
	// skip automatic weight extraction (mock runtimes do not need 109 MiB weights).
	const DWORD extractorAttrs = GetFileAttributesW(paths.extractorPath.c_str());
	const bool extractorExists = extractorAttrs != INVALID_FILE_ATTRIBUTES &&
		!(extractorAttrs & FILE_ATTRIBUTE_DIRECTORY);
	if (paths.isOverride && !extractorExists) {
		Logger::Get().Info("External DLSSNR override active without extractor; skipping automatic weight extraction");
		return true;
	}

	static std::mutex processMutex;
	std::scoped_lock localLock(processMutex);

	wil::unique_handle crossProcessMutex(CreateMutexW(nullptr, FALSE, EXTRACT_MUTEX_NAME));
	bool holdsNamedMutex = false;
	if (crossProcessMutex) {
		const DWORD waitResult = WaitForSingleObject(crossProcessMutex.get(), timeoutMs);
		if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED) {
			holdsNamedMutex = true;
		} else {
			const DWORD err = waitResult == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
			failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
				DlssNrCodeKind::Win32, err, "Wait for AMD DLSSNR model extraction lock" };
			Logger::Get().Error(fmt::format("Wait for AMD DLSSNR model extraction lock failed: Win32={}", err));
			return false;
		}
	}
	const auto releaseNamedMutex = wil::scope_exit([&] {
		if (holdsNamedMutex && crossProcessMutex) {
			ReleaseMutex(crossProcessMutex.get());
		}
	});

	// Re-check after acquiring the lock in case another process/thread completed extraction.
	if (FileExistsNonEmpty(paths.modelFilePath)) {
		return true;
	}

	if (!extractorExists) {
		const DWORD err = extractorAttrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_FILE_NOT_FOUND;
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, err,
			"Missing dlssnr_extract_model.exe for first-run AMD model extraction" };
		Logger::Get().Error(fmt::format("AMD DLSSNR extractor missing: {}",
			StrHelper::UTF16ToUTF8(paths.extractorPath.native())));
		return false;
	}

	const DWORD sourceAttrs = GetFileAttributesW(paths.sourceWeightsDllPath.c_str());
	if (sourceAttrs == INVALID_FILE_ATTRIBUTES || (sourceAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
		const DWORD err = sourceAttrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_FILE_NOT_FOUND;
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::LibraryMissing,
			DlssNrCodeKind::Win32, err,
			"Missing nvngx_dlssnr.dll required to extract AMD model weights" };
		Logger::Get().Error(fmt::format("AMD DLSSNR source weights DLL missing: {}",
			StrHelper::UTF16ToUTF8(paths.sourceWeightsDllPath.native())));
		return false;
	}

	std::error_code ec;
	std::filesystem::create_directories(paths.modelDir, ec);
	if (ec) {
		const uint32_t code = static_cast<uint32_t>(ec.value());
		failure = { DlssNrStage::InitializeLibrary,
			code == ERROR_ACCESS_DENIED ? DlssNrReason::AccessDenied : DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, code, "Create AMD DLSSNR writable model cache directory" };
		Logger::Get().Error(fmt::format("Create AMD DLSSNR model cache dir failed ({}): {}",
			code, StrHelper::UTF16ToUTF8(paths.modelDir.native())));
		return false;
	}

	const std::filesystem::path stagingDir = paths.modelDir / fmt::format(
		L".extract-tmp-{}-{}-{}", GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64());
	std::filesystem::create_directories(stagingDir, ec);
	if (ec) {
		const uint32_t code = static_cast<uint32_t>(ec.value());
		failure = { DlssNrStage::InitializeLibrary,
			code == ERROR_ACCESS_DENIED ? DlssNrReason::AccessDenied : DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, code, "Create AMD DLSSNR model extraction staging directory" };
		return false;
	}
	const auto cleanupStaging = wil::scope_exit([&] {
		std::error_code cleanupEc;
		std::filesystem::remove_all(stagingDir, cleanupEc);
	});

	const std::filesystem::path logFilePath = stagingDir / L"extract.log";
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	wil::unique_handle logHandle(CreateFileW(
		logFilePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
		&sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	if (logHandle) {
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdOutput = logHandle.get();
		si.hStdError = logHandle.get();
		si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	}
	PROCESS_INFORMATION pi{};

	std::wstring cmdLine = QuoteCommandLineArg(paths.extractorPath.native()) + L" --only-small-fp8 " +
		QuoteCommandLineArg(paths.sourceWeightsDllPath.native()) + L" " +
		QuoteCommandLineArg(stagingDir.native());
	std::vector<wchar_t> mutableCmdLine(cmdLine.begin(), cmdLine.end());
	mutableCmdLine.push_back(L'\0');

	const auto startedAt = std::chrono::steady_clock::now();
	Logger::Get().Info(fmt::format("Extracting AMD DLSSNR model weights from {} into {}",
		StrHelper::UTF16ToUTF8(paths.sourceWeightsDllPath.native()),
		StrHelper::UTF16ToUTF8(paths.modelDir.native())));

	const BOOL created = CreateProcessW(
		paths.extractorPath.c_str(),
		mutableCmdLine.data(),
		nullptr, nullptr,
		logHandle ? TRUE : FALSE,
		CREATE_NO_WINDOW,
		nullptr,
		paths.runtimeDir.c_str(),
		&si, &pi);
	logHandle.reset();

	if (!created) {
		const DWORD err = GetLastError();
		failure = { DlssNrStage::InitializeLibrary,
			err == ERROR_ACCESS_DENIED ? DlssNrReason::AccessDenied : DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, err, "Launch dlssnr_extract_model.exe" };
		Logger::Get().Error(fmt::format("Launch dlssnr_extract_model.exe failed: Win32={}", err));
		return false;
	}

	wil::unique_handle procHandle(pi.hProcess);
	wil::unique_handle threadHandle(pi.hThread);

	const DWORD waitResult = WaitForSingleObject(procHandle.get(), timeoutMs);
	if (waitResult == WAIT_TIMEOUT) {
		TerminateProcess(procHandle.get(), ERROR_TIMEOUT);
		WaitForSingleObject(procHandle.get(), 5000);
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, ERROR_TIMEOUT, "dlssnr_extract_model.exe timed out" };
		Logger::Get().Error(fmt::format("dlssnr_extract_model.exe timed out after {} ms", timeoutMs));
		return false;
	}
	if (waitResult != WAIT_OBJECT_0) {
		const DWORD err = GetLastError();
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, err, "Wait for dlssnr_extract_model.exe" };
		return false;
	}

	DWORD exitCode = 1;
	if (!GetExitCodeProcess(procHandle.get(), &exitCode) || exitCode != 0) {
		const std::string output = ReadLogSnippet(logFilePath);
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, exitCode,
			output.empty() ? "dlssnr_extract_model.exe failed"
				: fmt::format("dlssnr_extract_model.exe failed: {}", output) };
		Logger::Get().Error(fmt::format("dlssnr_extract_model.exe exited with {}: {}", exitCode, output));
		return false;
	}

	const std::filesystem::path stagedPrimary = stagingDir / AMD_PRIMARY_MODEL_FILE;
	if (!FileExistsNonEmpty(stagedPrimary)) {
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, ERROR_FILE_NOT_FOUND,
			"dlssnr_extract_model.exe completed without producing CC_SMALL_FP8.bin" };
		Logger::Get().Error("dlssnr_extract_model.exe succeeded but CC_SMALL_FP8.bin is missing");
		return false;
	}

	if (!MoveFileExW(stagedPrimary.c_str(), paths.modelFilePath.c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		const DWORD err = GetLastError();
		failure = { DlssNrStage::InitializeLibrary,
			err == ERROR_ACCESS_DENIED ? DlssNrReason::AccessDenied : DlssNrReason::ModelExtractFailed,
			DlssNrCodeKind::Win32, err, "Commit extracted CC_SMALL_FP8.bin atomically" };
		Logger::Get().Error(fmt::format("Atomic commit of CC_SMALL_FP8.bin failed: Win32={}", err));
		return false;
	}

	// If the extractor also generated CC_SILVER_AARDWOLD.bin, commit it atomically too.
	const std::filesystem::path stagedSecondary = stagingDir / AMD_SECONDARY_MODEL_FILE;
	if (FileExistsNonEmpty(stagedSecondary)) {
		const std::filesystem::path finalSecondary = paths.modelDir / AMD_SECONDARY_MODEL_FILE;
		MoveFileExW(stagedSecondary.c_str(), finalSecondary.c_str(),
			MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
	}

	const double elapsedMs = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - startedAt).count();
	std::error_code sizeEc;
	const uint64_t bytes = std::filesystem::file_size(paths.modelFilePath, sizeEc);
	Logger::Get().Info(fmt::format("AMD DLSSNR model extraction completed: {} ({} bytes, {:.1f} ms)",
		StrHelper::UTF16ToUTF8(paths.modelFilePath.native()), bytes, elapsedMs));
	return true;
}

std::string DescribeExternalDlssNrEnvironment(
	const std::filesystem::path& applicationDirectory
) {
	const DlssNrExternalPaths paths = ResolveExternalDlssNrPaths(applicationDirectory);
	return fmt::format(
		"Requested External DLSSNR DLL (on disk): {} / FileVersion: {}\nExternal DLSSNR model cache: {} (present={})",
		StrHelper::UTF16ToUTF8(paths.dllPath.native()),
		QueryFileVersionString(paths.dllPath),
		StrHelper::UTF16ToUTF8(paths.modelFilePath.native()),
		FileExistsNonEmpty(paths.modelFilePath) ? "yes" : "no");
}

#ifdef MP_ENABLE_DLSSNR

DlssNrExternalSession::~DlssNrExternalSession() {
	_Shutdown();
}

std::shared_ptr<DlssNrExternalSession> DlssNrExternalSession::Acquire(
	DeviceResources& resources,
	const std::filesystem::path& applicationDirectory,
	DlssNrFailure& failure,
	std::string& libraryInfo
) noexcept {
	if (NgxRuntimeGuard::IsFaulted()) {
		failure = DlssNrApiFailure(DlssNrStage::InitializeLibrary,
			NgxRuntimeGuard::FaultCode() == ERROR_INVALID_STATE ? DlssNrCodeKind::Win32 : DlssNrCodeKind::Seh,
			NgxRuntimeGuard::FaultCode(), "NGX process protection");
		Logger::Get().Error("External DLSSNR initialization blocked after an earlier fault; restart Magpie");
		return nullptr;
	}

	DXGI_ADAPTER_DESC1 adapterDesc{};
	const DlssNrAdapterKind kind = ClassifyDlssNrAdapter(resources.GetGraphicsAdapter(), &adapterDesc);
	if (kind == DlssNrAdapterKind::Unknown) {
		failure = { DlssNrStage::Initialize, DlssNrReason::UnsupportedAdapter,
			DlssNrCodeKind::None, 0, "Graphics adapter descriptor unavailable" };
		return nullptr;
	}

	const DlssNrExternalPaths paths = ResolveExternalDlssNrPaths(applicationDirectory);
	if (IsDisallowedExternalDlssNrPath(paths.dllPath, applicationDirectory)) {
		failure = { DlssNrStage::LoadLibrary, DlssNrReason::Compatibility,
			DlssNrCodeKind::None, 0,
			"Refused to load NVIDIA nvngx_dlssnr.dll on a non-NVIDIA adapter" };
		Logger::Get().Error(fmt::format(
			"External DLSSNR refused disallowed NVIDIA DLL path: {}",
			StrHelper::UTF16ToUTF8(paths.dllPath.native())));
		return nullptr;
	}

	const std::wstring normalizedDll = NormalizePathKey(paths.dllPath);

	std::scoped_lock lock(g_externalSessionMutex);
	if (auto existing = g_externalSession.lock()) {
		if (existing->_adapterLuid.HighPart == adapterDesc.AdapterLuid.HighPart &&
			existing->_adapterLuid.LowPart == adapterDesc.AdapterLuid.LowPart &&
			existing->_normalizedDllPath == normalizedDll) {
			libraryInfo = existing->_libraryInfo;
			return existing;
		}
		failure = { DlssNrStage::InitializeLibrary, DlssNrReason::Compatibility,
			DlssNrCodeKind::None, 0,
			"External DLSSNR runtime is already active on another device or DLL" };
		Logger::Get().Error("External DLSSNR runtime is active on another device or DLL");
		return nullptr;
	}

	auto session = std::make_shared<DlssNrExternalSession>();
	if (!session->_Initialize(resources, applicationDirectory, paths, adapterDesc, failure)) {
		libraryInfo = session->_libraryInfo;
		return nullptr;
	}
	g_externalSession = session;
	libraryInfo = session->_libraryInfo;
	return session;
}

bool DlssNrExternalSession::_Initialize(
	DeviceResources& resources,
	const std::filesystem::path& applicationDirectory,
	const DlssNrExternalPaths& paths,
	const DXGI_ADAPTER_DESC1& adapterDesc,
	DlssNrFailure& failure
) noexcept {
	_adapterLuid = adapterDesc.AdapterLuid;
	_normalizedDllPath = NormalizePathKey(paths.dllPath);

	// 1. Check DLL presence BEFORE LoadLibraryExW so missing files classify as LibraryMissing.
	const DWORD attributes = GetFileAttributesW(paths.dllPath.c_str());
	const DWORD pathError = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
	if (attributes == INVALID_FILE_ATTRIBUTES &&
		(pathError == ERROR_FILE_NOT_FOUND || pathError == ERROR_PATH_NOT_FOUND)) {
		failure = { DlssNrStage::LoadLibrary, DlssNrReason::LibraryMissing,
			DlssNrCodeKind::Win32, pathError, "GetFileAttributesW(dlssnr_core.dll)" };
		Logger::Get().Error(fmt::format("External DLSSNR library not found: {}",
			StrHelper::UTF16ToUTF8(paths.dllPath.native())));
		return false;
	}

	// 2. Ensure extracted model weights exist BEFORE LoadLibraryExW (dlssnr_core.dll
	//    runs configure_network() in DllMain on attach).
	if (!EnsureExternalDlssNrModelWeights(paths, failure)) {
		return false;
	}

	// 3. Configure runtime asset/model/cache directory env vars before DllMain runs.
	if (!paths.cacheDir.empty()) {
		std::error_code cacheEc;
		std::filesystem::create_directories(paths.cacheDir, cacheEc);
	}
	if (ReadEnvString(AMD_SHADER_DIR_ENV).empty() && !paths.runtimeDir.empty()) {
		SetEnvironmentVariableW(AMD_SHADER_DIR_ENV, paths.runtimeDir.c_str());
	}
	if (ReadEnvString(AMD_MODEL_DIR_ENV).empty() && !paths.modelDir.empty()) {
		SetEnvironmentVariableW(AMD_MODEL_DIR_ENV, paths.modelDir.c_str());
	}
	if (ReadEnvString(AMD_CACHE_DIR_ENV).empty() && !paths.cacheDir.empty()) {
		SetEnvironmentVariableW(AMD_CACHE_DIR_ENV, paths.cacheDir.c_str());
	}

	// 4. Create standalone ID3D12Device directly — completely bypassing nvsdk_ngx_s.lib.
	HRESULT hr = D3D12CreateDevice(
		resources.GetGraphicsAdapter(), D3D_FEATURE_LEVEL_11_0,
		IID_PPV_ARGS(_device12.put()));
	if (FAILED(hr)) {
		failure = DlssNrApiFailure(DlssNrStage::Initialize, DlssNrCodeKind::HResult,
			static_cast<uint32_t>(hr), "D3D12CreateDevice(External DLSSNR)");
		Logger::Get().ComError("Create standalone D3D12 device for external DLSSNR failed", hr);
		return false;
	}

	// 5. Load external NGX DLL cleanly without any IAT hook.
	_module = LoadLibraryExW(
		paths.dllPath.c_str(), nullptr,
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!_module) {
		const DWORD code = GetLastError();
		failure = DlssNrApiFailure(DlssNrStage::LoadLibrary, DlssNrCodeKind::Win32,
			code, "LoadLibraryExW(dlssnr_core.dll)");
		if (failure.reason == DlssNrReason::Unknown) {
			failure.reason = DlssNrReason::LibraryLoadFailed;
		}
		Logger::Get().Error(fmt::format("Load external DLSSNR DLL failed (Win32={}): {}",
			code, StrHelper::UTF16ToUTF8(paths.dllPath.native())));
		return false;
	}

	_libraryInfo = DescribeLoadedExternalModule(_module, adapterDesc);
	Logger::Get().Info(_libraryInfo);

	_initExt = GetExport<InitExtFn>(_module, "NVSDK_NGX_D3D12_Init_Ext");
	_shutdown1 = GetExport<Shutdown1Fn>(_module, "NVSDK_NGX_D3D12_Shutdown1");
	_allocateParameters = GetExport<AllocateParametersFn>(_module, "NVSDK_NGX_D3D12_AllocateParameters");
	_destroyParameters = GetExport<DestroyParametersFn>(_module, "NVSDK_NGX_D3D12_DestroyParameters");
	_createFeature = GetExport<CreateFeatureFn>(_module, "NVSDK_NGX_D3D12_CreateFeature");
	_evaluateFeature = GetExport<EvaluateFeatureFn>(_module, "NVSDK_NGX_D3D12_EvaluateFeature");
	_releaseFeature = GetExport<ReleaseFeatureFn>(_module, "NVSDK_NGX_D3D12_ReleaseFeature");
	if (!_initExt || !_shutdown1 || !_allocateParameters || !_destroyParameters ||
		!_createFeature || !_evaluateFeature || !_releaseFeature) {
		failure = { DlssNrStage::LoadLibrary, DlssNrReason::MissingExports,
			DlssNrCodeKind::None, 0, "Resolve required external NGX D3D12 exports" };
		Logger::Get().Error("External DLSSNR DLL exports are incomplete");
		return false;
	}

	// DLSSNR-AMD's dlssnr_core.dll patches process-wide D3D12 COM vtables inside
	// CreateFeature without unhooking them in Shutdown1 or DLL_PROCESS_DETACH.
	// Permanently pin it in-process so FreeLibrary balances refcounts cleanly
	// without unmapping code pages referenced by live D3D12 vtables.
	if (const FARPROC hookExport = GetProcAddress(_module, AMD_D3D12_HOOK_EXPORT_NAME)) {
		HMODULE pinned = nullptr;
		if (GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			reinterpret_cast<LPCWSTR>(hookExport), &pinned)) {
			Logger::Get().Info(
				"Pinned external DLSSNR DLL in-process (exports NR_OrigD3D12DeviceCreateCL)");
		} else {
			_retainModule = true;
			Logger::Get().Win32Error(
				"Pin external DLSSNR DLL failed; retaining module handle to protect D3D12 vtables");
		}
	}

	// 6. Initialize external NGX runtime under SEH guard.
	DWORD sehCode = 0;
	const NVSDK_NGX_Result result = NgxRuntimeGuard::Invoke([&]() {
		return _initExt(
			EXTERNAL_APPLICATION_ID,
			applicationDirectory.c_str(),
			_device12.get(),
			NVSDK_NGX_Version_API,
			nullptr);
	}, NVSDK_NGX_Result_FAIL_PlatformError, &sehCode);

	if (sehCode || !NgxSucceeded(result)) {
		failure = DlssNrApiFailure(DlssNrStage::InitializeLibrary,
			sehCode ? DlssNrCodeKind::Seh : DlssNrCodeKind::Ngx,
			sehCode ? sehCode : static_cast<uint32_t>(result),
			"External NVSDK_NGX_D3D12_Init_Ext");
		Logger::Get().Error(fmt::format(
			"External DLSSNR Init_Ext failed: result={:#x} SEH={:#x}",
			static_cast<uint32_t>(result), sehCode));
		return false;
	}
	_initialized = true;

	hr = _device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_evaluateFence.put()));
	if (FAILED(hr)) {
		failure = DlssNrApiFailure(DlssNrStage::Initialize, DlssNrCodeKind::HResult,
			static_cast<uint32_t>(hr), "Create external DLSSNR Evaluate order fence");
		return false;
	}

	Logger::Get().Info(fmt::format("External DLSSNR runtime initialized (adapter {:04X}:{:04X})",
		adapterDesc.VendorId, adapterDesc.DeviceId));
	return true;
}

bool DlssNrExternalSession::AllocateParameters(
	NVSDK_NGX_Parameter** out,
	DlssNrFailure& failure
) noexcept {
	if (!_initialized || !_allocateParameters || !out) {
		failure = { DlssNrStage::CreateFeature, DlssNrReason::Unknown,
			DlssNrCodeKind::None, 0, "External AllocateParameters not initialized" };
		return false;
	}
	*out = nullptr;
	DWORD sehCode = 0;
	const NVSDK_NGX_Result result = NgxRuntimeGuard::Invoke([&]() {
		return _allocateParameters(out);
	}, NVSDK_NGX_Result_FAIL_PlatformError, &sehCode);
	if (sehCode || !NgxSucceeded(result) || !*out) {
		failure = DlssNrApiFailure(DlssNrStage::CreateFeature,
			sehCode ? DlssNrCodeKind::Seh : DlssNrCodeKind::Ngx,
			sehCode ? sehCode : static_cast<uint32_t>(result),
			"External NVSDK_NGX_D3D12_AllocateParameters");
		Logger::Get().Error(fmt::format(
			"External DLSSNR AllocateParameters failed: result={:#x} SEH={:#x}",
			static_cast<uint32_t>(result), sehCode));
		return false;
	}
	return true;
}

bool DlssNrExternalSession::DestroyParameters(NVSDK_NGX_Parameter* parameters) noexcept {
	if (!parameters) return true;
	if (!_destroyParameters) return false;
	DWORD sehCode = 0;
	const NVSDK_NGX_Result result = NgxRuntimeGuard::Invoke([&]() {
		return _destroyParameters(parameters);
	}, NVSDK_NGX_Result_FAIL_PlatformError, &sehCode);
	if (sehCode || !NgxSucceeded(result)) {
		Logger::Get().Warn(fmt::format(
			"External DLSSNR DestroyParameters failed: result={:#x} SEH={:#x}",
			static_cast<uint32_t>(result), sehCode));
		return false;
	}
	return true;
}

void DlssNrExternalSession::_Shutdown() noexcept {
	if (_initialized && _shutdown1 && _device12 && !NgxRuntimeGuard::IsFaulted()) {
		DWORD sehCode = 0;
		const NVSDK_NGX_Result result = NgxRuntimeGuard::Invoke([&]() {
			return _shutdown1(_device12.get());
		}, NVSDK_NGX_Result_FAIL_PlatformError, &sehCode);
		if (sehCode || !NgxSucceeded(result)) {
			Logger::Get().Warn(fmt::format(
				"External DLSSNR Shutdown1 failed: result={:#x} SEH={:#x}",
				static_cast<uint32_t>(result), sehCode));
			NgxRuntimeGuard::MarkShutdownFailed();
		} else {
			Logger::Get().Info("External DLSSNR Shutdown1 completed");
		}
		_initialized = false;
	}

	if (NgxRuntimeGuard::IsFaulted()) {
		(void)_evaluateFence.detach();
		(void)_device12.detach();
		if (_module) {
			Logger::Get().Warn("External DLSSNR DLL retained after runtime fault");
			_module = nullptr;
		}
		return;
	}

	_evaluateFence = nullptr;
	_device12 = nullptr;
	if (_module) {
		if (_retainModule) {
			Logger::Get().Warn("External DLSSNR DLL retained (module pin fallback)");
		} else if (!FreeLibrary(_module)) {
			Logger::Get().Win32Error("Release external DLSSNR DLL failed");
		}
		_module = nullptr;
	}
}

#endif

}
