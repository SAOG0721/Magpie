// Experimental fixed 2x SDR marker. FSR3FGPresenter processes final color.
// External motion is required; default AMDOF Quality supplements FSR internal OF.

//!MAGPIE EFFECT
//!VERSION 4
//!SORT_NAME FSR3_FrameGeneration

//!PARAMETER
//!LABEL Optical Flow Method
//!DEFAULT 1
//!OPTION 1 AMDOF
//!OPTION 2 NVOF
//!OPTION 3 Laminar DIS++
//!OPTION 4 Laminar CPM-LK
int opticalFlowMethod;

//!PARAMETER
//!LABEL OF Quality
//!DEFAULT 1
//!OPTION 0 Performance
//!OPTION 1 Quality
//!OPTION 2 High Quality
int amdOpticalFlowMode;

//!PARAMETER
//!LABEL OF Quality
//!DEFAULT 2
//!OPTION 1 Performance
//!OPTION 2 Balanced
//!OPTION 3 Quality
//!OPTION 4 High Quality
//!OPTION 5 Highest Quality
int nvidiaOpticalFlowQuality;

//!PARAMETER
//!LABEL OF Quality
//!DEFAULT 2
//!OPTION 0 Performance
//!OPTION 1 Balanced
//!OPTION 2 Quality
int laminarOpticalFlowQuality;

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
