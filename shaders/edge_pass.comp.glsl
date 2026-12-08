#version 450
// EdgeScale "edge" — zero-LDS spatial upscaler (Quality + Perf + Nearest + Competitive).
// Designed for weak & mid-range GPUs and hybrid iGPU present:
// - Zero LDS (shared memory) and zero barriers → high occupancy on all architectures.
// - Quality: luma Catmull-Rom 4×4 + chroma bilinear, diagonal + tangent edge AA, CAS.
// - Perf: ultra-lightweight 4-tap diagonal edge reconstruction.
// - Competitive: 4-tap bilinear + local contrast sharpen (lowest latency).
// - Nearest: texelFetch point sampling for pixel art.
// - DSR: ratio-scaled area downsample when render > display.
// Optional FP16 / textureGather via EDGE_FP16 / EDGE_GATHER compile flags.

#if defined(EDGE_FP16)
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable
#endif

layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0) uniform EdgeParams {
    vec4 sizes; // renderW, renderH, displayW, displayH
    vec4 opts;  // sharpness, swizzleBgra, mode(0=quality 1=perf 2=nearest 3=comp), scale
    vec4 extra; // x = beautify (0=color-neutral, default; 1=contrast/vibrancy grade)
} u;

layout(binding = 1) uniform texture2D srcTex;
layout(binding = 2, rgba8) writeonly uniform image2D dstImg;
layout(binding = 3) uniform sampler srcSamp;

const vec3 LUMA_COEFF = vec3(0.2126, 0.7152, 0.0722);

#if defined(EDGE_FP16)
float luma(vec3 c) {
    return float(dot(f16vec3(c), f16vec3(LUMA_COEFF)));
}
#else
float luma(vec3 c) {
    return dot(c, LUMA_COEFF);
}
#endif

vec3 sampleLod(vec2 uv) {
    return textureLod(sampler2D(srcTex, srcSamp), uv, 0.0).rgb;
}

// Fetch 2×2 neighborhood starting at integer texel ipos (inclusive).
void fetch2x2(ivec2 ipos, ivec2 maxCoord, out vec3 c00, out vec3 c10, out vec3 c01, out vec3 c11) {
#if defined(EDGE_GATHER)
    // textureGather returns the four texels that would be used for bilinear at
    // the given UV. Sample at the cell center between ipos and ipos+(1,1).
    vec2 texSize = vec2(textureSize(sampler2D(srcTex, srcSamp), 0));
    vec2 uv = (vec2(ipos) + 1.0) / texSize;
    vec4 r = textureGather(sampler2D(srcTex, srcSamp), uv, 0);
    vec4 g = textureGather(sampler2D(srcTex, srcSamp), uv, 1);
    vec4 b = textureGather(sampler2D(srcTex, srcSamp), uv, 2);
    // gather order: (0,1)=xw, (1,1)=yz for standard; Vulkan gather is
    // (i,j+1), (i+1,j+1), (i+1,j), (i,j) → components w,z,y,x respectively
    // for the four offsets. Map carefully:
    //   r.w = (i, j),   r.z = (i+1, j),   r.x = (i, j+1),   r.y = (i+1, j+1)
    c00 = vec3(r.w, g.w, b.w);
    c10 = vec3(r.z, g.z, b.z);
    c01 = vec3(r.x, g.x, b.x);
    c11 = vec3(r.y, g.y, b.y);
    // maxCoord unused with gather (hardware clamps); keep signature shared.
    if (maxCoord.x < 0) { c00 = c00; }
#else
    c00 = texelFetch(sampler2D(srcTex, srcSamp), clamp(ipos + ivec2(0, 0), ivec2(0), maxCoord), 0).rgb;
    c10 = texelFetch(sampler2D(srcTex, srcSamp), clamp(ipos + ivec2(1, 0), ivec2(0), maxCoord), 0).rgb;
    c01 = texelFetch(sampler2D(srcTex, srcSamp), clamp(ipos + ivec2(0, 1), ivec2(0), maxCoord), 0).rgb;
    c11 = texelFetch(sampler2D(srcTex, srcSamp), clamp(ipos + ivec2(1, 1), ivec2(0), maxCoord), 0).rgb;
#endif
}

// Beautify: gentle midtone contrast enhancement and natural vibrancy lift
// Opt-in only (EDGESCALE_EDGE_BEAUTIFY=1): default must match FSR1/NIS/blit colors.
vec3 beautifyColor(vec3 c) {
    if (u.extra.x < 0.5) return c;
    float y = luma(c);
    float sY = y + (y - 0.5) * (1.0 - abs(y - 0.5) * 2.0) * 0.08;
    vec3 outc = c * (sY / max(y, 1e-4));

    float maxCh = max(outc.r, max(outc.g, outc.b));
    float minCh = min(outc.r, min(outc.g, outc.b));
    float sat = (maxCh - minCh) / max(maxCh, 1e-4);
    float satLift = clamp((1.0 - sat) * 0.10, 0.0, 0.12);
    return mix(vec3(sY), outc, 1.0 + satLift);
}

float crWeight(float x) {
    x = abs(x);
    if (x <= 1.0) return 1.5 * x * x * x - 2.5 * x * x + 1.0;
    if (x <= 2.0) return -0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0;
    return 0.0;
}

// Luma-only Catmull-Rom 4×4 (bandwidth-friendly vs full RGB cubic).
float lumaBicubic(vec2 uv, vec2 texSize) {
    vec2 px = uv * texSize - 0.5;
    vec2 i = floor(px);
    vec2 f = px - i;
    float acc = 0.0;
    float wsum = 0.0;
    for (int y = -1; y <= 2; ++y) {
        float wy = crWeight(f.y - float(y));
        for (int x = -1; x <= 2; ++x) {
            float wx = crWeight(f.x - float(x));
            float w = wx * wy;
            vec2 sp = (i + vec2(float(x), float(y)) + 0.5) / texSize;
            acc += luma(sampleLod(sp)) * w;
            wsum += w;
        }
    }
    return acc / max(wsum, 1e-5);
}

vec3 edgeUpscaleNearest(vec2 uv, vec2 renderSize) {
    vec2 pos = uv * renderSize;
    ivec2 ipos = ivec2(floor(pos));
    ivec2 maxCoord = max(ivec2(renderSize + 0.5) - 1, ivec2(0));
    vec3 c = texelFetch(sampler2D(srcTex, srcSamp), clamp(ipos, ivec2(0), maxCoord), 0).rgb;
    return beautifyColor(c);
}

// Ultra-low-latency: 4-tap bilinear + local contrast sharpen (no redundant 5th sample).
vec3 edgeUpscaleCompetitive(vec2 uv, vec2 renderSize, float sharp) {
    vec2 pos = uv * renderSize - 0.5;
    ivec2 ipos = ivec2(floor(pos));
    vec2 f = pos - vec2(ipos);
    ivec2 maxCoord = max(ivec2(renderSize + 0.5) - 1, ivec2(0));

    vec3 c00, c10, c01, c11;
    fetch2x2(ipos, maxCoord, c00, c10, c01, c11);

    vec3 centerBilinear = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);

    vec3 minC = min(min(c00, c10), min(c01, c11));
    vec3 maxC = max(max(c00, c10), max(c01, c11));

    if (sharp > 0.01) {
        vec3 avg = (c00 + c10 + c01 + c11) * 0.25;
        float diff = luma(maxC) - luma(minC);
        float amp = clamp(diff * 4.0, 0.0, 1.0);
        centerBilinear = clamp(centerBilinear + (centerBilinear - avg) * (sharp * 0.50 * amp), minC, maxC);
    }
    return beautifyColor(centerBilinear);
}

vec3 edgeUpscalePerf(vec2 uv, vec2 renderSize, float sharp) {
    vec2 pos = uv * renderSize - 0.5;
    ivec2 ipos = ivec2(floor(pos));
    vec2 f = pos - vec2(ipos);
    ivec2 maxCoord = max(ivec2(renderSize + 0.5) - 1, ivec2(0));

    vec3 c00, c10, c01, c11;
    fetch2x2(ipos, maxCoord, c00, c10, c01, c11);

    float l00 = luma(c00);
    float l10 = luma(c10);
    float l01 = luma(c01);
    float l11 = luma(c11);

    float dMain = abs(l11 - l00);
    float dAnti = abs(l01 - l10);

    vec3 centerBilinear = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);

    vec3 diag;
    if (dMain > dAnti * 1.2) {
        float w = smoothstep(-0.5, 0.5, (f.x + f.y - 1.0) * 1.4);
        diag = mix(c00, c11, w);
    } else if (dAnti > dMain * 1.2) {
        float w = smoothstep(-0.5, 0.5, (f.x - f.y) * 1.4);
        diag = mix(c01, c10, w);
    } else {
        diag = centerBilinear;
    }

    float diagWeight = clamp(abs(dMain - dAnti) * 3.5, 0.0, 0.85);
    vec3 outc = mix(centerBilinear, diag, diagWeight);

    vec3 minC = min(min(c00, c10), min(c01, c11));
    vec3 maxC = max(max(c00, c10), max(c01, c11));
    outc = clamp(outc, minC, maxC);

    if (sharp > 0.01) {
        vec3 avg = (c00 + c10 + c01 + c11) * 0.25;
        float diff = luma(maxC) - luma(minC);
        float amp = clamp(diff * 4.0, 0.0, 1.0);
        outc = clamp(outc + (outc - avg) * (sharp * 0.55 * amp), minC, maxC);
    }

    return beautifyColor(outc);
}

// Quality: luma Catmull-Rom + chroma bilinear + diagonal/tangent AA + CAS.
vec3 edgeUpscaleQuality(vec2 uv, vec2 renderSize, float scale, float sharp) {
    vec2 texel = 1.0 / renderSize;
    vec2 pos = uv * renderSize - 0.5;
    ivec2 ipos = ivec2(floor(pos));
    vec2 f = pos - vec2(ipos);
    ivec2 maxCoord = max(ivec2(renderSize + 0.5) - 1, ivec2(0));

    vec3 c00, c10, c01, c11;
    fetch2x2(ipos, maxCoord, c00, c10, c01, c11);

    // Surrounding cross via 4 bilinear taps (covers neighborhood for gradients).
    vec3 cT = sampleLod((vec2(ipos) + vec2(0.5, -0.5)) * texel);
    vec3 cB = sampleLod((vec2(ipos) + vec2(0.5,  2.5)) * texel);
    vec3 cL = sampleLod((vec2(ipos) + vec2(-0.5, 0.5)) * texel);
    vec3 cR = sampleLod((vec2(ipos) + vec2( 2.5, 0.5)) * texel);

    float l00 = luma(c00), l10 = luma(c10);
    float l01 = luma(c01), l11 = luma(c11);
    float lT = luma(cT), lB = luma(cB);
    float lL = luma(cL), lR = luma(cR);

    float gx = ((l10 + l11) - (l00 + l01)) + (lR - lL) * 0.75;
    float gy = ((l01 + l11) - (l00 + l10)) + (lB - lT) * 0.75;
    float gradLen = sqrt(gx * gx + gy * gy);

    float dMain = abs(l11 - l00);
    float dAnti = abs(l01 - l10);

    // 1. Luma Catmull-Rom + chroma bilinear
    vec3 chroma = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
    float yCubic = lumaBicubic(uv, renderSize);
    float yChroma = max(luma(chroma), 1e-4);
    vec3 cubic = chroma * (yCubic / yChroma);

    vec3 minC = min(min(c00, c10), min(c01, c11));
    vec3 maxC = max(max(c00, c10), max(c01, c11));
    cubic = clamp(cubic, minC, maxC);

    // 2. Diagonal-adaptive edge reconstruction
    vec3 diag = cubic;
    if (dMain > dAnti * 1.15) {
        float w = smoothstep(-0.5, 0.5, (f.x + f.y - 1.0) * 1.4);
        diag = mix(c00, c11, w);
    } else if (dAnti > dMain * 1.15) {
        float w = smoothstep(-0.5, 0.5, (f.x - f.y) * 1.4);
        diag = mix(c01, c10, w);
    }
    float diagConf = clamp(abs(dMain - dAnti) * 4.0, 0.0, 1.0);
    vec3 baseReconstructed = mix(cubic, diag, diagConf * 0.65);

    // 3. Sub-pixel edge tangent reconstruction (anti-jaggy)
    vec3 finalEdge = baseReconstructed;
    if (gradLen > 1e-4) {
        vec2 norm = vec2(gx, gy) / gradLen;
        vec2 tangent = vec2(-norm.y, norm.x);

        float stepDist = clamp(scale * 0.45, 0.70, 1.60);
        vec2 offset = tangent * texel * stepDist;

        vec3 tapPos = sampleLod(uv + offset);
        vec3 tapNeg = sampleLod(uv - offset);
        vec3 alongEdge = 0.5 * (tapPos + tapNeg);

        float edgeConf = clamp(gradLen * 3.5, 0.0, 1.0);
        finalEdge = mix(baseReconstructed, alongEdge, edgeConf * 0.78);
        finalEdge = clamp(finalEdge, minC, maxC);
    }

    // 4. Contrast-Adaptive Sharpening (CAS)
    float lMin = luma(minC);
    float lMax = luma(maxC);
    float contrast = lMax - lMin;

    if (sharp > 0.01 && contrast > 0.01) {
        float casAmp = clamp(min(lMin, 1.0 - lMax) / max(contrast, 1e-4), 0.0, 1.0);
        vec3 crossAvg = (c00 + c10 + c01 + c11) * 0.25;
        vec3 highPass = finalEdge - crossAvg;
        float effectiveSharp = sharp * mix(0.35, 0.75, casAmp);
        finalEdge = clamp(finalEdge + highPass * effectiveSharp, minC, maxC);
    }

    return beautifyColor(finalEdge);
}

// Ratio-scaled area downsample for DSR / SSAA (render > display).
vec3 edgeDownsample(vec2 uv, vec2 renderSize, vec2 displaySize, float sharp, int mode) {
    if (mode == 2) {
        // Nearest / integer-friendly: point sample the covered texel center.
        return edgeUpscaleNearest(uv, renderSize);
    }

    vec2 ratio = max(renderSize / max(displaySize, vec2(1.0)), vec2(1.0));
    // Spread taps across the covered footprint (half-extent of one display pixel in source).
    vec2 halfSpan = 0.5 * ratio / renderSize;

    vec3 avg;
    float maxRatio = max(ratio.x, ratio.y);
    if (maxRatio >= 2.0) {
        // 3×3 box for large SSAA ratios (e.g. 4K→1080p).
        vec3 acc = vec3(0.0);
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                vec2 o = vec2(float(x), float(y)) * (halfSpan * (2.0 / 3.0));
                acc += sampleLod(uv + o);
            }
        }
        avg = acc * (1.0 / 9.0);
    } else {
        vec3 s0 = sampleLod(uv + vec2(-halfSpan.x, -halfSpan.y));
        vec3 s1 = sampleLod(uv + vec2( halfSpan.x, -halfSpan.y));
        vec3 s2 = sampleLod(uv + vec2(-halfSpan.x,  halfSpan.y));
        vec3 s3 = sampleLod(uv + vec2( halfSpan.x,  halfSpan.y));
        avg = (s0 + s1 + s2 + s3) * 0.25;

        if (sharp > 0.01) {
            vec3 minC = min(min(s0, s1), min(s2, s3));
            vec3 maxC = max(max(s0, s1), max(s2, s3));
            float contrast = luma(maxC) - luma(minC);
            if (contrast > 0.01) {
                vec3 highPass = avg - (minC + maxC) * 0.5;
                avg = clamp(avg + highPass * (sharp * 0.4), minC, maxC);
            }
        }
    }

    if (sharp > 0.01 && maxRatio >= 2.0) {
        vec2 t = halfSpan * 0.5;
        vec3 n = sampleLod(uv + vec2(0.0, -t.y));
        vec3 s = sampleLod(uv + vec2(0.0,  t.y));
        vec3 e = sampleLod(uv + vec2( t.x, 0.0));
        vec3 w = sampleLod(uv + vec2(-t.x, 0.0));
        vec3 minC = min(avg, min(min(n, s), min(e, w)));
        vec3 maxC = max(avg, max(max(n, s), max(e, w)));
        float contrast = luma(maxC) - luma(minC);
        if (contrast > 0.01) {
            float casAmp = clamp(min(luma(minC), 1.0 - luma(maxC)) / max(contrast, 1e-4), 0.0, 1.0);
            vec3 crossAvg = (n + s + e + w) * 0.25;
            avg = clamp(avg + (avg - crossAvg) * (sharp * mix(0.25, 0.55, casAmp)), minC, maxC);
        }
    }

    return beautifyColor(avg);
}

vec3 edgeNative(vec2 uv, vec2 renderSize, float sharp) {
    vec3 c = sampleLod(uv);
    if (sharp <= 0.01) return beautifyColor(c);

    vec2 texel = 1.0 / renderSize;
    vec3 north = sampleLod(uv + vec2(0.0, -texel.y));
    vec3 south = sampleLod(uv + vec2(0.0,  texel.y));
    vec3 west  = sampleLod(uv + vec2(-texel.x, 0.0));
    vec3 east  = sampleLod(uv + vec2( texel.x, 0.0));

    vec3 minC = min(c, min(min(north, south), min(west, east)));
    vec3 maxC = max(c, max(max(north, south), max(west, east)));

    float lMin = luma(minC);
    float lMax = luma(maxC);
    float contrast = lMax - lMin;

    if (contrast > 0.01) {
        float casAmp = clamp(min(lMin, 1.0 - lMax) / max(contrast, 1e-4), 0.0, 1.0);
        vec3 crossAvg = (north + south + west + east) * 0.25;
        vec3 highPass = c - crossAvg;
        float effectiveSharp = sharp * mix(0.40, 0.80, casAmp);
        c = clamp(c + highPass * effectiveSharp, minC, maxC);
    }
    return beautifyColor(c);
}

void main() {
    ivec2 dst = ivec2(gl_GlobalInvocationID.xy);
    int dw = int(u.sizes.z + 0.5);
    int dh = int(u.sizes.w + 0.5);
    if (dst.x >= dw || dst.y >= dh) return;

    vec2 displaySize = max(vec2(u.sizes.z, u.sizes.w), vec2(1.0));
    vec2 renderSize = max(vec2(u.sizes.x, u.sizes.y), vec2(1.0));
    float scale = u.opts.w;
    if (scale < 1.01)
        scale = max(displaySize.x / renderSize.x, displaySize.y / renderSize.y);
    float sharp = clamp(u.opts.x, 0.0, 1.0);
    int mode = int(u.opts.z + 0.5);

    vec2 uv = (vec2(dst) + 0.5) / displaySize;
    vec3 rgb;
    if (abs(renderSize.x - displaySize.x) <= 1.0 && abs(renderSize.y - displaySize.y) <= 1.0) {
        rgb = (mode == 2) ? edgeUpscaleNearest(uv, renderSize) : edgeNative(uv, renderSize, sharp);
    } else if (renderSize.x > displaySize.x * 1.01) {
        rgb = edgeDownsample(uv, renderSize, displaySize, sharp, mode);
    } else if (mode == 3) {
        rgb = edgeUpscaleCompetitive(uv, renderSize, sharp);
    } else if (mode == 2) {
        rgb = edgeUpscaleNearest(uv, renderSize);
    } else if (mode == 1) {
        rgb = edgeUpscalePerf(uv, renderSize, sharp);
    } else {
        // mode 0 (quality) and any unknown / quality-hq routed elsewhere
        rgb = edgeUpscaleQuality(uv, renderSize, scale, sharp);
    }

    rgb = clamp(rgb, 0.0, 1.0);
    vec4 outc = vec4(rgb, 1.0);
    if (u.opts.y > 0.5) outc = vec4(outc.bgr, outc.a);
    imageStore(dstImg, dst, outc);
}
