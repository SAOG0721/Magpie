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


def check_no_xbind_in_resources() -> None:
    """WinUI lazily instantiates ResourceDictionary items, so {x:Bind} inside *.Resources causes null derefs."""
    def walk(elem: ET.Element, in_resources: bool, in_template: bool, filename: str) -> None:
        tag = elem.tag.split("}")[-1]
        now_res = in_resources or tag.endswith(".Resources") or tag == "ResourceDictionary"
        now_tpl = in_template or tag in ("DataTemplate", "ControlTemplate", "ItemsPanelTemplate")
        if now_res and not now_tpl:
            for attr, val in elem.attrib.items():
                assert "{x:Bind" not in val, (
                    f"{filename}: {{x:Bind}} found inside ResourceDictionary on <{tag} {attr.split('}')[-1]}=\"{val}\">"
                )
        for child in elem:
            walk(child, now_res, now_tpl, filename)

    for xaml_path in sorted((REPO / "src/Magpie").glob("*.xaml")):
        root = ET.fromstring(xaml_path.read_text(encoding="utf-8-sig"))
        walk(root, False, False, xaml_path.name)


def check_xuid_property_types() -> None:
    """x:Uid resource property suffixes must match the target XAML element type."""
    root = ET.fromstring((REPO / "src/Magpie/Resources.language-en-US.resw").read_text(encoding="utf-8-sig"))
    uid_props: dict[str, set[str]] = {}
    for data in root.findall("data"):
        name = data.get("name", "")
        if "." in name:
            uid, prop = name.split(".", 1)
        elif "/" in name:
            uid, prop = name.split("/", 1)
        else:
            continue
        uid_props.setdefault(uid, set()).add(prop)

    bad_prop_for_tag = {
        "Button": {"Text"},
        "ToggleButton": {"Text"},
        "CheckBox": {"Text"},
        "HyperlinkButton": {"Text"},
        "ComboBoxItem": {"Text"},
        "TextBlock": {"Content", "Header"},
        "MenuFlyoutItem": {"Content", "Header"},
        "NavigationViewItem": {"Text"},
    }
    for xaml_path in sorted((REPO / "src/Magpie").glob("*.xaml")):
        xroot = ET.fromstring(xaml_path.read_text(encoding="utf-8-sig"))
        for elem in xroot.iter():
            uid = elem.get(f"{X_NS}Uid")
            if not uid:
                continue
            tag = elem.tag.split("}")[-1]
            props = uid_props.get(uid, set())
            bad = props & bad_prop_for_tag.get(tag, set())
            assert not bad, (
                f"{xaml_path.name}: <{tag} x:Uid=\"{uid}\"> references invalid resource property {sorted(bad)}"
            )


def check_no_orphan_locale_keys() -> None:
    """No locale .resw may define a key missing from en-US/zh-Hans/zh-Hant (prevents PRI263 XAML crashes)."""
    core_locales = ("en-US", "zh-Hans", "zh-Hant")
    all_maps: dict[str, set[str]] = {}
    for path in sorted((REPO / "src/Magpie").glob("Resources.language-*.resw")):
        lang = path.stem.split("language-", 1)[1]
        root = ET.fromstring(path.read_text(encoding="utf-8-sig"))
        all_maps[lang] = {d.get("name", "") for d in root.findall("data")}

    all_keys = set().union(*all_maps.values())
    orphans: list[str] = []
    for key in sorted(all_keys):
        missing = [loc for loc in core_locales if key not in all_maps.get(loc, set())]
        if missing:
            orphans.append(f"{key} (missing in {missing})")
    assert not orphans, f"Orphan locale keys found (causes PRI263 runtime crash): {orphans[:10]}"


def check_textbox_context_flyout() -> None:
    """Every XAML <TextBox> must override ContextFlyout (GH#1070 multi-XAML-Island crash)."""
    for xaml_path in sorted((REPO / "src/Magpie").glob("*.xaml")):
        root = ET.fromstring(xaml_path.read_text(encoding="utf-8-sig"))
        for elem in root.iter():
            tag = elem.tag.split("}")[-1]
            if tag != "TextBox":
                continue
            has_attr = "ContextFlyout" in elem.attrib
            has_child = any(child.tag.split("}")[-1] == "TextBox.ContextFlyout" for child in elem)
            assert has_attr or has_child, (
                f"{xaml_path.name}: <TextBox> missing ContextFlyout (must use local:TextMenuFlyout per GH#1070)"
            )


if __name__ == "__main__":
    check_header_action_xload()
    check_unsafe_resource_lookups()
    check_no_xbind_in_resources()
    check_xuid_property_types()
    check_resw_parity_and_timer_keys()
    check_no_orphan_locale_keys()
    check_textbox_context_flyout()
    print("OK: check_xaml_safety.py passed")
