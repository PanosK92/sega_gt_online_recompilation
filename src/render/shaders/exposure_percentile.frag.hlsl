ByteAddressBuffer bins:register(t0,space2);
cbuffer Settings:register(b0,space3) { float4 options; }
float main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target0 {
 float total=0; [loop]for(uint i=0;i<128u;i++) total+=bins.Load(i*4u);
 // Trim deep shadow pockets (bottom 15%) and bright sky dome / specular spikes (top 15%)
 // so an open blue sky does not under-expose the sunlit track and cars into gloomy overcast grey.
 float low=total*.15,high=total*.85,cdf=0,sum=0,weight=0;
 [loop]for(uint i=0;i<128u;i++) {
  float count=bins.Load(i*4u); float kept=max(0,min(cdf+count,high)-max(cdf,low));
  sum+=kept*(-16+(i+.5)*.25);weight+=kept;cdf+=count;
 }
 return weight>0?sum/weight:log2(.13);
}
