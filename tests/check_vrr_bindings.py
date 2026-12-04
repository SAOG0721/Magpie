"""Check VRR integration boundaries without compiling or running Magpie.

These source/XML checks do not establish C++ compilation, driver behavior,
hardware eligibility, G-SYNC activation, input behavior, or performance.
"""
from pathlib import Path
import re
import xml.etree.ElementTree as ET

repo = Path(__file__).resolve().parents[1]


def read(path):
    return (repo / path).read_text(encoding="utf-8-sig")


xaml = ET.fromstring(read("src/Magpie/ProfilePage.xaml"))
x = "{http://schemas.microsoft.com/winfx/2006/xaml}"
group = next(node for node in xaml.iter() if node.get(x + "Name") == "FrameRefreshGroup")
sync_card = next(node for node in group if node.get(x + "Uid") == "FrameRefresh_SyncMode")
assert "Visibility" not in sync_card.attrib, "Sync mode (incl. VRR) is always directly accessible in unified Frame Refresh"
assert "FrameRefresh_Mode" not in ET.tostring(group, encoding="unicode")
sync_combo = next(node for node in sync_card.iter() if node.get(x + "Uid") == "FrameRefresh_SyncMode_Input")
assert sync_combo.get("SelectedIndex") == "{x:Bind ViewModel.SyncModeIndex, Mode=TwoWay}"
sync_items = [child.get(x + "Uid") for child in sync_combo]
assert sync_items == [
    "FrameRefresh_SyncMode_Default",
    "FrameRefresh_SyncMode_VSync",
    "FrameRefresh_SyncMode_AllowTearing",
    "FrameRefresh_SyncMode_VRR",
], sync_items
queue_card = next(node for node in group if node.get(x + "Uid") == "FrameRefresh_TargetFrameQueue")
queue_combo = next(node for node in queue_card.iter() if node.get(x + "Uid") == "FrameRefresh_TargetFrameQueue_Input")
assert queue_combo.get("SelectedIndex") == "{x:Bind ViewModel.TargetFrameQueueIndex, Mode=TwoWay}"
render_perf_group = next(node for node in xaml.iter() if node.get(x + "Uid") == "Profile_RenderPerformance")
render_perf_uids = {node.get(x + "Uid") for node in render_perf_group.iter() if node.get(x + "Uid")}
render_perf_names = {node.get(x + "Name") for node in render_perf_group.iter() if node.get(x + "Name")}
assert "GraphicsCardSettingsCard" in render_perf_names
assert "Profile_RenderPerformance_GpuPriority" in render_perf_uids
assert "Profile_RenderPerformance_CpuPriority" in render_perf_uids
assert "Profile_Advanced_DisableDirectFlip" in render_perf_uids
idl = read("src/Magpie/ProfileViewModel.idl")
assert "Boolean IsVRREnabled;" in idl
assert "Int32 SyncModeIndex;" in idl
assert "Int32 TargetFrameQueueIndex;" in idl
assert "Int32 GpuPriorityIndex;" in idl
assert "Int32 CpuPriorityIndex;" in idl
assert "_data->frameRefresh.vrrEnabled" in read("src/Magpie/ProfileViewModel.cpp")
model = read("src/Magpie.Core/include/FrameRefreshSettings.h")
assert "bool vrrEnabled = false;" in model
assert "MERGE_REFRESH(vrrEnabled)" in model
assert "options.isVRREnabled = effective.vrrEnabled;" in model
serialization = read("src/Magpie/ProfileFrameRefresh.h")
assert 'boolean("vrrEnabled", result.vrrEnabled);' in serialization
assert 'writer.Key("vrrEnabled"); writer.Bool(s.vrrEnabled);' in serialization
assert '"vrr"' not in serialization, "Dormant global field was migrated"
service = read("src/Magpie/ScalingService.cpp")
assert "options.isVRREnabled = false;" not in service
assert "ApplyFrameRefreshSettings(options, profile.frameRefresh, false)" in service
for lang in ("en-US", "zh-Hans", "zh-Hant"):
    nodes = ET.fromstring(read(f"src/Magpie/Resources.language-{lang}.resw")).findall("data")
    values = {node.get("name"): node.findtext("value") for node in nodes}
    assert len(nodes) == len(values), f"Duplicate resources: {lang}"
    for key in (
        "FrameRefresh_VRR.Header",
        "FrameRefresh_VRR.Description",
        "FrameRefresh_VRR_Input.OffContent",
        "FrameRefresh_VRR_Input.OnContent",
        "FrameRefresh_VRR_Input.[using:Windows.UI.Xaml.Automation]AutomationProperties.Name",
        "FrameRefresh_SyncMode.Header",
        "FrameRefresh_SyncMode.Description",
        "FrameRefresh_SyncMode_Default.Content",
        "FrameRefresh_SyncMode_VSync.Content",
        "FrameRefresh_SyncMode_AllowTearing.Content",
        "FrameRefresh_SyncMode_VRR.Content",
        "FrameRefresh_TargetFrameQueue.Header",
        "FrameRefresh_TargetFrameQueue_Auto.Content",
        "Profile_RenderPerformance.Header",
        "Profile_RenderPerformance_GpuPriority.Header",
        "Profile_RenderPerformance_CpuPriority.Header",
    ):
        assert values[key], (lang, key)

def strip_cpp_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", text)


for name in ("AdaptivePresenter", "XeSSFGPresenter"):
    source = read(f"src/Magpie.Core/{name}.cpp")
    combined = source if name == "AdaptivePresenter" else (source + "\n" + read("src/Magpie.Core/XeSSFGWorker.cpp"))
    combined_code = strip_cpp_comments(combined)
    assert "_vrr.CreationFlags()" in combined and "_vrr.ResizeFlags()" in combined
    assert ("_PresentWithVRR(" in combined or
            ("_PrepareAsyncVRRPresent(" in combined and "_CompleteAsyncVRRPresent(" in combined))
    assert "DXGI_SWAP_EFFECT_FLIP_DISCARD" in combined
    assert "DXGI_MWA_NO_ALT_ENTER" in combined
    if name == "AdaptivePresenter":
        assert "DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT" in source
    else:
        # XeSS-FG proxy swap chain in XeSSFGWorker.cpp intentionally omits WaitLat1
        # to avoid DWM throughput halving on libxess_fg 1.3.1.78, while
        # XeSSFGPresenter delegates UI/cursor to True-Dormant IndependentOverlayLayer.
        worker_code = strip_cpp_comments(read("src/Magpie.Core/XeSSFGWorker.cpp"))
        assert "DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT" not in worker_code
        assert "IndependentOverlayLayer" in strip_cpp_comments(source)
        overlay_code = strip_cpp_comments(read("src/Magpie.Core/IndependentOverlayLayer.cpp"))
        overlay_hdr = strip_cpp_comments(read("src/Magpie.Core/IndependentOverlayLayer.h"))
        assert "CreateVirtualSurface(" in overlay_code
        assert "CreateSwapChain" not in overlay_code and "IDXGISwapChain" not in overlay_hdr
    assert "DXGI_PRESENT_ALLOW_TEARING" not in combined_code, "Presenter bypasses shared policy"
    assert not re.search(r"\.Flags\s*=.*isVRREnabled", combined_code), "Mutable request used as immutable swap-chain flags"
base = read("src/Magpie.Core/PresenterBase.cpp")
assert "flags && hr == DXGI_ERROR_INVALID_CALL" in base
assert "_vrr.RejectPresent();" in base
assert "active=unknown vendorCompatibilityRequested=" in base
xess = read("src/Magpie.Core/XeSSFGPresenter.cpp")
assert "_PrepareAsyncVRRPresent()" in xess and "_CompleteAsyncVRRPresent(" in xess
assert "_PresentWithVRR(_dxgiSwapChain.get(), true)" in read("src/Magpie.Core/AdaptivePresenter.cpp")

ns = "{http://schemas.microsoft.com/developer/msbuild/2003}"
project = ET.fromstring(read("src/Magpie.Core/Magpie.Core.vcxproj"))
filters = ET.fromstring(read("src/Magpie.Core/Magpie.Core.vcxproj.filters"))
for root in (project, filters):
    assert sum(node.get("Include") == "VRRPresentationPolicy.h" for node in root.iter(ns + "ClInclude")) == 1

print("VRR model/UI/localization/project/presentation source contracts passed (no compilation or hardware proof).")
