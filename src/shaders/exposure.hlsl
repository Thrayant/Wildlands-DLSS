// WL-021 (docs/ARCHITECTURE.md §9): the exposure DLSS is given, measured from the frame it is about to evaluate.
//
// The game hands DLSS a display-referred image (post-tonemap, gamma-encoded). At night most of it sits in the
// bottom few percent of the range, where preset K trusts its history: the light a vehicle carries over the road
// (its shadow, the tail-light and headlight pools) has no motion vector of its own, the road's says "history is
// here", and the small brightness differences do not trip K's rejection - so the pools and shadows smear behind
// the car. The feature is created with IsHDR and this pass gives NGX an exposure that brings the frame's mean to
// about 1.0 in DLSS's own normalised space: the same picture, the dark range opened up for the network. Measured
// offline (D:\Claude-data\wl-ghost, ground truth, 310.9.1 K): trail error 1.01 -> 0.14 at night, the whole
// road 0.375 -> 0.147, daylight 1.07 -> 0.86, noon +1.6%; F and J improve too, L and M do not (they keep LDR).
//
// One group: 64 x 32 point samples, mean luma, exposure = clamp(target / mean, lo, hi), eased in log space from
// the previous frame's value (a ring of 1x1 textures: NGX may read an input after the call returns).
//
// WL-024 (ARCHITECTURE §11): AND capped so the frame's bright end stays at or below 1.0 in DLSS's view - exposure <=
// g_cap / (the g_frac brightest-sample luma, a 64-bin histogram). In daylight the mean-based value (2.1-2.7) put
// the sky at 1.5-2.4 and preset K, after the camera moved and stopped, locked rows of streaks into its history
// (12-09 capture replayed through NGX D3D11 and Vulkan, byte-identical: exposure 1.0 and 1.25 clean, 1.4+ streaks,
// LDR partly). Night frames have almost no bright samples, so their exposure is the mean-based one, as before.

cbuffer ExposureParams : register(b0)
{
    uint  g_w, g_h, g_reset, g_pad;
    float g_target, g_lo, g_hi, g_blend;
    float g_cap, g_frac, g_pad1, g_pad2;   // WL-024: highlight cap (1.0) and the top fraction it measures (0.02)
};

Texture2D<float4>  g_colour : register(t0);
Texture2D<float>   g_prev   : register(t1);
RWTexture2D<float> g_out    : register(u0);

groupshared float s_sum[256];
groupshared uint  s_hist[64];

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    const uint i = tid.y * 16 + tid.x;
    if (i < 64)
        s_hist[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    float acc = 0.0;
    [loop] for (uint s = i; s < 64 * 32; s += 256)
    {
        const uint gx = s % 64, gy = s / 64;
        const uint2 p = uint2((gx * 2 + 1) * g_w / 128, (gy * 2 + 1) * g_h / 64);
        const float l = dot(saturate(g_colour[p].rgb), float3(0.2126, 0.7152, 0.0722));
        acc += l;
        InterlockedAdd(s_hist[min(uint(l * 64.0), 63u)], 1u);
    }
    s_sum[i] = acc;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 128; stride > 0; stride >>= 1)
    {
        if (i < stride)
            s_sum[i] += s_sum[i + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (i == 0)
    {
        const float mean = s_sum[0] / 2048.0;
        // the luma at which the brightest g_frac of the samples begins (a bin's upper edge: conservative)
        const uint want = max(1u, uint(g_frac * 2048.0));
        uint above = 0, bin = 63;
        [loop] for (int b = 63; b >= 0; --b)
        {
            above += s_hist[b];
            bin = uint(b);
            if (above >= want)
                break;
        }
        const float bright = (bin + 1) / 64.0;
        const float e_mean = g_target / max(mean, 1e-4);
        const float e_cap  = (g_cap > 0.0) ? g_cap / max(bright, 1.0 / 64.0) : e_mean;
        const float e = clamp(min(e_mean, e_cap), g_lo, g_hi);
        const float prev = g_prev[uint2(0, 0)];
        const bool fresh = g_reset != 0 || !(prev >= g_lo && prev <= g_hi);
        g_out[uint2(0, 0)] = fresh ? e : exp(lerp(log(prev), log(e), g_blend));
    }
}
