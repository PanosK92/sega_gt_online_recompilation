#include "ssr_common.hlsli"
Texture2D<float4> litScene : register(t0, space0);
Texture2D<float> hierarchy : register(t1, space0);
Texture2D<float4> normals : register(t2, space0);
Texture2D<float4> material : register(t3, space0);
Texture2D<float4> baseline : register(t4, space0);
Texture2D<float2> blueNoise : register(t5, space0);
SamplerState sceneSampler : register(s0, space0);
SamplerState depthSampler : register(s1, space0);
SamplerState normalSampler : register(s2, space0);
SamplerState materialSampler : register(s3, space0);
SamplerState baselineSampler : register(s4, space0);
SamplerState noiseSampler : register(s5, space0);
RWTexture2D<float4> radiance : register(u0, space1);
RWTexture2D<float> hitConfidence : register(u1, space1);
float FFX_SSSR_LoadDepth(int2 p, int mip)
{
    uint w,h,l; hierarchy.GetDimensions(mip,w,h,l);
    return hierarchy.Load(int3(clamp(p,0,int2(w,h)-1),mip));
}
float3 FFX_SSSR_LoadWorldSpaceNormal(int2 p) { return normals.Load(int3(clamp(p,0,int2(g_buffer_dimensions)-1),0)).xyz; }
float3 FFX_SSSR_ScreenSpaceToViewSpace(float3 p) { return ViewPosition(p); }
#define FFX_SSSR_NO_WAVE_OPS 1
#include "../../../third_party/fidelityfx/ffx_sssr.h"
// AMD SSSR's visible-normal GGX sampling (Heitz, JCGT 2018).
float3 SampleGGXVNDF(float3 Ve,float alpha,float U1,float U2)
{
    float3 Vh=normalize(float3(alpha*Ve.xy,Ve.z));
    float lensq=dot(Vh.xy,Vh.xy);
    float3 T1=lensq>0?float3(-Vh.y,Vh.x,0)*rsqrt(lensq):float3(1,0,0);
    float3 T2=cross(Vh,T1);
    float r=sqrt(U1),phi=6.2831853*U2;
    float t1=r*cos(phi),t2=r*sin(phi),s=.5*(1+Vh.z);
    t2=(1-s)*sqrt(max(0,1-t1*t1))+s*t2;
    float3 Nh=t1*T1+t2*T2+sqrt(max(0,1-t1*t1-t2*t2))*Vh;
    return normalize(float3(alpha*Nh.xy,max(0,Nh.z)));
}
float3 decode(float3 x) { x=max(x,0.0); return lerp(x/12.92,pow((x+.055)/1.055,2.4),step(.04045,x)); }
[numthreads(8,8,1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
    if(any(pixel>=g_buffer_dimensions)) return;
    hitConfidence[pixel]=0;
    float4 m=material.Load(int3(pixel,0));
    float z=hierarchy.Load(int3(pixel,0));
    if(z>=1 || m.a>=.8 || max(m.r,max(m.g,m.b))<.0001) { radiance[pixel]=0; return; }
    float2 uv=(pixel+.5)*g_inv_buffer_dimensions;
    float3 p=ViewPosition(float3(uv,z)), n=normalize(normals.Load(int3(pixel,0)).xyz);
    float3 tangent=normalize(cross(abs(n.z)<.999?float3(0,0,1):float3(0,1,0),n)), bitangent=cross(n,tangent);
    float3 v=-normalize(p);
    float2 random=frac(blueNoise.Load(int3(pixel%128,0)) + (g_frame_index & 255)*1.61803398875);
    float3 sample=SampleGGXVNDF(float3(dot(v,tangent),dot(v,bitangent),dot(v,n)),max(m.a*m.a,.001),random.x,random.y);
    float3 h=sample.x*tangent+sample.y*bitangent+sample.z*n;
    float3 direction=reflect(-v,h);
    float stepScale=direction.z<-1e-4 ? min(1.0,(p.z*0.5)/-direction.z) : 1.0;
    float3 origin=float3(uv,z), ray=ProjectView(p+direction*stepScale)-origin;
    bool hitValid=false;
    float3 hit=FFX_SSSR_HierarchicalRaymarch(origin,ray,m.a<.02,g_buffer_dimensions,0,0,72,hitValid);
    float3 hitView=ViewPosition(hit);
    float3 delta=hitView-p;
    float thickness=g_projection.w>1.5 ? max(.18,hitView.z*.025) : max(.08,p.z*.001);
    float confidence=hitValid && dot(direction,n)>0 ? FFX_SSSR_ValidateHit(hit,uv,delta,g_buffer_dimensions,thickness) : 0;
    // Keep the material's layered, parallax-corrected environment in denoiser
    // neighborhoods. The composite retains the exact shaded baseline on misses.
    float3 fallback=baseline.Load(int3(pixel,0)).rgb/max(m.rgb,.0001);
    float3 color=litScene.SampleLevel(sceneSampler,saturate(hit.xy),0).rgb;
    if(g_projection.w!=1) color=decode(color);
    hitConfidence[pixel]=confidence;
    radiance[pixel]=float4(confidence>0?color:fallback,confidence>0?min(length(delta),1000):0);
}
