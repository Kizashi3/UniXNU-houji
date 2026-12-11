#include <metal_stdlib>
using namespace metal;

// Apple XR10 IOSurface <-> RGBA16Float shadow conversion on the GPU (houji m2v, route A).
// kind 0: 32 bpp BGR10_XR ('w30r', 554/555) [9:0]=B [19:10]=G [29:20]=R
// kind 1: RGB10A8_2P_XR10 ('b3a8', 550/551) plane 0 as kind 0 + plane 1 8-bit alpha
// kind 2: 64 bpp BGRA10_XR ('w40a', 552/553) ushort[4] {B,G,R,A}, value in bits [15:6]
struct Xr10GpuParams { uint width, height, row0, off0, row1, off1, kind, srgb; };

static inline float xr_unpack(uint c) { return (float(c) - 384.0f) / 510.0f; }
static inline uint xr_pack(float v) { return uint(clamp(rint(v * 510.0f + 384.0f), 0.0f, 1023.0f)); }
static inline float srgb_to_lin(float v) {
    float a = fabs(v);
    float s = a <= 0.04045f ? a / 12.92f : powr((a + 0.055f) / 1.055f, 2.4f);
    return copysign(s, v);
}
static inline float lin_to_srgb(float v) {
    float a = fabs(v);
    float s = a <= 0.0031308f ? a * 12.92f : 1.055f * powr(a, 1.0f / 2.4f) - 0.055f;
    return copysign(s, v);
}

kernel void xr10_decode(device const uchar *surf [[buffer(0)]],
                        constant Xr10GpuParams &p [[buffer(1)]],
                        texture2d<half, access::write> dst [[texture(0)]],
                        uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= p.width || gid.y >= p.height) return;
    float4 c;
    if (p.kind == 2u) {
        device const ushort *s = (device const ushort *)(surf + p.off0 + gid.y * p.row0) + gid.x * 4u;
        c = float4(xr_unpack(s[2] >> 6), xr_unpack(s[1] >> 6), xr_unpack(s[0] >> 6), saturate(xr_unpack(s[3] >> 6)));
    } else {
        uint px = ((device const uint *)(surf + p.off0 + gid.y * p.row0))[gid.x];
        c = float4(xr_unpack((px >> 20) & 1023u), xr_unpack((px >> 10) & 1023u), xr_unpack(px & 1023u), 1.0f);
        if (p.kind == 1u) c.a = float(surf[p.off1 + gid.y * p.row1 + gid.x]) / 255.0f;
    }
    if (p.srgb != 0u) c.rgb = float3(srgb_to_lin(c.r), srgb_to_lin(c.g), srgb_to_lin(c.b));
    dst.write(half4(c), gid);
}

kernel void xr10_encode(device uchar *surf [[buffer(0)]],
                        constant Xr10GpuParams &p [[buffer(1)]],
                        texture2d<half, access::read> src [[texture(0)]],
                        uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= p.width || gid.y >= p.height) return;
    float4 c = float4(src.read(gid));
    if (p.srgb != 0u) c.rgb = float3(lin_to_srgb(c.r), lin_to_srgb(c.g), lin_to_srgb(c.b));
    uint r = xr_pack(c.r), g = xr_pack(c.g), b = xr_pack(c.b);
    if (p.kind == 2u) {
        device ushort *d = (device ushort *)(surf + p.off0 + gid.y * p.row0) + gid.x * 4u;
        d[0] = ushort(b << 6); d[1] = ushort(g << 6); d[2] = ushort(r << 6);
        d[3] = ushort(xr_pack(saturate(c.a)) << 6);
    } else {
        ((device uint *)(surf + p.off0 + gid.y * p.row0))[gid.x] = b | (g << 10) | (r << 20);
        if (p.kind == 1u) surf[p.off1 + gid.y * p.row1 + gid.x] = uchar(rint(saturate(c.a) * 255.0f));
    }
}
