"""Static regression guards for WinUI XAML safety and Beta 2 resource keys."""

from pathlib import Path
import re
import xml.etree.ElementTree as ET

REPO = Path(__file__).resolve().parents[1]
X_NS = "{http://schemas.microsoft.com/winfx/2006/xaml}"
LOCAL_NS = "{using:Magpie}"


def check_header_action_xload() -> None:
    """PageFrame.HeaderAction is a plain WinRT property, so direct children must never use x:Load."""
    for xaml_path in sorted((REPO / "src/Magpie").glob("*.xaml")):
        root = ET.fromstring(xaml_path.read_text(encoding="utf-8-sig"))
        for elem in root.iter():
            if elem.tag == f"{LOCAL_NS}PageFrame.HeaderAction":
                for child in elem:
                    assert f"{X_NS}Load" not in child.attrib, (
                        f"{xaml_path.name}: {child.tag} directly inside PageFrame.HeaderAction must not use x:Load"
                    )


def check_unsafe_resource_lookups() -> None:
    """Global/theme XAML resources must never be looked up via throwing local Resources().Lookup()."""
    forbidden_global_keys = (
        "AccentButtonStyle",
        "SubtleFillColorSecondaryBrush",
        "CardStrokeColorDefaultBrush",
    )
    pattern = re.compile(
        r"Resources\(\)\s*\.\s*Lookup\([^)]*(?:" + "|".join(forbidden_global_keys) + r")"
    )
    for cpp_path in sorted((REPO / "src/Magpie").glob("*.cpp")):
        text = cpp_path.read_text(encoding="utf-8-sig")
        match = pattern.search(text)
        assert match is None, f"{cpp_path.name}: unsafe Resources().Lookup for global/theme key: {match.group(0)}"


def check_resw_parity_and_timer_keys() -> None:
    """All 3 active UI locales must remain valid XML with key parity and timer button strings."""
    locales = ("en-US", "zh-Hans", "zh-Hant")
    required_timer_keys = (
        "Home_Activation_Timer_StartFullscreen",
        "Home_Activation_Timer_StartWindowed",
        "Home_Activation_Timer_FullscreenTooltip",
        "Home_Activation_Timer_WindowedTooltip",
    )
    key_maps: dict[str, dict[str, str]] = {}
    for locale in locales:
        path = REPO / f"src/Magpie/Resources.language-{locale}.resw"
        root = ET.fromstring(path.read_text(encoding="utf-8-sig"))
        entries: dict[str, str] = {}
        for data in root.findall("data"):
            name = data.get("name")
            assert name, f"{path.name}: empty <data name>"
            entries[name] = data.findtext("value") or ""
        for req in required_timer_keys:
            assert entries.get(req), f"{path.name}: missing or empty required timer key '{req}'"
        key_maps[locale] = entries

    base_keys = set(key_maps["en-US"].keys())
    for locale in ("zh-Hans", "zh-Hant"):
        other_keys = set(key_maps[locale].keys())
        missing = sorted(base_keys - other_keys)
        extra = sorted(other_keys - base_keys)
        assert not missing and not extra, (
            f"{locale} resw key mismatch vs en-US: missing={missing[:10]}, extra={extra[:10]}"
        )


if __name__ == "__main__":
    check_header_action_xload()
    check_unsafe_resource_lookups()
    check_resw_parity_and_timer_keys()
    print("OK: check_xaml_safety.py passed")
