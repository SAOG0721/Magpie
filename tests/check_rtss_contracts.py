"""RTSS source/UI/resource contracts. No compilation or external profile writes."""
from pathlib import Path
import re
import xml.etree.ElementTree as ET

repo = Path(__file__).resolve().parents[1]
checks = 0


def check(condition, message):
    global checks
    checks += 1
    assert condition, message


def read(path):
    return (repo / path).read_text(encoding="utf-8-sig")


x = "{http://schemas.microsoft.com/winfx/2006/xaml}"
root = ET.fromstring(read("src/Magpie/ProfilePage.xaml"))
settings_xaml = ET.fromstring(read("src/Magpie/SettingsPage.xaml"))
nodes = list(root.iter())
settings_nodes = list(settings_xaml.iter())
uids = {n.get(x + "Uid"): n for n in nodes if n.get(x + "Uid")}
settings_uids = {n.get(x + "Uid"): n for n in settings_nodes if n.get(x + "Uid")}
group = next(n for n in nodes if n.get(x+"Name") == "FrameRefreshGroup")
rtss = uids["Rtss_TargetLimit"]
rtss_console = settings_uids["Rtss_Takeover"]
check([n.get(x+"Uid") for n in uids["Rtss_Mode_Input"]] == ["Rtss_Scope_None", "Rtss_Rate_Sync"], "simplified management/sync selector")
check([n.get(x+"Uid") for n in uids["Rtss_Scope_Input"]] == ["Rtss_Scope_Global", "Rtss_Scope_Target"], "scope only contains actual scopes")
check([n.get(x+"Uid") for n in uids["Rtss_ExitPolicy_Input"]] == ["Rtss_Exit_Keep", "Rtss_Exit_Restore"], "exit semantics preserved")
check("Rtss_CustomRate_Input" not in uids, "deprecated custom RTSS rate input removed")
check("FrameRefresh_Mode" not in uids and "Rtss_Advanced" not in uids, "no nested split-brain advanced group")
for uid in ("Rtss_Scope_Input", "Rtss_ExitPolicy_Input"):
    row = next(n for n in nodes if uids[uid] in list(n))
    check(row.tag.endswith("SettingsCard") and row.get("Visibility") == "{x:Bind ViewModel.ShowRtssOptions, Mode=OneWay}", "dependent options use separate shared rows")
status = next(n for n in nodes if n.get(x+"Name") == "RtssStatusCard")
check("Visibility" not in status.attrib and "IsEnabled" not in status.attrib, "compact shared status in profile")
check(uids["Rtss_Retry"].get("Click") == "{x:Bind ViewModel.RetryRtss}", "retry current session")
check(uids["Rtss_OpenSettings"].get("Click") == "{x:Bind ViewModel.OpenSettingsRtss}", "open settings console")
check(settings_uids["Rtss_Download"].get("NavigateUri").startswith("https://www.guru3d.com/"), "explicit external download link on settings page")
items = next(n for n in rtss if n.tag.endswith("SettingsExpander.Items"))
console_items = next(n for n in rtss_console if n.tag.endswith("SettingsExpander.Items"))
check(status in list(items), "status lives under compact Rtss_TargetLimit expander")
check(rtss.tag.endswith("SettingsExpander") and "Visibility" not in rtss.attrib, "fixed RTSS feature group available")
check(status.get(x+"Uid") is None, "status does not repeat the fixed feature title")
check(len(list(console_items)) >= 3, "RTSS global console moved to SettingsPage")
presentation = status
texts = {n.get("Text") for n in presentation.iter()}
check("{x:Bind ViewModel.RtssStatusTitle, Mode=OneWay}" in texts and
      status.get("Description") == "{x:Bind ViewModel.RtssStatusDescription, Mode=OneWay}", "independent status title and detail")
check(any(n.get("AutomationProperties.LiveSetting") == "Polite" for n in presentation.iter()), "accessible status updates")

idl = read("src/Magpie/ProfileViewModel.idl")
header = read("src/Magpie/ProfileViewModel.h")
vm = read("src/Magpie/ProfileViewModel.cpp")
settings_vm = read("src/Magpie/SettingsViewModel.cpp")
settings_idl = read("src/Magpie/SettingsViewModel.idl")
settings_header = read("src/Magpie/SettingsViewModel.h")
check("RtssSyncedRate" not in idl, "sync rate property simplified out in Beta 2")
check("ShowRtssCustomRate" not in idl and "RtssCustomRate" not in idl and "ProfileViewModel::RtssCustomRate(" not in vm,
      "deprecated custom RTSS rate bindings removed")
notify = vm.split("void ProfileViewModel::_NotifyRtssChanged() {", 1)[1].split("\n}", 1)[0]
check('L"RtssStatusTitle"' in notify and 'L"RtssStatusDescription"' in notify, "display changes notify bindings")
check('Boolean CanInitializeMagpie { get; };' in settings_idl and 'bool CanInitializeMagpie() const;' in settings_header, "initialization availability binding is declared on SettingsViewModel")
for name in ("RtssStatusTitle", "RtssStatusDescription"):
    getter = vm.split(f"ProfileViewModel::{name}() const {{", 1)[1].split("\n}", 1)[0]
    check("ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID)" in getter,
          "native profile resource map: " + name)
    check("ResourceLoader::GetForCurrentView()" not in getter, "no missing default resource map: " + name)
for name in ("RtssLaunchText", "AfterburnerLaunchText", "RtssInitializeText"):
    getter = settings_vm.split(f"SettingsViewModel::{name}() const {{", 1)[1].split("\n}", 1)[0]
    check("ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID)" in getter,
          "native settings resource map: " + name)
members = set(re.findall(r"ViewModel\.(\w+)", ET.tostring(rtss, encoding="unicode")))
for member in members:
    check(re.search(r"\b" + member + r"\b", idl) is not None, "IDL: " + member)
    check(re.search(r"\b" + member + r"\(", header) is not None, "header: " + member)
    check("ProfileViewModel::" + member + "(" in vm, "implementation: " + member)
console_members = set(re.findall(r"ViewModel\.(\w+)", ET.tostring(rtss_console, encoding="unicode")))
for member in console_members:
    check(re.search(r"\b" + member + r"\b", settings_idl) is not None, "Settings IDL: " + member)
    check(re.search(r"\b" + member + r"\(", settings_header) is not None, "Settings header: " + member)
    check("SettingsViewModel::" + member + "(" in settings_vm, "Settings implementation: " + member)

resource_maps = []
for lang in ("en-US", "zh-Hans", "zh-Hant"):
    path = repo / f"src/Magpie/Resources.language-{lang}.resw"
    data = ET.parse(path).getroot().findall("data")
    resources = {n.get("name"): n.findtext("value") for n in data}
    check(len(resources) == len(data), "duplicate resources in " + path.name)
    rtss_resources = {key: value for key, value in resources.items() if key.startswith("Rtss_")}
    check(len(rtss_resources) >= 57 and all(rtss_resources.values()), "RTSS resources in " + path.name)
    for required_key in (
        "Rtss_TargetLimit.Header",
        "Rtss_TargetLimit.Description",
        "Overlay_FrameRefresh_RtssSync",
        "FrameRefresh_GpuHeadroomNotice",
        "Overlay_Profiler_GpuHeadroomHint",
    ):
        check(bool(resources.get(required_key)), f"required resource {required_key} in {path.name}")
    check(not any(k in resources for k in ("Rtss_Advanced.Header", "Rtss_ExitPolicy.Description", "Rtss_ContentConstrained")),
          "obsolete RTSS resources removed: " + path.name)
    resource_maps.append(rtss_resources)
check(all(set(r) == set(resource_maps[0]) for r in resource_maps), "same resource keys in all languages")
for language, expected in {
    "zh-Hans": {"Rtss_Rate_Sync.Content": "同步内容帧率", "Rtss_Status_Written": "RTSS 已就绪",
                "Rtss_GlobalNotice.Text": "使用全局配置的应用共用此上限。",
                "Rtss_TargetOverridesGlobal": "目标使用独立配置。"},
    "en-US": {"Rtss_Rate_Sync.Content": "Sync content frame rate", "Rtss_Status_Written": "RTSS is ready"}
}.items():
    resources = {n.get("name"): n.findtext("value") for n in
                 ET.parse(repo / f"src/Magpie/Resources.language-{language}.resw").getroot().findall("data")}
    for key, value in expected.items():
        check(resources[key] == value, "concise wording: " + language + " " + key)
for resources in resource_maps:
    check(not any(phrase in value for value in resources.values() for phrase in
                  ("效果未确认", "缩放可以继续", "修改可能保留", "清理已结束", "本次不再调用",
                   "unconfirmed", "Scaling can continue", "changes may remain", "Cleanup has ended", "no longer called")),
          "no defensive RTSS UI wording")
for uid in (n.get(x + "Uid") for n in rtss.iter() if n.get(x + "Uid", "").startswith("Rtss_")):
    check(any(key.startswith(uid + ".") for key in resource_maps[0]), "resource for " + uid)
for key in set(re.findall(r'L"(Rtss_[A-Za-z0-9_]+)"', vm + read("src/Magpie/RtssService.cpp"))):
    check(key in resource_maps[0], "dynamic resource " + key)

settings = read("src/Magpie/AppSettings.cpp")
profile = read("src/Magpie/Profile.h")
service = read("src/Magpie/RtssService.cpp")
access = read("src/Magpie/RtssProfileAccess.cpp")
access_header = read("src/Magpie/RtssProfileAccess.h")
trusted_publisher = access_header.split("static bool IsTrustedPublisher(", 1)[1].split("\n\t}", 1)[0]
check('L"MICRO-STAR INTERNATIONAL CO., LTD."' in trusted_publisher and
      'L"Alexey Nicolaychuk"' in trusted_publisher and
      'L"RU"' in trusted_publisher and
      'allowStandaloneRtss' in trusted_publisher,
      "dual-signer publisher check allows MSI and standalone RTSS (RU)")
launch_tool = access.split("bool RtssProfileAccess::LaunchTool(", 1)[1].split("\n}", 1)[0]
check('const bool isAfterburner = _wcsicmp(tool.executable.filename().c_str(), L"MSIAfterburner.exe") == 0;' in launch_tool and
      'VerifyToolFile(tool.executable, name, !isAfterburner)' in launch_tool,
      "MSIAfterburner.exe disables standalone RTSS signer")
check('bool LaunchViaNonElevatedShell(' in access and
      'LaunchViaNonElevatedShell(verified.path, folder, error)' in launch_tool and
      'Win32Helper::ShellOpen' not in launch_tool and
      'Win32Helper::ShellOpen' not in access,
      "non-protected tool launch uses non-elevated shell with no ShellOpen fallback")
initialization = access.split("bool RtssProfileAccess::InitializeUnlimited(", 1)[1].split("\n}", 1)[0]
check('_stricmp(profile.c_str(), _selfProfile.c_str())' in initialization, "initialization binds trusted process filename")
check('before.exists && before.rateKnown[0] && before.rateKnown[2]' in initialization and initialization.index('alreadyUnlimited = true') < initialization.index('_CheckWriteAccess'), "already unlimited requires no write permission or setters")
check('_version !=' not in access and '_version ==' not in access, "version metadata never gates operations")
check('if (!_load || !_save || !_delete || !_get || !_set || !_update)' not in access, "no aggregate export gate")
prepare = service.split("bool RtssService::_Prepare(", 1)[1].split("\n}", 1)[0]
check('if (!status.rtss.running)' not in prepare, "configuration access can prepare offline")
check('return s.initializeReady &&' in settings_vm and 's.accessReady' not in settings_vm, "initialization has its own availability")
check('ReplaceFileW(path.c_str(), tempName, backupName, 0' in access and 'identity != before.fileIdentity' in access, "commit compares actual replaced bytes and identity")
check('actual == contents' in access and 'FILE_SHARE_READ,' in access and 'temporary.retainBackup = true' in access, "rollback is guarded and retains unresolved backup")
check('MOVEFILE_REPLACE_EXISTING' not in access and 'sourceLock' in access, "new profile never overwrites and Global source is locked")
worker_initialization = service.split("void RtssService::_InitializeMagpie() {", 1)[1].split("\n}", 1)[0]
check('session->original =' not in worker_initialization and 'session->lastWritten =' not in worker_initialization and 'selfInitialization = true' in worker_initialization and 'GetExePath().filename()' in worker_initialization, "worker initializes actual self name without session mutation")
startup = read("src/Magpie/App.cpp")
check('bool _isAlwaysRunAsAdmin = true' in read('src/Magpie/AppSettings.h'), "fresh settings request admin")
check('ReadAdminStartupSettings(' in settings and 'CanElevateAsCurrentUser()' in settings and 'adminStartupDefaultsVersion' in settings, "versioned admin defaults migration respects account type")
check(startup.index('if (ShouldElevateOnStartup(') < startup.index('settings.UpdateAdminAutoStart()'), "auto-start migration follows elevation")
check('if (ShouldElevateOnStartup()) return true;' in settings, "startup persistence waits for elevation")
check('adminAutoStartDefaultsVersion' in settings and 'AutoStartHelper::EnableAutoStart(_isAlwaysRunAsAdmin)' in settings, "existing auto-start reconciled once")
update_auto_start = settings.split("void AppSettings::UpdateAdminAutoStart() noexcept {", 1)[1].split("\n}", 1)[0]
check('if (!Win32Helper::CanElevateAsCurrentUser()) return;' in update_auto_start, "standard users skip admin auto-start migration")
scaling = read("src/Magpie/ScalingService.cpp")
renderer = read("src/Magpie.Core/Renderer.cpp")
check("_defaultProfile.rtss = ReadProfileRtss(" in settings and "profile.rtss = ReadProfileRtss(" in settings, "default and application load")
check("WriteProfileRtss(writer, profile.rtss)" in settings, "save preferences")
check("rtss = other.rtss" in profile, "copy preferences")
check("ContentTargetChanged(rtssSession, source, fixed, baseRate, constrained)" in scaling, "generation-tagged content target")
check("options.contentTargetChanged(ScalingWindow::Get().SrcTracker().Handle(), fixedContent, _baseFrameRateLimit, constrained)" in renderer, "actual resolved base target")
check("rebound->SameProcess(*session->initialTarget)" in service and "std::atomic<std::shared_ptr<TargetIdentity>>" in service, "same-process HWND rebuild preserves the session baseline")
check("RestoreOriginal" in read("src/Magpie/RtssSettings.h"), "restore default")
check("stillValid()" in access and access.index("if (!stillValid())") < access.index("_CallProfile(_save, profile.c_str())"), "cancel check before save")
check("saveAttempted = true" in access and "else if (saveAttempted &&" in service, "failed readback retains cleanup")
check("readbackComplete && RtssProfileAccess::SameRate(before, written)" in service, "verified unchanged failed writes do not fabricate ownership")
check("current.contents != lastWritten.contents" in access, "new profile deletion ownership")
check("disk.contents != current.contents" in access, "restore concurrent edit guard")
check("_SetIfChanged(\"AppDetectionLevel\", 1, error," in access, "new profile Low")
check("before.exists && !NonRateEqual" in access, "existing non-rate preservation check")
check("std::chrono::milliseconds(750)" in service and "_thread.detach()" in service, "bounded final shutdown")
check("Recheck(false)" in service and "Status().state == RtssState::Conflict" in service, "launch readiness does not retry failures")
check("session->cancelled = true" in service and "session->finished = true" in service, "stop cancellation and one cleanup")
sync_rate = service.split("uint32_t RtssService::ContentSyncRate(", 1)[1].split("\n}", 1)[0]
check("_uiSession" in sync_rate and "identity.lock()" in sync_rate and "session->cancelled" in sync_rate,
      "sync display uses live matching session")
check("session->settings.rateMode != RtssRateMode::ContentSync" in sync_rate, "custom session is not a sync target")
check("session->desiredRate.load()" in sync_rate and "_access" not in sync_rate, "display reads resolved rate without RTSS I/O")
end = service.split("void RtssService::End() {", 1)[1].split("\n}", 1)[0]
check("StatusChanged.Invoke()" in end, "stopping refreshes display even without a write")
check("session->desiredRate.exchange(rate)" in service, "resolved target change refreshes display")
check("WritePrivateProfile" not in access, "no silent file write fallback")
check('GetProcAddress(_module, "EnumProfiles")' not in access and "GetFileAttributesW(path.c_str())" in access, "reliable existence check without unsafe enumeration")
check("GuardProfile" in access and "GuardProperty" in access and "GuardReload" in access and "_faulted" in access, "native faults quarantined")
check("catch (...) { error = L\"WriteException\"; }" in service, "write exceptions retain save-attempt cleanup")
check("original.fields.contains(key) != after.fields.contains(key)" in access, "restore does not claim a changed expression is identical")
check("timeout && !selectedRunning" in service and "Rtss_Failure_StartTimeout" in service, "launch timeout is a reported failure")

setter = access.split("bool RtssProfileAccess::_SetIfChanged(", 1)[1].split("\n}", 1)[0]
check("_failure.observed != value" in setter and "_Get(property" in setter and "_Set(property, value)" in setter,
      "shared setter only changes different values and checks readback")
for method in ("Apply", "Restore"):
    body = access.split("bool RtssProfileAccess::" + method + "(", 1)[1].split("\n}", 1)[0]
    check('_SetIfChanged("FrametimeLimit"' in body and '_Set("FrametimeLimit"' not in body, method + " skips unchanged time")
check("RtssFailureStage::Setting" in access and "RtssFailureStage::Verify" in access and "RtssFailureStage::Reload" in access,
      "typed transaction failures")
check("TimeModeUnsupported" in access and "Rtss_Failure_TimeMode" in service, "unsupported time mode remains explicit")
check("LogProfileFailure" in service and "observedKnown={} " in service and "nativeFault={} fileError={}" in service,
      "transaction failure logs preserve values and native/file distinction")
check("GetLastError()" not in setter, "SDK BOOL rejection does not use stale last error")
check('_CheckWriteAccess(profile, before.exists, error)' in access and '_CheckWriteAccess(profile, true, error)' in access,
      "Apply/Restore check the caller's file write rights")
probe = access.split("bool RtssProfileAccess::_CheckWriteAccess(", 1)[1].split("\n}", 1)[0]
check("FILE_ADD_FILE" in probe and "FILE_FLAG_BACKUP_SEMANTICS" in probe and "CREATE_NEW" not in probe,
      "new-profile permission probe opens only the existing directory")
check("failure.fileError == ERROR_ACCESS_DENIED" in service and "Rtss_Failure_Permission" in service,
      "permission errors have a specific UI result")

ns = {"msb": "http://schemas.microsoft.com/developer/msbuild/2003"}
project = ET.fromstring(read("src/Magpie/Magpie.vcxproj"))
filters = ET.fromstring(read("src/Magpie/Magpie.vcxproj.filters"))
for tree in (project, filters):
    registered = [n.get("Include") for n in tree.findall(".//msb:ClCompile", ns) + tree.findall(".//msb:ClInclude", ns)]
    for name in ("RtssSettings.h", "ProfileRtss.h", "RtssProfileAccess.h", "RtssProfileAccess.cpp", "RtssService.h", "RtssService.cpp"):
        check(registered.count(name) == 1, "project registration: " + name)

print(f"RTSS source/UI/resource contracts: {checks} checks passed across {len(resource_maps)} languages.")
print("This checks structure only; C++ compilation, API writes, native UI and target FPS remain separate acceptance.")
