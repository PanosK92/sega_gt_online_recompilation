// Encodes the linear scRGB image as HDR10 (BT.2020 primaries, PQ curve).
// DLSS and XeSS frame generation reject floating-point swapchains.
Texture2D<float4> image : register(t0, space2);
SamplerState imageSampler : register(s0, space2);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    static const float3x3 bt709ToBt2020 = {
        0.6274040, 0.3292820, 0.0433136,
        0.0690970, 0.9195400, 0.0113612,
        0.0163916, 0.0880132, 0.8955950};
    // scRGB 1.0 is 80 nits and PQ 1.0 is 10000 nits.
    float3 nits = max(mul(bt709ToBt2020, image.SampleLevel(imageSampler, uv, 0).rgb), 0) * 80.0;
    float3 y = pow(saturate(nits / 10000.0), 0.1593017578125);
    return float4(pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375), 1);
}
