// avr.dll screen-space ground drawing (needs MSAA off: the depth buffer is an INTZ texture).
// Rebuilds each pixel's map position from depth and looks up the decal texture there, so the shapes land
// on everything that was drawn: terrain, buildings, trees, rocks. Output is premultiplied (ONE, INVSRCALPHA).

sampler2D sDepth : register(s0);  // INTZ, point
sampler2D sDecal : register(s1);  // the decal texture (premultiplied), linear, clamp

float4 cScreen : register(c0);                   // 1/w, 1/h, w, h
row_major float4x4 cInvProj0 : register(c1);     // world band (c1..c4)
row_major float4x4 cInvProj1 : register(c5);     // far terrain band (c5..c8)
float4 cBand : register(c9);                     // band0 minZ, maxZ, band1 minZ, maxZ
float4 cMisc : register(c10);                    // depth where the sky starts, far band known, slope lo, slope hi
row_major float4x4 cViewToWorld : register(c11); // c11..c14
float4 cOffset : register(c15);                  // camera-relative rendering: camera map position
float4 cDecal : register(c16);                   // decal square x0, y0, 1/size
float4 cZ : register(c17);                       // zMid, zBand, 1 / fade length

float3 ViewPos(float2 uv, float d)
{
    float4 ndc = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
    float4 p;
    if (d <= cBand.y + 0.002 || cMisc.y < 0.5) {
        ndc.z = saturate((d - cBand.x) / (cBand.y - cBand.x));
        p = mul(ndc, cInvProj0);
    } else {
        ndc.z = saturate((d - cBand.z) / (cBand.w - cBand.z));
        p = mul(ndc, cInvProj1);
    }
    return p.xyz / p.w;
}

float4 main(float2 vpos : VPOS) : COLOR
{
    float2 uv = (vpos + 0.5) * cScreen.xy;
    float d = tex2Dlod(sDepth, float4(uv, 0, 0)).r;
    float3 W = mul(float4(ViewPos(uv, d), 1), cViewToWorld).xyz + cOffset.xyz;
    // gradients before any branch
    float3 n = normalize(cross(ddx(W), ddy(W)));
    float2 duv = (W.xy - cDecal.xy) * cDecal.z;
    float4 c = tex2Dlod(sDecal, float4(duv, 0, 0));
    float inside = step(0, duv.x) * step(duv.x, 1) * step(0, duv.y) * step(duv.y, 1) * step(d, cMisc.x);
    float slope = saturate((abs(n.z) - cMisc.z) / (cMisc.w - cMisc.z));
    float band = saturate((cZ.y - abs(W.z - cZ.x)) * cZ.z);
    return c * (inside * slope * band);
}
