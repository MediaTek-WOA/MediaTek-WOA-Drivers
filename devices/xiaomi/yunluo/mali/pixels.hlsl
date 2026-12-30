// SPDX-License-Identifier: MIT
float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 pos = float2((id << 1) & 2, id & 2);
    return float4(pos * float2(2, -2) + float2(-1, 1), 0.5, 1);
}

float4 solid() : SV_Target
{
    return float4(0, 1, 0, 1);
}

Texture2D source : register(t0);
SamplerState pointSampler : register(s1);
float4 sampled(float4 pos : SV_Position) : SV_Target
{
    return source.Sample(pointSampler, pos.xy / 128.0);
}

float4 fetched(float4 pos : SV_Position) : SV_Target
{
    return source.Load(int3(int2(pos.xy), 0));
}
