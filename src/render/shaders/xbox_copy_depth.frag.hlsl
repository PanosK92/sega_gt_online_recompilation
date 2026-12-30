Texture2D<float> sceneDepth : register(t0, space2);
SamplerState pointClamp : register(s0, space2);

float main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Depth
{
    return sceneDepth.SampleLevel(pointClamp, uv, 0);
}
