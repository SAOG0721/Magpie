// Executed by the color-component adapter / RTX Video HDR backend.
//!MAGPIE EFFECT
//!VERSION 4
//!SORT_NAME SDR to HDR

//!PARAMETER
//!LABEL Mode
//!DEFAULT 0
//!OPTION 0 Auto (restore bridge if paired, else map SDR)
//!OPTION 1 Standalone SDR → HDR (manual white)
//!OPTION 2 Restore upstream HDR → SDR bridge
int mode;

//!PARAMETER
//!LABEL SDR white brightness (nits)
//!DEFAULT 203
//!MIN 8
//!MAX 10000
//!STEP 1
float nativeWhiteNits;

//!TEXTURE
Texture2D INPUT;
//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
Texture2D OUTPUT;
//!SAMPLER
//!FILTER LINEAR
SamplerState sam;
//!PASS 1
//!STYLE PS
//!IN INPUT
//!OUT OUTPUT
MF4 Pass1(float2 pos) { return INPUT.SampleLevel(sam, pos, 0); }
