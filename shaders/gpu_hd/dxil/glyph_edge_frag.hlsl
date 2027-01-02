Texture2D<float4> u_hdAtlas : register(t1, space2);
Texture2D<float4> u_palette : register(t3, space2);

struct FragmentInput
{
    float2 src : TEXCOORD0;
    nointerpolation uint4 params : TEXCOORD1;
    float2 hd : TEXCOORD2;
    float2 fill : TEXCOORD3;
    float4 position : SV_Position;
};

float4 main(FragmentInput input) : SV_Target0
{
    bool glyph = (input.params.w & 15u) == 3u;
    if (!glyph && (input.params.w & 64u) == 0u) discard;

    float4 t = u_hdAtlas.Load(int3(int2(input.hd), 0));
    if (t.a >= 0.5 || t.a < 0.02) discard;

    float3 rgb = glyph ? u_palette.Load(int3(int(input.params.z), 0, 0)).rgb : t.rgb;
    return float4(rgb, t.a * 2.0);
}
