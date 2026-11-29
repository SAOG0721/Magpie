"""Extract production window-capture launch-mode persistence & resolution for CPU tests."""
from pathlib import Path
import sys

repo = Path(__file__).resolve().parents[1]
out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)

def read(rel: str) -> str:
    return (repo / rel).read_text(encoding='utf-8-sig')

def block(source: str, signature: str) -> str:
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

json_helper = read('src/Magpie/JsonHelper.cpp')
app_settings = read('src/Magpie/AppSettings.cpp')
scaling_service = read('src/Magpie/ScalingService.cpp')
home_page = read('src/Magpie/HomePage.cpp')

read_bool = block(json_helper, 'bool JsonHelper::ReadBool(')

ser_start = app_settings.index('\tif (data._lastWindowCaptureWindowed.has_value()) {')
ser_end = app_settings.index('\n\twriter.EndObject();', ser_start)
serialize_block = app_settings[ser_start:ser_end]

load_start = app_settings.index('\t_lastWindowCaptureWindowed.reset();')
load_end = app_settings.index('\n\tJsonHelper::ReadBool(root, "enableStatisticsForDynamicDetection"', load_start)
load_block = app_settings[load_start:load_end]

setter_block = block(app_settings, 'void AppSettings::SetLastWindowCaptureWindowed(')

res_start = scaling_service.index('\t\tconst std::optional<bool> preferredWindowed = options.preferredWindowed.has_value()')
res_end = scaling_service.index('\n\t\tif (!result.preview.windowed && profile.multiMonitorUsage', res_start)
resolve_block = scaling_service[res_start:res_end]

# Verify HomePage dialog wiring contracts.
assert 'std::optional<bool> preferredWindowed = settings.LastWindowCaptureWindowed();' in home_page
assert 'opts.preferredWindowed = preferredWindowed;' in home_page
assert 'preferredWindowed = false;' in home_page
assert 'preferredWindowed = true;' in home_page
assert 'preferredWindowed.reset()' not in home_page
assert 'AppSettings::Get().SetLastWindowCaptureWindowed(*windowedOverride);' in home_page
assert 'AppSettings::Get().SetLastWindowCaptureWindowed(*preferredWindowed);' in home_page
assert 'AppSettings::Get().SetLastWindowCaptureWindowed(launchPreview.windowed);' in home_page

(out / 'WindowCaptureReadBool.inc').write_text(read_bool + '\n', encoding='utf-8')
(out / 'WindowCaptureSerialize.inc').write_text(serialize_block + '\n', encoding='utf-8')
(out / 'WindowCaptureLoad.inc').write_text(load_block + '\n', encoding='utf-8')
(out / 'WindowCaptureSetter.inc').write_text(setter_block + '\n', encoding='utf-8')
(out / 'WindowCaptureResolve.inc').write_text(resolve_block + '\n', encoding='utf-8')
print('Extracted production window-capture launch-mode persistence & resolution.')
