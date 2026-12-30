// SPDX-License-Identifier: MIT
// Compiled by Microsoft's FXC. Exercise real SM4 token streams, including
// a second pixel shader reading a dynamically updated constant buffer.
cbuffer Material : register(b0) { float4 tint; };
float4 Position(float4 p : POSITION) : SV_Position { return p; }
float4 Solid() : SV_Target { return float4(1, 0, 0, 1); }
float4 Tinted() : SV_Target { return tint; }
