// Copyright (c) Xu
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.


#include "pch.h"
#include "App.h"
#if __has_include("App.g.cpp")
#include "App.g.cpp"
#endif
#include "AdaptersService.h"
#include "AdminStartupSettings.h"
#include "AutoStartHelper.h"
#include "CommonSharedConstants.h"
#include "ControlSizeTrigger.h"
#include "EffectsService.h"
#include "ErrorService.h"
#include "IsEqualStateTrigger.h"
#include "IsNullStateTrigger.h"
#include "LocalizationService.h"
#include "Logger.h"
#include "MainWindow.h"
#include "NotifyIconService.h"
#include "RegionPickerService.h"
#include "ScalingService.h"
#include "SettingsCard.h"
#include "SettingsExpander.h"
#include "SettingsGroup.h"
#include "ShortcutService.h"
#include "StrHelper.h"
#include "TextBlockHelper.h"
#include "ToastService.h"
#include "UpdateService.h"
#include "Win32Helper.h"
#include <CoreWindow.h>

using namespace ::Magpie;
using namespace winrt;
using namespace Windows::Globalization::NumberFormatting;
using namespace Windows::UI::ViewManagement;

namespace winrt::Magpie::implementation {

static UINT WM_MAGPIE_SHOWME;
static UINT WM_MAGPIE_QUIT;

static constexpr wchar_t START_IN_TRAY_ARGUMENT[] = L"-t";
static constexpr wchar_t START_MINIMIZED_ARGUMENT[] = L"--smooth-motion-restart-minimized";

static void InitMessages() noexcept {
	WM_MAGPIE_SHOWME = RegisterWindowMessage(CommonSharedConstants::WM_MAGPIE_SHOWME);
	WM_MAGPIE_QUIT = RegisterWindowMessage(CommonSharedConstants::WM_MAGPIE_QUIT);

	// 允许被权限更低的实例唤醒
	if (!ChangeWindowMessageFilter(WM_MAGPIE_SHOWME, MSGFLT_ADD)) {
		Logger::Get().Win32Error("ChangeWindowMessageFilter 失败");
	}
}

// 我们需要尽可能高的时钟分辨率来提高渲染帧率。
// 通常 Magpie 被 OS 认为是后台进程，下面的调用避免 OS 自动降低时钟分辨率。
// 见 https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setprocessinformation
static void IncreaseTimerResolution() noexcept {
	PROCESS_POWER_THROTTLING_STATE powerThrottling{
		.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
		.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
					   PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
		.StateMask = 0
	};
	SetProcessInformation(
		GetCurrentProcess(),
		ProcessPowerThrottling,
		&powerThrottling,
		sizeof(powerThrottling)
	);
}

// 提前加载 twinapi.appcore.dll 和 threadpoolwinrt.dll 以避免退出时崩溃。应在 Windows.UI.Xaml.dll
// 被加载前调用，注意避免初始化全局变量时意外加载这个 dll，尤其是为了注册 DependencyProperty。
// 来自 https://github.com/CommunityToolkit/Microsoft.Toolkit.Win32/blob/6fb2c3e00803ea563af20f6bc9363091b685d81f/Microsoft.Toolkit.Win32.UI.XamlApplication/XamlApplication.cpp#L140
// 参见 https://github.com/microsoft/microsoft-ui-xaml/issues/7260#issuecomment-1231314776
static void FixThreadPoolCrash() noexcept {
	assert(!GetModuleHandle(L"Windows.UI.Xaml.dll"));
	LoadLibraryEx(L"twinapi.appcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	LoadLibraryEx(L"threadpoolwinrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

App& App::Get() {
	static com_ptr<App> instance = [] {
		FixThreadPoolCrash();
		return make_self<App>();
	}();

	return *instance;
}

App::App() {
	UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e) {
		Logger::Get().ComCritical("未处理的异常", e.Exception().value);
		try {
			Logger::Get().Critical(fmt::format("异常详情: {}",
				StrHelper::UTF16ToUTF8(e.Message())));
		} catch (...) {
			// Keep the original HRESULT if retrieving diagnostic text also fails.
		}

		if (IsDebuggerPresent()) {
			hstring errorMessage = e.Message();
			__debugbreak();
		}
	});
}

bool App::Initialize(const wchar_t* arguments) {
	// 提高时钟分辨率
	IncreaseTimerResolution();

	InitMessages();

	if (!_CheckSingleInstance()) {
		Logger::Get().Info("已经有一个实例正在运行");
		Logger::Get().Flush();
		return false;
	}

	_mainWindow = std::make_unique<class MainWindow>();

	EffectsService::Get().Initialize();

	// 初始化 XAML 框架。退出时也不要关闭，如果正在播放动画会崩溃。文档中的清空消息队列的做法无用。
	_windowsXamlManager = Hosting::WindowsXamlManager::InitializeForCurrentThread();

	// Win10 中 CoreDispatcher.RunAsync 存在内存泄露，因此我们始终使用 DispatcherQueue。
	// 初始化 WindowsXamlManager 时已经创建 DispatcherQueue。
	_dispatcher = winrt::DispatcherQueue::GetForCurrentThread();

	// Win10 中隐藏 DesktopWindowXamlSource 窗口
	if (Win32Helper::GetOSVersion().IsWin10()) {
		if (CoreWindow coreWindow = CoreWindow::GetForCurrentThread()) {
			HWND hwndDWXS;
			coreWindow.try_as<ICoreWindowInterop>()->get_WindowHandle(&hwndDWXS);
			ShowWindow(hwndDWXS, SW_HIDE);
		}
	}

	LocalizationService::Get().EarlyInitialize();

	AppSettings& settings = AppSettings::Get();
	if (!settings.Initialize()) {
		Logger::Get().Error("初始化 AppSettings 失败");
		return false;
	}

	if (ShouldElevateOnStartup(
		settings.IsAlwaysRunAsAdmin(),
		Win32Helper::IsProcessElevated(),
		Win32Helper::CanElevateAsCurrentUser(),
		settings.IsPortableMode()
	)) {
		Restart(true, arguments);
		_Uninitialize();
		return false;
	}
	if (settings.IsAlwaysRunAsAdmin() && !Win32Helper::IsProcessElevated()) {
		Logger::Get().Info("当前为非管理员标准账户且非便携模式，跳过跨账户管理员重启以保留当前用户配置");
	}
	settings.UpdateAdminAutoStart();
	AutoStartHelper::MigrateLegacyAutoStartTask();

	// 延迟注册 DependencyProperty，见 FixThreadPoolCrash
	SettingsCard::RegisterDependencyProperties();
	SettingsExpander::RegisterDependencyProperties();
	SettingsGroup::RegisterDependencyProperties();
	ControlSizeTrigger::RegisterDependencyProperties();
	IsEqualStateTrigger::RegisterDependencyProperties();
	IsNullStateTrigger::RegisterDependencyProperties();
	TextBlockHelper::RegisterDependencyProperties();

	_themeChangedRevoker = AppSettings::Get().ThemeChanged(
		auto_revoke, std::bind_front(&App::_AppSettings_ThemeChanged, this));
	_AppSettings_ThemeChanged(AppSettings::Get().Theme());

	LocalizationService::Get().Initialize();
	ToastService::Get().Initialize();
	ErrorService::Get().Initialize();
	settings.PublishStartupNotice();
	if (!AdaptersService::Get().Initialize()) {
		_Uninitialize();
		return false;
	}
	ShortcutService::Get().Initialize();
	ScalingService::Get().Initialize();
	RegionPickerService::Get().Initialize();
	UpdateService::Get().Initialize();
	ThemeHelper::Initialize();

	NotifyIconService& notifyIconService = NotifyIconService::Get();
	notifyIconService.Initialize();
	notifyIconService.IsShow(AppSettings::Get().IsShowNotifyIcon());
	_isShowNotifyIconChangedRevoker = AppSettings::Get().IsShowNotifyIconChanged(
		auto_revoke, [](bool value) { NotifyIconService::Get().IsShow(value); });

	const std::wstring_view argumentsView = arguments ? arguments : L"";
	const bool startMinimized = argumentsView == START_MINIMIZED_ARGUMENT;

	// 不显示托盘图标时忽略 -t 参数
	if (!notifyIconService.IsShow() || argumentsView != START_IN_TRAY_ARGUMENT) {
		if (!_mainWindow->Create(startMinimized)) {
			_Uninitialize();
			return false;
		}

		// 有的设备上后台调用 D3D11CreateDevice 会拖累主窗口显示速度，因此应在主窗口显示后
		// 再检查显卡的功能级别。
		_mainWindow->Content()->Loaded([](const auto&, const auto&) {
			// 低优先级回调确保在初始化完毕后执行
			App::Get().Dispatcher().TryEnqueue(DispatcherQueuePriority::Low, []() {
				AdaptersService::Get().StartMonitor();
			});
		});
	} else {
		AdaptersService::Get().StartMonitor();
	}

	return true;
}

int App::Run() {
	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0)) {
		if (msg.message == WM_MAGPIE_SHOWME) [[unlikely]] {
			ShowMainWindow();
		} else if (msg.message == WM_MAGPIE_QUIT) [[unlikely]] {
			Quit();
		} else {
			_mainWindow->HandleMessage(msg);
		}
	}

	_Uninitialize();

	Logger::Get().Info("程序退出");
	Logger::Get().Flush();

	return (int)msg.wParam;
}

void App::ShowMainWindow() noexcept {
	if (*_mainWindow) {
		_mainWindow->Show();
	} else {
		_mainWindow->Create();
	}
}

void App::Quit() {
	_mainWindow->Destroy();
	PostQuitMessage(0);
}

void App::Restart(bool asElevated, const wchar_t* arguments) noexcept {
	// Release global hotkeys and the low-level keyboard hook before launching
	// the replacement process. Waiting until normal shutdown leaves a short
	// overlap where the new instance receives ERROR_HOTKEY_ALREADY_REGISTERED.
	ShortcutService::Get().Uninitialize();

	Quit();

	// 提前释放锁
	_ReleaseMutexes();

	// 调用 ShellExecuteEx 后立即退出，因此应该指定 SEE_MASK_NOASYNC
	SHELLEXECUTEINFO execInfo = {
		.cbSize = sizeof(execInfo),
		.fMask = SEE_MASK_NOASYNC,
		.lpVerb = asElevated ? L"runas" : L"open",
		.lpFile = Win32Helper::GetExePath().c_str(),
		.lpParameters = arguments,
		.nShow = SW_SHOWNORMAL
	};

	if (!ShellExecuteEx(&execInfo)) {
		const DWORD error = GetLastError();
		Logger::Get().Warn(fmt::format("Application restart failed: elevated={} error={} cancelled={}",
			asElevated, error, error == ERROR_CANCELLED));
		Logger::Get().Flush();
	}
}

void App::RestartForSmoothMotion() noexcept {
	const HWND hwndMain = _mainWindow->Handle();
	const wchar_t* stateArgument = nullptr;

	if (!hwndMain) {
		stateArgument = START_IN_TRAY_ARGUMENT;
	} else if (IsIconic(hwndMain)) {
		stateArgument = START_MINIMIZED_ARGUMENT;
	}

	std::wstring arguments = L"--wait-for-pid=" + std::to_wstring(GetCurrentProcessId());
	if (stateArgument) {
		arguments += L" ";
		arguments += stateArgument;
	}
	Restart(false, arguments.c_str());
}

const com_ptr<RootPage>& App::RootPage() const noexcept {
	assert(_mainWindow && *_mainWindow);
	return _mainWindow->Content();
}

INumberFormatter2 App::DoubleFormatter() {
	static DecimalFormatter numberFormatter = []() {
		DecimalFormatter result;
		IncrementNumberRounder rounder;
		// 保留五位小数
		rounder.Increment(0.00001);
		result.NumberRounder(rounder);
		result.FractionDigits(0);
		return result;
	}();

	return numberFormatter;
}

INumberFormatter2 App::IntegerFormatter() {
	static DecimalFormatter numberFormatter = []() {
		DecimalFormatter result;
		IncrementNumberRounder rounder;
		rounder.Increment(1);
		result.NumberRounder(rounder);
		result.FractionDigits(0);
		return result;
	}();
	return numberFormatter;
}

void App::_Uninitialize() {
	NotifyIconService::Get().Uninitialize();
	UpdateService::Get().Uninitialize();
	RegionPickerService::Get().Uninitialize();
	ScalingService::Get().Uninitialize();
	// 提前取消热键注册，这样关闭 Magpie 后立即重新打开不会注册热键失败
	ShortcutService::Get().Uninitialize();
	AdaptersService::Get().Uninitialize();
	ToastService::Get().Uninitialize();
	EffectsService::Get().Uninitialize();

	_colorValuesChangedRevoker.revoke();
	_isShowNotifyIconChangedRevoker.Revoke();
	_themeChangedRevoker.Revoke();

	// 确保退出时所有事件回调都已撤销，既保持整洁又能防止析构全局变量时崩溃
	assert(_DEBUG_DELEGATE_COUNT == 0);

	_ReleaseMutexes();
}

bool App::_CheckSingleInstance() noexcept {
	static constexpr const wchar_t* ELEVATED_MUTEX_NAME = L"{E494C456-F587-4DAF-B68F-366278D31C45}";

	if (Win32Helper::IsProcessElevated()) {
		bool alreadyExists = false;
		if (!_hElevatedMutex.try_create(
			ELEVATED_MUTEX_NAME,
			CREATE_MUTEX_INITIAL_OWNER,
			MUTEX_ALL_ACCESS,
			nullptr,
			&alreadyExists) || alreadyExists) {
			// 通知已有实例显示主窗口
			PostMessage(HWND_BROADCAST, WM_MAGPIE_SHOWME, 0, 0);
			return false;
		}
	}

	bool alreadyExists = false;
	if (!_hSingleInstanceMutex.try_create(
		CommonSharedConstants::SINGLE_INSTANCE_MUTEX_NAME,
		CREATE_MUTEX_INITIAL_OWNER,
		MUTEX_ALL_ACCESS,
		nullptr,
		&alreadyExists) || alreadyExists) {
		if (_hElevatedMutex) {
			if (!_hSingleInstanceMutex) {
				return false;
			}

			// 本实例是管理员身份，而已有实例不是。通知已有实例退出
			PostMessage(HWND_BROADCAST, WM_MAGPIE_QUIT, 0, 0);

			// 等待退出完成
			if (!wil::handle_wait(_hSingleInstanceMutex.get(), 10000)) {
				Logger::Get().Error("等待超时");
				return false;
			}
		} else {
			// 通知已有实例显示主窗口
			PostMessage(HWND_BROADCAST, WM_MAGPIE_SHOWME, 0, 0);
			return false;
		}
	}

	return true;
}

void App::_AppSettings_ThemeChanged(AppTheme) {
	_UpdateColorValuesChangedRevoker();
	_UpdateTheme();
}

void App::_UpdateColorValuesChangedRevoker() {
	if (AppSettings::Get().Theme() == AppTheme::System) {
		_colorValuesChangedRevoker = _uiSettings.ColorValuesChanged(
			auto_revoke,
			[this](const auto&, const auto&) {
				_dispatcher.TryEnqueue([this] { _UpdateTheme(); });
			}
		);
	} else {
		_colorValuesChangedRevoker.revoke();
	}
}

// 来自 https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/apply-windows-themes#know-when-dark-mode-is-enabled
static bool IsColorLight(const winrt::Windows::UI::Color& clr) noexcept {
	return 5 * clr.G + 2 * clr.R + clr.B > 8 * 128;
}

void App::_UpdateTheme() {
	AppTheme theme = AppSettings::Get().Theme();

	bool isLightTheme = false;
	if (theme == AppTheme::System) {
		// 前景色是亮色表示当前是深色主题
		isLightTheme = !IsColorLight(_uiSettings.GetColorValue(UIColorType::Foreground));
	} else {
		isLightTheme = theme == AppTheme::Light;
	}

	bool expected = !isLightTheme;
	if (_isLightTheme.compare_exchange_strong(expected, isLightTheme, std::memory_order_relaxed)) {
		ThemeChanged.Invoke(isLightTheme);
	}
}

void App::_ReleaseMutexes() noexcept {
	if (_hSingleInstanceMutex) {
		_hSingleInstanceMutex.ReleaseMutex();
		_hSingleInstanceMutex.reset();
	}
	if (_hElevatedMutex) {
		_hElevatedMutex.ReleaseMutex();
		_hElevatedMutex.reset();
	}
}

}
