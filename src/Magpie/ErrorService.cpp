#include "pch.h"
#include "ErrorService.h"
#include "App.h"
#include "CommonSharedConstants.h"
#include "Logger.h"
#include "StrHelper.h"
#include "ToastService.h"
#include "Win32Helper.h"
#include "AdaptersService.h"
#include "AppSettings.h"
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace Magpie {

static const wchar_t* MessageKey(ScalingError error) noexcept {
	switch (error) {
	case ScalingError::InvalidScalingMode: return L"Message_InvalidScalingMode";
	case ScalingError::TouchSupport: return L"Message_TouchSupport";
	case ScalingError::Windowed3DGameMode: return L"Message_Windowed3DGameMode";
	case ScalingError::WindowedDesktopDuplication: return L"Message_WindowedDesktopDuplication";
	case ScalingError::InvalidSourceWindow: return L"Message_InvalidSourceWindow";
	case ScalingError::Maximized: return L"Message_Maximized";
	case ScalingError::WindowIntegrityQueryFailed: return L"Message_WindowIntegrityQueryFailed";
	case ScalingError::DlssNrStopped: return L"Message_DlssNrStopped";
	case ScalingError::LowIntegrityLevel: return L"Message_LowIntegrityLevel";
	case ScalingError::InvalidCropping: return L"Message_InvalidCropping";
	case ScalingError::BannedInWindowedMode: return L"Message_BannedInWindowedMode";
	case ScalingError::ScalingFailedGeneral: return L"Message_ScalingFailedGeneral";
	case ScalingError::CaptureFailed: return L"Message_CaptureFailed";
	case ScalingError::HdrComponentExpectedHdr: return L"Message_HdrComponentExpectedHdr";
	case ScalingError::HdrComponentExpectedSdr: return L"Message_HdrComponentExpectedSdr";
	case ScalingError::HdrComponentMissingPair: return L"Message_HdrComponentMissingPair";
	case ScalingError::HdrComponentInvalidParameters: return L"Message_HdrComponentInvalidParameters";
	case ScalingError::HdrCaptureRequired: return L"Message_HdrCaptureRequired";
	case ScalingError::HdrDisplayRequired: return L"Message_HdrDisplayRequired";
	case ScalingError::HdrCaptureMethodRequired: return L"Message_HdrCaptureMethodRequired";
	case ScalingError::RtxHdrUnavailable: return L"Message_RtxHdrUnavailable";
	case ScalingError::CaptureMethodUnavailable: return L"Message_CaptureMethodUnavailable";
	case ScalingError::CreateFenceFailed: return L"Message_CreateFenceFailed";
	case ScalingError::NvidiaVsrPathUnsupported: return L"Message_NvidiaVsrPathUnsupported";
	case ScalingError::OpticalFlowProviderUnavailable: return L"Message_OpticalFlowProviderUnavailable";
	case ScalingError::NvidiaOpticalFlowUnsupported: return L"Message_NvidiaOpticalFlowUnsupported";
	case ScalingError::NvidiaOpticalFlowQualityUnsupported: return L"Message_NvidiaOpticalFlowQualityUnsupported";
	case ScalingError::AmdOpticalFlowUnsupported: return L"Message_AmdOpticalFlowUnsupported";
	case ScalingError::OpticalFlowInteropFailed: return L"Message_OpticalFlowInteropFailed";
	case ScalingError::ConflictingFrameGenerationEffects: return L"Message_ConflictingFrameGenerationEffects";
	case ScalingError::XeSSMfgOpticalFlowUnsupported: return L"Message_XeSSMfgOpticalFlowUnsupported";
	case ScalingError::XeSSMfgCompatibilityUnavailable: return L"Message_XeSSMfgCompatibilityUnavailable";
	case ScalingError::XeSSMfgUnsupported: return L"Message_XeSSMfgUnsupported";
	case ScalingError::XeSSMfgMultiplierUnsupported: return L"Message_XeSSMfgMultiplierUnsupported";
	case ScalingError::ScalingModeNotSelected: return L"Message_ScalingModeNotSelected";
	case ScalingError::ScalingModeEmpty: return L"Message_ScalingModeEmpty";
	case ScalingError::ScalingModeUnknownEffect: return L"Message_ScalingModeUnknownEffect";
	case ScalingError::GraphicsDeviceInitFailed: return L"Message_GraphicsDeviceInitFailed";
	case ScalingError::PresentationInitFailed: return L"Message_PresentationInitFailed";
	case ScalingError::FSR3FGEffectChainUnsupported: return L"Message_FSR3FGEffectChainUnsupported";
	case ScalingError::FSR3FGHdrUnsupported: return L"Message_FSR3FGHdrUnsupported";
	case ScalingError::EffectCompileFailed: return L"Message_EffectCompileFailed";
	case ScalingError::EffectResourceFailed: return L"Message_EffectResourceFailed";
	case ScalingError::NativeEffectInitFailed: return L"Message_NativeEffectInitFailed";
	case ScalingError::FrameGenerationInitFailed: return L"Message_FrameGenerationInitFailed";
	case ScalingError::OverlayInitFailed: return L"Message_OverlayInitFailed";
	case ScalingError::SharedTextureOpenFailed: return L"Message_SharedTextureOpenFailed";
	case ScalingError::DlssNrUnavailable: return L"Message_DlssNrUnavailable";
	case ScalingError::FrameGenerationDisabled: return L"Message_FrameGenerationDisabled";
	case ScalingError::ConfigurationWriteFailed: return L"Message_ConfigurationWriteFailed";
	case ScalingError::EffectParameterConflict: return L"Message_EffectParameterConflict";
	case ScalingError::EffectParameterLiveFailed: return L"Message_EffectParameterLiveFailed";
	case ScalingError::ScreenshotDirectoryFailed: return L"Message_ScreenshotDirectoryFailed";
	case ScalingError::ScreenshotEncodeFailed: return L"Message_ScreenshotEncodeFailed";
	case ScalingError::ScreenshotWriteFailed: return L"Message_ScreenshotWriteFailed";
	case ScalingError::ScreenshotReadbackFailed: return L"Message_ScreenshotReadbackFailed";
	case ScalingError::SourceWindowClosed: return L"Message_SourceWindowClosed";
	case ScalingError::SourceWindowUnresponsive: return L"Message_SourceWindowUnresponsive";
	case ScalingError::SourceWindowTooSmall: return L"Message_SourceWindowTooSmall";
	case ScalingError::SourceWindowOffscreen: return L"Message_SourceWindowOffscreen";
	case ScalingError::SourceWindowUnsupported: return L"Message_SourceWindowUnsupported";
	case ScalingError::SourceWindowGeometryFailed: return L"Message_SourceWindowGeometryFailed";
	case ScalingError::ScalingAlreadyActive: return L"Message_ScalingAlreadyActive";
	case ScalingError::ScalingWindowCreationFailed: return L"Message_ScalingWindowCreationFailed";
	case ScalingError::DisplayLayoutFailed: return L"Message_DisplayLayoutFailed";
	case ScalingError::DisplayCaptureTargetUnavailable: return L"Message_DisplayCaptureTargetUnavailable";
	case ScalingError::DisplayCaptureExclusionFailed: return L"Message_DisplayCaptureExclusionFailed";
	case ScalingError::ImportReadFailed: return L"Message_ImportReadFailed";
	case ScalingError::ImportEmpty: return L"Message_ImportEmpty";
	case ScalingError::ImportInvalidJson: return L"Message_ImportInvalidJson";
	case ScalingError::ImportWrongFileType: return L"Message_ImportWrongFileType";
	case ScalingError::ImportIncompatible: return L"Message_ImportIncompatible";
	case ScalingError::ExportWriteFailed: return L"Message_ExportWriteFailed";
	case ScalingError::FileDialogFailed: return L"Message_FileDialogFailed";
	case ScalingError::PassThroughUnavailable: return L"Message_PassThroughUnavailable";
	case ScalingError::NgxRestartRequired: return L"Message_NgxRestartRequired";
	case ScalingError::ScreenshotIntermediateEncodeFailed: return L"Message_ScreenshotIntermediateEncodeFailed";
	case ScalingError::ConfigurationRecoveredBackup: return L"Message_ConfigurationRecoveredBackup";
	case ScalingError::ConfigurationRecoveredPartial: return L"Message_ConfigurationRecoveredPartial";
	case ScalingError::ConfigurationRepaired: return L"Message_ConfigurationRepaired";
	case ScalingError::ConfigurationResetDefaults: return L"Message_ConfigurationResetDefaults";
	case ScalingError::DuplicateScalingModeNames: return L"Message_DuplicateScalingModeNames";
	default: return L"Message_ScalingFailedGeneral";
	}
}

static std::filesystem::path IssueRecordPath() {
	return AppSettings::Get().ConfigDir() / L"last-issue.json";
}

static std::wstring TrimWide(std::wstring_view value) {
	const auto first = value.find_first_not_of(L" \t\r\n");
	if (first == std::wstring_view::npos) return {};
	const auto last = value.find_last_not_of(L" \t\r\n");
	return std::wstring(value.substr(first, last - first + 1));
}

static std::pair<std::wstring, std::wstring> SplitHeadlineAndSteps(std::wstring_view raw) {
	std::wstring text = TrimWide(raw);
	if (text.empty()) return {};
	if (const auto newline = text.find(L'\n'); newline != std::wstring::npos) {
		return {
			TrimWide(std::wstring_view(text).substr(0, newline)),
			TrimWide(std::wstring_view(text).substr(newline + 1))
		};
	}
	const auto chineseEnd = text.find(L'。');
	const auto englishEnd = text.find(L". ");
	const auto sentenceEnd = (std::min)(chineseEnd, englishEnd);
	if (sentenceEnd != std::wstring::npos) {
		const size_t splitAt = sentenceEnd + 1;
		return {
			TrimWide(std::wstring_view(text).substr(0, splitAt)),
			TrimWide(std::wstring_view(text).substr(splitAt))
		};
	}
	return { std::move(text), {} };
}

void ErrorService::Initialize() noexcept {
	try {
		const auto path = IssueRecordPath();
		std::error_code ec;
		const auto size = std::filesystem::file_size(path, ec);
		if (ec || size > 128 * 1024) return;
		std::string json;
		if (!Win32Helper::ReadTextFile(path.c_str(), json)) return;
		rapidjson::Document doc;
		doc.Parse(json.data(), json.size());
		if (!doc.IsObject() || !doc.HasMember("summary") || !doc["summary"].IsString() ||
			!doc.HasMember("details") || !doc["details"].IsString()) return;
		const auto loader = winrt::ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		const std::wstring previousPrefix(loader.GetString(L"ErrorDetails_PreviousRunHint"));
		_summary = winrt::hstring(fmt::format(fmt::runtime(std::wstring_view(loader.GetString(L"ErrorDetails_PreviousRun"))),
			StrHelper::UTF8ToUTF16(doc["summary"].GetString())));
		_details = winrt::hstring(previousPrefix + L"\n\n" +
			StrHelper::UTF8ToUTF16(doc["details"].GetString()));
		if (doc.HasMember("headline") && doc["headline"].IsString()) {
			_headline = winrt::hstring(fmt::format(fmt::runtime(std::wstring_view(loader.GetString(L"ErrorDetails_PreviousRun"))),
				StrHelper::UTF8ToUTF16(doc["headline"].GetString())));
		} else {
			_headline = _summary;
		}
		if (doc.HasMember("steps") && doc["steps"].IsString()) {
			const std::wstring storedSteps = StrHelper::UTF8ToUTF16(doc["steps"].GetString());
			_steps = winrt::hstring(storedSteps.empty() ? previousPrefix : previousPrefix + L"\n\n" + storedSteps);
		} else {
			_steps = winrt::hstring(previousPrefix);
		}
		if (doc.HasMember("technicalDetails") && doc["technicalDetails"].IsString()) {
			_technicalDetails = winrt::hstring(StrHelper::UTF8ToUTF16(doc["technicalDetails"].GetString()));
		} else {
			_technicalDetails = winrt::hstring(StrHelper::UTF8ToUTF16(doc["details"].GetString()));
		}
		// Never replay actions for a previous run: unsaved drafts and profiles may have changed.
		_action = IssueAction::None;
		_isInformational = true;
		_isIssueVisible = true;
		++_revision;
	} catch (...) {
		Logger::Get().Warn("Unable to restore last diagnostic record");
	}
}

void ErrorService::_Persist() noexcept {
	try {
		rapidjson::StringBuffer json;
		rapidjson::Writer<rapidjson::StringBuffer> writer(json);
		writer.StartObject();
		const std::string summary = StrHelper::UTF16ToUTF8(_summary);
		const std::string headline = StrHelper::UTF16ToUTF8(_headline);
		const std::string steps = StrHelper::UTF16ToUTF8(_steps);
		const std::string technicalDetails = StrHelper::UTF16ToUTF8(_technicalDetails);
		const std::string details = StrHelper::UTF16ToUTF8(_details);
		writer.Key("summary"); writer.String(summary.c_str(), static_cast<rapidjson::SizeType>(summary.size()));
		writer.Key("headline"); writer.String(headline.c_str(), static_cast<rapidjson::SizeType>(headline.size()));
		writer.Key("steps"); writer.String(steps.c_str(), static_cast<rapidjson::SizeType>(steps.size()));
		writer.Key("technicalDetails"); writer.String(technicalDetails.c_str(), static_cast<rapidjson::SizeType>(technicalDetails.size()));
		writer.Key("details"); writer.String(details.c_str(), static_cast<rapidjson::SizeType>(details.size()));
		writer.EndObject();
		const auto path = IssueRecordPath();
		const auto temporary = std::filesystem::path(path.native() + L".tmp");
		if (Win32Helper::WriteTextFile(temporary.c_str(), { json.GetString(), json.GetLength() })) {
			MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
		}
	} catch (...) {
		// A diagnostic write failure must not replace the user's original problem.
	}
}

void ErrorService::ConfigurationSaved(uint64_t saveRevision, uint64_t submittedIssueRevision) noexcept {
	winrt::Magpie::implementation::App::Get().Dispatcher().TryEnqueue([this, saveRevision, submittedIssueRevision] {
		if (!_saveOutcomes.Record(saveRevision, true)) return;
		// A failure may have reached the UI after this successful save was submitted.
		// Compare save versions as well as the issue snapshot, and preserve unrelated issues.
		if (_saveOutcomes.ResolvesCurrentIssue(saveRevision, submittedIssueRevision, _revision, _action)) {
			SavedSuccessfully(_revision);
		}
	});
}

void ErrorService::SavedSuccessfully(uint64_t issueRevision) noexcept {
	if (_revision != issueRevision || _action != IssueAction::RetrySave) return;
	try {
		const auto loader = winrt::ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		_summary = loader.GetString(L"ErrorDetails_SaveSucceeded");
		_headline = _summary;
		_steps = {};
		_isInformational = true;
		_details = winrt::hstring(std::wstring(_summary) + L"\n\n" + std::wstring(_details));
		_action = IssueAction::None;
		++_revision;
		_Persist();
		Changed.Invoke();
	} catch (...) {}
}

void ErrorService::DismissIssue() {
	if (!_isIssueVisible) return;
	_isIssueVisible = false;
	Changed.Invoke();
}

void ErrorService::BeginScalingSession(std::shared_ptr<DlssNrSessionState> session, IssueContext context) {
	_dlssNrSession = std::move(session);
	_dlssNrContext = std::move(context);
	Changed.Invoke();
}

void ErrorService::DlssNrStatusChanged(uint32_t runId, uint32_t index, const DlssNrStatus& status, IssueContext context) {
	context.runId = runId;
	context.effectIndex = index;
	context.dlssNrStatus = status;
	winrt::Magpie::implementation::App::Get().Dispatcher().TryEnqueue([this, context = std::move(context)] {
		if (context.dlssNrSession != _dlssNrSession || !_dlssNrSession) return;
		const auto current = _dlssNrSession->Read();
		if (current.runId != context.runId) return;
		Changed.Invoke();
		if (context.effectIndex >= current.effects.size() || !context.dlssNrStatus->Failed()) return;
		const auto& status = current.effects[context.effectIndex];
		if (!status.Failed() || status.failure != context.dlssNrStatus->failure) return;
		Report(status.state == DlssNrState::Stopped ? ScalingError::DlssNrStopped : ScalingError::DlssNrUnavailable,
			{}, nullptr, 0, context);
	});
}

std::wstring ErrorService::DlssNrSummary() const {
	if (!_dlssNrSession) return {};
	const auto loader = winrt::ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto snapshot = _dlssNrSession->Read();
	std::wstring text;
	for (size_t i = 0; i < snapshot.effects.size() && i < _dlssNrContext.effectNames.size(); ++i) {
		if (_dlssNrContext.effectNames[i] != L"DLSSNR\\DLSSNR_AI_Filter") continue;
		const auto& status = snapshot.effects[i];
		if (!text.empty()) text += L"\n\n";
		text += fmt::format(L"{} / #{} DLSSNR: {}", _dlssNrContext.scalingModeName, i + 1,
			std::wstring(loader.GetString(DlssNrStateKey(status.state))));
		if (status.Failed()) {
			text += L"\n" + std::wstring(loader.GetString(DlssNrReasonKey(status.failure.reason)));
			text += L"\n" + std::wstring(loader.GetString(DlssNrAdviceKey(status)));
		}
	}
	return text;
}

void ErrorService::Report(ScalingError error, std::string context, HWND target,
	uint32_t systemError, IssueContext issueContext, uint64_t saveRevision) noexcept {
	if (error == ScalingError::NoError) return;
	try {
		const auto diagnostic = fmt::format("Diagnostic MP-{:03}: system={} context={}",
			static_cast<int>(error), systemError, context);
		if (IsRecoveryNotice(error) || error == ScalingError::DuplicateScalingModeNames) Logger::Get().Info(diagnostic);
		else Logger::Get().Error(diagnostic);
		Logger::Get().Flush();
		winrt::Magpie::implementation::App::Get().Dispatcher().TryEnqueue([this, error, context = std::move(context), target, systemError,
			issueContext = std::move(issueContext), saveRevision]() mutable {
			try {
				// A late renderer completion must not replace a newer session's issue.
				if (issueContext.dlssNrSession) {
					if (issueContext.dlssNrSession != _dlssNrSession) return;
					const auto snapshot = issueContext.dlssNrSession->Read();
					if (issueContext.runId && issueContext.runId != snapshot.runId) return;
					if (error == ScalingError::DlssNrUnavailable || error == ScalingError::DlssNrStopped || error == ScalingError::NgxRestartRequired) {
						if (issueContext.effectIndex == UINT32_MAX) {
							for (uint32_t i = 0; i < snapshot.effects.size(); ++i) if (snapshot.effects[i].Failed()) { issueContext.effectIndex = i; break; }
						}
						if (issueContext.effectIndex < snapshot.effects.size()) {
							const auto& status = snapshot.effects[issueContext.effectIndex];
							if (!status.Failed() || (issueContext.dlssNrStatus && status.failure != issueContext.dlssNrStatus->failure)) return;
							issueContext.dlssNrStatus = status;
						}
					}
				}
				if (error == ScalingError::ConfigurationWriteFailed && saveRevision) {
					if (!_saveOutcomes.Record(saveRevision, false)) return;
				}
				const auto loader = winrt::ResourceLoader::GetForViewIndependentUse(
					CommonSharedConstants::APP_RESOURCE_MAP_ID);
				if (IsRecoveryNotice(error)) {
					_startupRecoveryDetails = std::wstring(loader.GetString(MessageKey(error))) + L"\n" + StrHelper::UTF8ToUTF16(context);
					if (_action == IssueAction::RetrySave) {
						_details = winrt::hstring(std::wstring(_details) + L"\n\n" + _startupRecoveryDetails);
						_Persist();
						Changed.Invoke();
						return;
					}
				}
				const auto now = std::chrono::steady_clock::now();
				const bool repeated = _lastError == error && _lastContext == context &&
					_lastSystemError == systemError && _issueContext.profileName == issueContext.profileName &&
					_issueContext.scalingModeName == issueContext.scalingModeName &&
					_issueContext.dlssNrSession == issueContext.dlssNrSession &&
					_issueContext.effectIndex == issueContext.effectIndex && _issueContext.dlssNrStatus == issueContext.dlssNrStatus;
				_repeatCount = repeated ? _repeatCount + 1 : 1;
				_lastError = error;
				_lastContext = context;
				_lastSystemError = systemError;
				_issueContext = issueContext;
				_isInformational = IsRecoveryNotice(error) || error == ScalingError::DuplicateScalingModeNames;
				_action = GetIssueAction(error);
				if (_action == IssueAction::Profile && !issueContext.hasProfile) _action = IssueAction::None;
				++_revision;
				const wchar_t* key = MessageKey(error);
				if (error == ScalingError::CaptureFailed && issueContext.hasProfile) {
					if (issueContext.captureMethod == CaptureMethod::GraphicsCapture)
						key = L"Message_CaptureFailed_AlreadyGraphicsCapture";
					else if (CanSuggestGraphicsCapture(issueContext.captureMethod))
						key = L"Message_CaptureFailed_TryGraphicsCapture";
				}
				if (error == ScalingError::CreateFenceFailed &&
					!CanSuggestAnotherAdapter(AdaptersService::Get().AdapterInfos().size()))
					key = L"Message_CreateFenceFailed_SingleAdapter";
				std::wstring headline;
				std::wstring steps;
				if (issueContext.dlssNrStatus) {
					const auto& nr = *issueContext.dlssNrStatus;
					headline = std::wstring(loader.GetString(DlssNrStateKey(nr.state))) + L"\n" +
						std::wstring(loader.GetString(DlssNrReasonKey(nr.failure.reason)));
					steps = TrimWide(loader.GetString(DlssNrAdviceKey(nr)));
					_action = GetDlssNrIssueAction(nr, issueContext.hasProfile);
				} else {
					std::wstring rawMessage(loader.GetString(key));
					if (error == ScalingError::FSR3FGEffectChainUnsupported) {
						rawMessage = fmt::format(fmt::runtime(rawMessage), StrHelper::UTF8ToUTF16(context));
					}
					std::tie(headline, steps) = SplitHeadlineAndSteps(rawMessage);
				}

				std::wstring toastSummary = headline;
				std::replace(toastSummary.begin(), toastSummary.end(), L'\n', L' ');

				std::wstring summaryText = headline;
				if (issueContext.hasProfile) {
					const std::wstring profile = issueContext.profileName.empty() ?
						std::wstring(loader.GetString(L"Root_Defaults/Content")) : issueContext.profileName;
					summaryText += L"\n" + std::wstring(loader.GetString(L"ErrorDetails_Profile")) + L": " + profile +
						(issueContext.scalingModeName.empty() ? L"" : L"; " +
							std::wstring(loader.GetString(L"ErrorDetails_Group")) + L": " + issueContext.scalingModeName);
				}

				std::wstring advice;
				const uint32_t win32Error = HRESULT_FACILITY(systemError) == FACILITY_WIN32
					? HRESULT_CODE(systemError) : systemError;
				const auto operation = GetFileOperation(error);
				if (win32Error == ERROR_ACCESS_DENIED || win32Error == ERROR_WRITE_PROTECT) {
					advice = loader.GetString(operation == FileOperation::Write ? L"ErrorAdvice_AccessDenied" :
						operation == FileOperation::Read ? L"ErrorAdvice_ReadAccessDenied" : L"ErrorAdvice_OperationAccessDenied");
				} else if (win32Error == ERROR_SHARING_VIOLATION || win32Error == ERROR_LOCK_VIOLATION) {
					advice = loader.GetString(L"ErrorAdvice_FileBusy");
				} else if (operation == FileOperation::Write && (win32Error == ERROR_DISK_FULL || win32Error == ERROR_HANDLE_DISK_FULL)) {
					advice = loader.GetString(L"ErrorAdvice_DiskFull");
				} else if (win32Error == ERROR_PATH_NOT_FOUND || win32Error == ERROR_FILE_NOT_FOUND) {
					advice = loader.GetString(L"ErrorAdvice_PathMissing");
				}

				if (error == ScalingError::ConfigurationWriteFailed && !_startupRecoveryDetails.empty()) {
					if (!steps.empty()) steps += L"\n\n";
					steps += _startupRecoveryDetails;
				}
				if (!advice.empty()) {
					if (!steps.empty()) steps += L"\n\n";
					steps += TrimWide(advice);
				}

				SYSTEMTIME time{};
				GetLocalTime(&time);
				std::wstring technical;
				auto field = [&](std::wstring_view fieldKey, std::wstring_view value) {
					if (!technical.empty()) technical += L"\n";
					technical += std::wstring(loader.GetString(fieldKey)) + L": " + std::wstring(value);
				};
				field(L"ErrorDetails_Time", fmt::format(L"{:04}-{:02}-{:02} {:02}:{:02}:{:02}",
					time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond));
				field(L"ErrorDetails_Code", fmt::format(L"MP-{:03}", static_cast<int>(error)));
#ifdef MP_VERSION_STRING
				field(L"ErrorDetails_Version", StrHelper::UTF8ToUTF16(STRINGIFY(MP_VERSION_STRING)));
#endif
				if (issueContext.hasProfile) {
					const std::wstring profile = issueContext.profileName.empty() ?
						std::wstring(loader.GetString(L"Root_Defaults/Content")) : issueContext.profileName;
					field(L"ErrorDetails_Profile", profile);
					if (!issueContext.scalingModeName.empty()) {
						field(L"ErrorDetails_Group", issueContext.scalingModeName);
					}
				}
				if (!context.empty()) field(L"ErrorDetails_Context", StrHelper::UTF8ToUTF16(context));
				if (issueContext.dlssNrStatus) {
					const auto& nr = *issueContext.dlssNrStatus;
					constexpr const char* stages[]{ "initialize", "load-library", "initialize-library", "create-feature", "evaluate", "resize" };
					constexpr const char* kinds[]{ "none", "Win32", "HRESULT", "NGX", "SEH" };
					technical += StrHelper::UTF8ToUTF16(fmt::format("\nRun={} / effect=#{} / stage={} / operation={} / {}=0x{:08X}\n{}",
						issueContext.runId, issueContext.effectIndex + 1, stages[static_cast<size_t>(nr.failure.stage)],
						nr.failure.operation, kinds[static_cast<size_t>(nr.failure.codeKind)], nr.failure.code, nr.environment));
				}
				if (!issueContext.windowTitle.empty()) field(L"ErrorDetails_Window", issueContext.windowTitle);
				if (issueContext.hasProfile) {
					constexpr const wchar_t* methods[] = { L"Graphics Capture", L"Desktop Duplication", L"GDI", L"DwmSharedSurface" };
					const int method = static_cast<int>(issueContext.captureMethod);
					if (method >= 0 && method < 4) field(L"ErrorDetails_Capture", methods[method]);
				}
				if (systemError) field(L"ErrorDetails_SystemCode", fmt::format(L"{} (0x{:08X})", systemError, systemError));
				field(L"ErrorDetails_Count", std::to_wstring(_repeatCount));
				field(L"ErrorDetails_Logs", (Win32Helper::GetExePath().parent_path() / L"logs").native());

				std::wstring fullDetails = summaryText;
				if (!steps.empty()) fullDetails += L"\n\n" + steps;
				fullDetails += L"\n\n" + technical;

				_headline = winrt::hstring(headline);
				_steps = winrt::hstring(steps);
				_technicalDetails = winrt::hstring(technical);
				_summary = winrt::hstring(summaryText);
				_details = winrt::hstring(fullDetails);
				_Persist();
				_isIssueVisible = true;
				Changed.Invoke();
				// Do not flood a continuous save/live-update failure with popups.
				if (!repeated || now - _lastToast >= std::chrono::seconds(15)) {
					_lastToast = now;
					const std::wstring message = (IsRecoveryNotice(error) ?
						std::wstring(loader.GetString(L"ErrorDetails_RecoveryToast")) : error == ScalingError::ConfigurationWriteFailed ?
						std::wstring(loader.GetString(L"ErrorDetails_SaveFailedToast")) : toastSummary) + L"\n" +
						std::wstring(loader.GetString(L"ErrorDetails_HomeHint"));
					if (target && IsWindow(target)) {
						ToastService::Get().ShowMessageOnWindow({}, message, target, std::chrono::seconds(7));
					} else {
						ToastService::Get().ShowMessageInApp({}, message, std::chrono::seconds(7));
					}
				}
			} catch (...) {
				Logger::Get().Error("Unable to present diagnostic; original error was logged");
			}
		});
	} catch (...) {
		Logger::Get().Error("Unable to enqueue diagnostic");
	}
}

}
