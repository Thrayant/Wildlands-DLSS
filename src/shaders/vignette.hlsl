// WL-020 (docs/ARCHITECTURE.md §6): Wildlands' VIGNETTE, moved from inside DLSS's input to after it.
// The same fix as AC Origins DLSS (DXVK) S6-062..S6-064, where Thrayant's run settled the cause ("Smearing is
// completely gone now so it was the vignette effect"); re-derived here from THIS game's bytecode.
//
// The tonemap 0x0B34EFD7 (recon/shader_0B34EFD7.asm, the branch taken when cb5[13].x == 0) does, per pixel:
//     d   = float2(uv.x - 0.5, min(uv.y - 0.5, 0))           // horizontal everywhere, vertical in the TOP half
//     V   = pow(max(1 - dot(d, d), 0), cb5[1].x)
//     s   = max(max(scene * V, 0) - 0.004, 0)
//     t   = s * (3.2 s + 0.5) / (s * (3.2 s + 0.5) + 1.06)    // the Reinhard-shaped curve
//     t   = min(pow(max(t, 1e-5), cb5[11].w), 1)              // gamma encode
//     t   = saturate((t + cb5[11].y - 0.5) * cb5[11].z + 0.5) // brightness, contrast
//     Y   = dot(t, lum); w = 1 + cb5[12].y * (1 - saturate(dot(|t - Y|, lum) * cb5[12].x))^2
//     out = Y + (t - Y) * w                                    // saturation; alpha = the velocity mask
// The mod gives that draw cb5[1].x = 0 (V = 1), and this pass puts the vignette back on DLSS's output with the
// same maths. Unlike Origins there is no LUT: every step but the clamps inverts in closed form, so
//     scene = invert(out)                      (saturation by fixed point - it preserves Y - then the curve)
//     out'  = out + grade(scene * V) - grade(scene)
// which is exact wherever nothing clipped. b0 is a copy of the game's own cb5 taken before it was zeroed.

cbuffer GameTonemap : register(b0)   // the game's cb5, unmodified (224 bytes)
{
    float4 g_cb5[14];
};
cbuffer VignetteParams : register(b1)
{
    uint g_w, g_h, g_pad0, g_pad1;
};

Texture2D<float4>   g_src : register(t0);
RWTexture2D<float4> g_out : register(u0);

static const float3 k_lum = float3(0.2126, 0.7152, 0.0722);

float3 curve(float3 scene)   // per channel: everything before the saturation step
{
    float3 s = max(max(scene, 0.0) - 0.004, 0.0);
    const float3 a = s * 3.2 + 0.5;
    float3 t = (s * a) / (s * a + 1.06);
    t = max(t, 0.00001);
    t = min(exp2(log2(t) * g_cb5[11].w), 1.0);
    t = t + g_cb5[11].y;
    return saturate((t - 0.5) * g_cb5[11].z + 0.5);
}

float sat_weight(float3 dev)
{
    const float k = 1.0 - saturate(dot(abs(dev), k_lum) * g_cb5[12].x);
    return k * k * g_cb5[12].y + 1.0;
}

float3 grade(float3 scene)
{
    const float3 t = curve(scene);
    const float  y = dot(t, k_lum);
    const float3 dev = t - y;
    return dev * sat_weight(dev) + y;
}

// The saturation step keeps Y (the lum weights sum to 1) and scales the deviation by w(|deviation|), so the
// pre-saturation deviation is a fixed point of dev = dev_out / w(dev).
float3 unsaturate(float3 c)
{
    const float  y = dot(c, k_lum);
    const float3 dev_out = c - y;
    float3 dev = dev_out;
    [unroll] for (int i = 0; i < 6; ++i)
    {
        const float w = sat_weight(dev);
        if (w < 0.05) return c;   // a degenerate setting: leave the colour as it is
        dev = dev_out / w;
    }
    return dev + y;
}

float3 uncurve(float3 t)
{
    const float k = g_cb5[11].z;
    const float g = g_cb5[11].w;
    t = (t - 0.5) / k + 0.5 - g_cb5[11].y;
    t = clamp(t, 0.00001, 1.0);
    t = exp2(log2(t) / g);
    t = min(t, 0.99999);
    const float3 q = 1.06 * t / (1.0 - t);                        // s (3.2 s + 0.5) = q
    const float3 s = (sqrt(0.25 + 12.8 * q) - 0.5) / 6.4;
    return s + 0.004;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_w || id.y >= g_h) return;
    const float4 c = g_src[id.xy];
    const float2 uv = (float2(id.xy) + 0.5) / float2(g_w, g_h);
    const float2 d = float2(uv.x - 0.5, min(uv.y - 0.5, 0.0));
    const float r = max(1.0 - dot(d, d), 0.0);
    const float e = g_cb5[1].x;
    // The game's other branch (cb5[13].x != 0) draws no vignette; a contrast or gamma of 0 has no inverse.
    if (g_cb5[13].x != 0.0 || !(e > 0.0) || r >= 1.0 || abs(g_cb5[11].z) < 1e-4 || abs(g_cb5[11].w) < 1e-4)
    {
        g_out[id.xy] = c;
        return;
    }
    const float  v = (r > 0.0) ? exp2(log2(r) * e) : 0.0;
    const float3 scene = uncurve(unsaturate(c.rgb));
    g_out[id.xy] = float4(saturate(c.rgb + grade(scene * v) - grade(scene)), c.a);
}
