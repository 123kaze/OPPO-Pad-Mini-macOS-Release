// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Metal Compute & Render Shaders
// Covers: FP32 FMA, FP16 FMA, Cache/DRAM Bandwidth Sweep, 3D MSAA+Mipmap Render,
// Threadgroup + Atomic Histogram, and 120 Hz ProMotion stress animation.

#include <metal_stdlib>
using namespace metal;

// MARK: - 1. Compute ALU FP32 (high-occupancy FMA)

kernel void alu_fp32_fma(
    device float4 *outBuf [[buffer(0)]],
    constant uint &iters  [[buffer(1)]],
    uint gid [[thread_position_in_grid]])
{
    float4 a = float4(0.99991f, 1.00003f, 0.99997f, 1.00007f) + float4(float(gid & 63u) * 1e-5f);
    float4 b = float4(0.99989f, 1.00005f, 0.99993f, 1.00001f);
    float4 c = float4(1.00011f, 0.99995f, 1.00009f, 0.99987f);
    float4 d = float4(0.99999f, 1.00002f, 0.99996f, 1.00004f);
    const float4 k1 = float4(1.000001f, 0.999999f, 1.000002f, 0.999998f);
    const float4 k2 = float4(0.000001f, -0.000001f, 0.000002f, -0.000002f);

    // 4 float4 FMAs per unrolled step x 8 = 32 float4 FMAs = 256 FLOPs per loop iteration
    for (uint i = 0; i < iters; ++i) {
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
    }
    outBuf[gid] = a + b + c + d;
}

// MARK: - 2. Compute ALU FP16 (half4 FMA)

kernel void alu_fp16_fma(
    device half4 *outBuf [[buffer(0)]],
    constant uint &iters [[buffer(1)]],
    uint gid [[thread_position_in_grid]])
{
    half4 a = half4(0.5h, 0.75h, 0.25h, 0.625h) + half4(half(gid & 15u) * 0.001h);
    half4 b = half4(0.6h, 0.45h, 0.85h, 0.35h);
    half4 c = half4(0.3h, 0.55h, 0.70h, 0.40h);
    half4 d = half4(0.8h, 0.20h, 0.65h, 0.50h);
    const half4 k1 = half4(0.999h, 1.001h, 0.998h, 1.002h);
    const half4 k2 = half4(0.001h, -0.001h, 0.002h, -0.002h);

    for (uint i = 0; i < iters; ++i) {
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
        a = fma(a, k1, k2); b = fma(b, k1, k2); c = fma(c, k1, k2); d = fma(d, k1, k2);
    }
    outBuf[gid] = a + b + c + d;
}

// MARK: - 3. Streaming Memory Bandwidth Triad & Cache Sweep

kernel void mem_triad_fp32(
    device const float4 *srcA [[buffer(0)]],
    device const float4 *srcB [[buffer(1)]],
    device float4 *dst        [[buffer(2)]],
    constant uint &count      [[buffer(3)]],
    uint gid [[thread_position_in_grid]])
{
    if (gid < count) {
        dst[gid] = fma(srcA[gid], float4(1.0001f), srcB[gid]);
    }
}

kernel void mem_copy_sweep(
    device const float4 *src [[buffer(0)]],
    device float4 *dst       [[buffer(1)]],
    constant uint &mask      [[buffer(2)]],
    constant uint &repeats   [[buffer(3)]],
    uint gid [[thread_position_in_grid]])
{
    uint idx = gid & mask;
    float4 acc = float4(0.0f);
    for (uint r = 0; r < repeats; ++r) {
        uint p = (idx + r * 4096u) & mask;
        acc += src[p];
        dst[p] = acc;
    }
}

// MARK: - 4. 3D Offscreen Render (Vertex + Fragment + Mipmap Texture + Lighting)

struct VertexIn {
    float3 position [[attribute(0)]];
    float3 normal   [[attribute(1)]];
    float2 uv       [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float3 worldNormal;
    float3 worldPos;
    float2 uv;
};

struct SceneUniforms {
    float4x4 mvp;
    float4x4 model;
    float4 lightDir;
    float4 tint;
};

vertex VertexOut scene_vertex(
    VertexIn in [[stage_in]],
    constant SceneUniforms &u [[buffer(1)]])
{
    VertexOut out;
    out.position = u.mvp * float4(in.position, 1.0f);
    out.worldPos = (u.model * float4(in.position, 1.0f)).xyz;
    out.worldNormal = normalize((u.model * float4(in.normal, 0.0f)).xyz);
    out.uv = in.uv;
    return out;
}

fragment float4 scene_fragment(
    VertexOut in [[stage_in]],
    constant SceneUniforms &u [[buffer(1)]],
    texture2d<float> colorTex [[texture(0)]],
    sampler samp [[sampler(0)]])
{
    float3 N = normalize(in.worldNormal);
    float3 L = normalize(u.lightDir.xyz);
    float3 V = normalize(float3(0.0f, 0.0f, 3.5f) - in.worldPos);
    float3 H = normalize(L + V);

    float diff = max(dot(N, L), 0.0f);
    float spec = pow(max(dot(N, H), 0.0f), 32.0f);
    float3 texel = colorTex.sample(samp, in.uv).rgb;

    float3 col = texel * u.tint.rgb * (0.22f + 0.78f * diff) + float3(0.35f * spec);
    return float4(clamp(col, 0.0f, 1.0f), 1.0f);
}

// MARK: - 5. Threadgroup Shared Memory + Atomic Histogram Verification

kernel void tg_atomic_histogram(
    texture2d<float, access::read> inTex [[texture(0)]],
    device atomic_uint *globalHist       [[buffer(0)]],
    device atomic_uint *globalPixelCount [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]],
    uint lid  [[thread_index_in_threadgroup]])
{
    threadgroup atomic_uint localHist[16];
    if (lid < 16u) {
        atomic_store_explicit(&localHist[lid], 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (gid.x < inTex.get_width() && gid.y < inTex.get_height()) {
        float4 px = inTex.read(gid);
        float luma = dot(px.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        uint bin = min(15u, uint(clamp(luma, 0.0f, 0.9999f) * 16.0f));
        atomic_fetch_add_explicit(&localHist[bin], 1u, memory_order_relaxed);
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (lid < 16u) {
        uint c = atomic_load_explicit(&localHist[lid], memory_order_relaxed);
        if (c > 0u) {
            atomic_fetch_add_explicit(&globalHist[lid], c, memory_order_relaxed);
            atomic_fetch_add_explicit(&globalPixelCount[0], c, memory_order_relaxed);
        }
    }
}

// MARK: - 6. 120 Hz ProMotion Animated Fragment Shader

struct DisplayUniforms {
    float time;
    float aspect;
    float frameIndex;
    float pad;
};

struct FullscreenOut {
    float4 position [[position]];
    float2 uv;
};

vertex FullscreenOut fullscreen_vertex(uint vid [[vertex_id]]) {
    float2 pos[3] = {
        float2(-1.0f, -1.0f),
        float2( 3.0f, -1.0f),
        float2(-1.0f,  3.0f)
    };
    FullscreenOut out;
    out.position = float4(pos[vid], 0.0f, 1.0f);
    out.uv = pos[vid] * 0.5f + 0.5f;
    return out;
}

fragment float4 promotion_120hz_fragment(
    FullscreenOut in [[stage_in]],
    constant DisplayUniforms &u [[buffer(0)]])
{
    float2 p = (in.uv - 0.5f) * float2(u.aspect, 1.0f);
    float t = u.time;
    float3 col = float3(0.04f, 0.06f, 0.11f);

    // 16 moving harmonic metaballs / interference rings for real GPU fragment load at 120 Hz
    for (int i = 0; i < 16; ++i) {
        float fi = float(i);
        float ang = t * (0.9f + fi * 0.13f) + fi * 0.785398f;
        float2 center = float2(cos(ang), sin(ang * 1.3f)) * (0.25f + 0.12f * sin(t + fi));
        float d = length(p - center);
        float glow = 0.0035f / (d * d + 0.002f);
        float3 tint = 0.5f + 0.5f * cos(float3(0.0f, 2.1f, 4.2f) + fi * 0.45f + t * 0.5f);
        col += tint * glow;
    }

    // Smooth high-speed horizontal sweep bar to visually reveal micro-stutter
    float sweepX = fract(t * 0.85f);
    float bar = smoothstep(0.015f, 0.0f, abs(in.uv.x - sweepX));
    col += float3(0.85f, 0.95f, 1.0f) * bar * 0.65f;

    return float4(tanh(col), 1.0f);
}
