# Lightweight source-level validation for the HDR mechanical slice.
# This script does not compile; it checks that the required configuration,
# protocol, dispatcher, diagnostics, and capture-processor scaffolding is
# present in the expected source files. Run from the repository root:
#
#   powershell -ExecutionPolicy Bypass -File scripts\Run-HdrMechanicalValidation.ps1

$ErrorActionPreference = 'Stop'

function Assert-Contains {
    param(
        [string]$Path,
        [string[]]$Expected,
        [string]$Label
    )

    if (-not (Test-Path $Path)) {
        throw "Missing file: $Path ($Label)"
    }

    $content = Get-Content $Path -Raw
    foreach ($needle in $Expected) {
        if (-not $content.Contains($needle)) {
            throw "Missing '$needle' in $Path ($Label)"
        }
    }

    Write-Host "PASS $Label"
}

$root = Split-Path -Parent $PSScriptRoot
$core = Join-Path $root 'src\Magpie.Core'
$app = Join-Path $root 'src\Magpie'

Assert-Contains (Join-Path $core 'include\ScalingOptions.h') @(
    'EnableHdrCompatibility = 1 << 23',
    'DEFINE_FLAG_ACCESSOR(IsHdrCompatibilityEnabled, ScalingFlags::EnableHdrCompatibility, flags)'
) 'ScalingOptions flag/accessor'

Assert-Contains (Join-Path $core 'ScalingOptions.cpp') @(
    'IsHdrCompatibilityEnabled: {}',
    'IsHdrCompatibilityEnabled(),'
) 'ScalingOptions log'

Assert-Contains (Join-Path $app 'Profile.h') @(
    'DEFINE_FLAG_ACCESSOR(IsHdrCompatibilityEnabled, ScalingFlags::EnableHdrCompatibility, scalingFlags)'
) 'Profile flag accessor'

Assert-Contains (Join-Path $app 'AppSettings.cpp') @(
    'writer.Key("enableHdrCompatibility")',
    'writer.Bool(profile.IsHdrCompatibilityEnabled())',
    'JsonHelper::ReadBoolFlag(profileObj, "enableHdrCompatibility", ScalingFlags::EnableHdrCompatibility, profile.scalingFlags);'
) 'Profile save/load'

Assert-Contains (Join-Path $app 'ProfileViewModel.idl') @('Boolean IsHdrCompatibilityEnabled;') 'ProfileViewModel idl'
Assert-Contains (Join-Path $app 'ProfileViewModel.h') @('bool IsHdrCompatibilityEnabled() const noexcept;') 'ProfileViewModel header'
Assert-Contains (Join-Path $app 'ProfileViewModel.cpp') @('ProfileViewModel::IsHdrCompatibilityEnabled') 'ProfileViewModel cpp'

Assert-Contains (Join-Path $core 'HdrFrame.h') @(
    'struct HdrFormatRoute',
    'effectId',
    'optionId',
    'inputFormat',
    'outputFormat',
    'inputTransfer',
    'outputTransfer',
    'inputRange',
    'outputRange',
    'alphaMode',
    'evidenceLevel',
    'hdrNative',
    'adapterProfile',
    'defaultForHdr',
    'defaultForSdr'
) 'HDR route data structure'

Assert-Contains (Join-Path $core 'HdrProtocol.h') @(
    'SelectDefaultHdrRoute',
    'SelectDefaultSdrRoute',
    'GetAcceptedFormatRoutes',
    'GetHdrNativeFormatRoutes',
    'GetHdrAdapterFormatRoutes',
    'SerializeHdrFormatRoute'
) 'HDR protocol helpers'

Assert-Contains (Join-Path $core 'HdrAdapterDispatcher.h') @(
    'class HdrAdapterDispatcher',
    'DXGI_FORMAT_R16G16B16A16_FLOAT',
    'forwardParameters',
    'inverseParameters'
) 'HDR adapter dispatcher'

Assert-Contains (Join-Path $core 'HdrAdapterDispatcher.cpp') @(
    'case HdrAdapterProfile::DirectFP16',
    'case HdrAdapterProfile::BoundedHDR',
    'case HdrAdapterProfile::SDRCompatible',
    'case HdrAdapterProfile::ConditionalFP16',
    'case HdrAdapterProfile::Unknown',
    'case HdrAdapterProfile::PresentationTerminal'
) 'HDR adapter profiles'

Assert-Contains (Join-Path $core 'HdrDiagnostics.h') @(
    'struct HdrDiagnostics',
    'hdrOptionEnabled',
    'captureMethod',
    'sourceFormat',
    'sourceColorDescription',
    'canonicalFormat',
    'selectedAdapterProfile',
    'selectedRouteId',
    'conversionPath',
    'fallbackReason'
) 'HDR diagnostics record'

Assert-Contains (Join-Path $core 'HdrCaptureProcessor.h') @(
    'Process(',
    'GetCanonicalTexture()',
    'GetFrameMetadata()',
    'ResetForResize()',
    'LastAssumption()'
) 'HdrCaptureProcessor interface'

Assert-Contains (Join-Path $core 'DLSSNRFilter.cpp') @(
    '.experimentalHdr = DlssnrExperimentProtocol{ .enabled = hdrEnabled, .scale = 1.0f }',
    'static_assert(sizeof(ResampleConstants) == 128);',
    'void EncodeHdrProxyInput(',
    'ComputeHdrProxyParams('
) 'DLSSNR HDR Scheme B boundary'

Assert-Contains (Join-Path $core 'GroupBHdrRoutes.cpp') @(
    'MakeRoute("DLSSNR", "hdr-linear-fp16"',
    'HdrAdapterProfile::DirectFP16',
    'route.alphaMode = HdrAlphaMode::Preserve;'
) 'DLSSNR DirectFP16 HDR route'

Assert-Contains (Join-Path $core 'include\HdrEffectCapability.h') @(
    '"DLSS\\DLSS_ZeroMV"',
    '"DLSS\\DLSS_ZeroMV_Jitter"',
    '"DLSS\\DLSS_OpticalFlow"'
) 'Legacy DLSS NativeHdr capability'

Assert-Contains (Join-Path $core 'DLSSFrameGenerator.cpp') @(
    'optionalParams.colorBuffersHDR = impl.colorBuffersHdr;'
) 'DLSSFG HDR colorBuffersHDR flag'

Assert-Contains (Join-Path $core 'AmdOpticalFlowProvider.cpp') @(
    'const bool isLinearHdr =',
    'if (isLinearHdr)'
) 'AMD OF all-mode HDR luma compression'

Assert-Contains (Join-Path $core 'NvidiaOpticalFlowProvider.cpp') @(
    'float InvWhiteScale;',
    'const float invWhiteScale = 80.0f / sdrWhiteNits;'
) 'NVIDIA OF white-normalized HDR conversion'

Assert-Contains (Join-Path $core 'NativeEffectBackendFactory.cpp') @(
    'if (!hdrEnabled) {',
    'if (IsSuperResolutionEffect(effectName)) {',
    'auto backend = std::make_unique<DLSSNRMultiPass>();',
    'backend->SetDlssHdrProtocol(hdrProtocol);'
) 'Native backend SDR/HDR factory path'

Assert-Contains (Join-Path $core 'Renderer.cpp') @(
    'if (!hdrEnabled) {',
    'return {};'
) 'Renderer HDR route global gate'

Assert-Contains (Join-Path $core 'XeSSUpscaler.cpp') @(
    'if (!hdrEnabled) {',
    'inputDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||',
    'outputDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM',
    '(impl->hdrEnabled ? COLOR_CONVERT_HLSL : COLOR_CONVERT_LDR_HLSL)',
    'initParams.initFlags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;'
) 'XeSS SDR U8 contract'

Assert-Contains (Join-Path $core 'XeSSFGPresenter.cpp') @(
    'colorDesc.Format = XeSSFGWorker::ColorFormat(impl.hdrEnabled);',
    'impl->hdrEnabled = options.IsHdrCompatibilityEnabled();'
) 'XeSSFG terminal format boundary'

Assert-Contains (Join-Path $core 'FSR2Upscaler.cpp') @(
    'if (_hdrProtocol.hdrColorInput) {',
    '_exposure ? L"FSR2_Exposure" : L"FSR2_AutoExposure"'
) 'FSR2 exposure boundary'

Assert-Contains (Join-Path $core 'RTXVideoDenoiser.cpp') @(
    'ResolveRtxVideoTransferScales(_hdrBoundary.hdrEnabled',
    'inputScale = isFloatFormat(inputFormat) ? 255.0f : 1.0f;',
    'if (!_hdrBoundary.hdrEnabled) {'
) 'RTX Video SDR U8 boundary'

Assert-Contains (Join-Path $core 'include\EffectCompiler.h') @(
    'static constexpr uint32_t HdrCompatibility = 1u << 12;'
) 'Effect cache HDR variant flag'

Assert-Contains (Join-Path $core 'EffectCompiler.cpp') @(
    'macros.emplace_back("MP_HDR_SATURATE",',
    'macros.emplace_back("MP_HDR_ALPHA",',
    'macros.emplace_back("MP_HDR_COMPATIBILITY", "1");'
) 'Effect shader HDR variants'

Assert-Contains (Join-Path $core 'NvidiaOpticalFlowProvider.cpp') @(
    'HasFormat(inputFormats, DXGI_FORMAT_B8G8R8A8_UNORM)',
    'inputDxgiFormat = DXGI_FORMAT_B8G8R8A8_UNORM;',
    'hdrToNvofShader'
) 'NVIDIA Optical Flow input contract'

Assert-Contains (Join-Path $core 'PassThroughFrames.cpp') @(
    'constexpr char REFERENCE_LDR_HLSL[]',
    'constexpr char REFERENCE_HDR_HLSL[]',
    'hdrEnabled ? REFERENCE_HDR_HLSL : REFERENCE_LDR_HLSL'
) 'Pass-through SDR shader contract'

Write-Host ''
Write-Host 'All HDR mechanical source-level validation checks passed.'
