// Extracts how much HUD covers each pixel, which HUD draws leave in the final frame's alpha.
Texture2D<float4> frame : register(t0, space2);
SamplerState frameSampler : register(s0, space2);

float main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    return saturate(frame.SampleLevel(frameSampler, uv, 0).a);
}
