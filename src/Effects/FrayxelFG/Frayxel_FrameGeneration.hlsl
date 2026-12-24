// Cross-vendor optical-flow Frame Generation powered by Frayxel (D3D11).
// Native backend code replaces this pass and inserts generated frames before
// the captured real frame (Fixed mode) or along a continuous target-FPS grid
// (Adaptive mode).

//!MAGPIE EFFECT
//!VERSION 4
//!SORT_NAME Frayxel_FrameGeneration

//!PARAMETER
//!LABEL Generation Mode
//!DEFAULT 0
//!OPTION 0 Fixed multiplier
//!OPTION 1 Adaptive target FPS
int generationMode;

//!PARAMETER
//!LABEL Frame Multiplier
//!DEFAULT 2
//!MIN 2
//!MAX 4
//!STEP 1
int multiplier;

//!PARAMETER
//!LABEL Target Source
//!DEFAULT 0
//!OPTION 0 Display refresh ratio
//!OPTION 1 Custom FPS
int adaptiveTargetSource;

//!PARAMETER
//!LABEL Refresh Rate Ratio (%)
//!DEFAULT 100
//!MIN 50
//!MAX 100
//!STEP 1
int adaptiveRefreshRatio;

//!PARAMETER
//!LABEL Target FPS
//!DEFAULT 120
//!MIN 30
//!MAX 360
//!STEP 1
int adaptiveTargetFps;

//!PARAMETER
//!LABEL Quality Preset
//!DEFAULT 1
//!MIN 0
//!MAX 2
//!STEP 1
int qualityPreset;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
Texture2D OUTPUT;

//!SAMPLER
//!FILTER POINT
SamplerState sam;

//!PASS 1
//!STYLE PS
//!IN INPUT
//!OUT OUTPUT

MF4 Pass1(float2 pos) {
	return INPUT.SampleLevel(sam, pos, 0);
}
