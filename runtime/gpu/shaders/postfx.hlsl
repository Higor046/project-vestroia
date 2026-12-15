// Post-processing passes of the presenter (runtime/gpu/postfx.cpp), one PASS_* define per pipeline.
// Embedded in the executable and compiled at startup by DXC. The FFX_A / FSR1 marker lines below
// are replaced by AMD's FidelityFX FSR 1 headers (third_party/fsr1, MIT).
#define A_GPU 1
#define A_HLSL 1
//@@FFX_A@@

cbuffer Pass : register(b0)
{
    uint4 c0, c1, c2, c3; // FSR constants (FsrEasuCon / FsrRcasCon)
    int4 rect;            // destination rectangle in the render target: x, y, width, height
};
Texture2D<float4> Src : register(t0);
SamplerState Linear : register(s0);

struct VsOut
{
    float4 pos : SV_Position;
};

#ifdef PASS_VS
// Fullscreen triangle (no vertex buffer).
VsOut main(uint id : SV_VertexID)
{
    VsOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
#endif

#ifdef PASS_BILINEAR
float4 main(VsOut i) : SV_Target
{
    float2 uv = (i.pos.xy - float2(rect.xy)) / float2(rect.zw);
    return float4(Src.SampleLevel(Linear, uv, 0).rgb, 1);
}
#endif

#ifdef PASS_DOWNSAMPLE
// Supersampling: the frame (internal resolution above the output) is larger than the destination. Each output
// pixel averages the source area under it (box filter; bilinear taps no more than one texel apart).
// c0.xy = used source size, c0.zw = texture size.
float4 main(VsOut i) : SV_Target
{
    float2 ratio = float2(c0.xy) / float2(rect.zw);
    uint2 n = min((uint2)ceil(ratio - 0.001), 8u);
    float2 origin = (floor(i.pos.xy) - float2(rect.xy)) * ratio;
    float2 step = ratio / float2(n);
    float3 sum = 0;
    for (uint y = 0; y < n.y; y++)
        for (uint x = 0; x < n.x; x++)
            sum += Src.SampleLevel(Linear, (origin + (float2(x, y) + 0.5) * step) / float2(c0.zw), 0).rgb;
    return float4(sum / float(n.x * n.y), 1);
}
#endif

#ifdef PASS_EASU
// FSR 1 upscale (edge adaptive spatial upsampling): source frame -> destination size.
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return Src.GatherRed(Linear, p); }
AF4 FsrEasuGF(AF2 p) { return Src.GatherGreen(Linear, p); }
AF4 FsrEasuBF(AF2 p) { return Src.GatherBlue(Linear, p); }
//@@FSR1@@
float4 main(VsOut i) : SV_Target
{
    AF3 c;
    FsrEasuF(c, AU2(i.pos.xy) - AU2(rect.xy), c0, c1, c2, c3);
    return float4(c, 1);
}
#endif

#ifdef PASS_RCAS
// FSR 1 sharpening (robust contrast adaptive sharpening) of the EASU output, same size.
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return Src.Load(int3(p, 0)); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
//@@FSR1@@
float4 main(VsOut i) : SV_Target
{
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(i.pos.xy) - AU2(rect.xy), c0);
    return float4(c, 1);
}
#endif
