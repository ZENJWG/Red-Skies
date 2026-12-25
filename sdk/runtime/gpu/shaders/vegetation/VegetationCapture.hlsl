// What a draw of the terrain's capture is given (VegetationCaptureVS). Its class is known at run time only.
cbuffer C : register(b0) {
    float4 win;      // the window's corner xz, 1/its side, whether its texture is known
    float4 sunc;     // toward the sun
    float4 sunl;     // its light
    float4 skyl;     // the sky's
};
cbuffer CK : register(b1) { uint vegClass; };
Texture2D<float4> ground : register(t0);
SamplerState wraps : register(s1);
#define VEG_CLASS vegClass
