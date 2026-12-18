// SPDX-License-Identifier: MIT
//
// shaders.ts — GLSL ES 1.00 shaders for the ARNday orb.
//
// ES 1.00 is accepted by both WebGL 1 and WebGL 2, so one source serves every
// GPU. The orb is drawn as a single full-screen triangle; all per-pixel work
// (noise, shading, glow) runs on the GPU. Quality tiers only change compile-
// time constants (octaves, domain warp), never the code path.
//
// Look: a luminous sphere whose silhouette breathes with seamless noise
// sampled on the unit circle (no seam at the atan wrap), an interior of
// domain-warped flowing colour in ARNday's indigo / cyan / violet / rose
// palette, a fresnel rim, a soft highlight, an outer glow and an optional
// level-driven halo ring. A fixed (time-independent) dither removes gradient
// banding without introducing shimmer.

export type ShaderTier = 'high' | 'medium' | 'low';

export const VERTEX_SHADER = `
attribute vec2 aPos;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
}
`;

/** Side of the square noise texture (see makeNoiseTexture). */
export const NOISE_SIZE = 256;

/**
 * RGBA noise texture for fast 3D value noise: R is random, G(x, y) is
 * R(x + 37, y + 17), so one bilinear fetch returns two neighbouring z-layers.
 * Generated once at start-up (256 KB); never touched per frame.
 */
export function makeNoiseTexture(seed = 0x5eed): Uint8Array {
    const n = NOISE_SIZE;
    const data = new Uint8Array(n * n * 4);
    let s = seed >>> 0;
    const rnd = (): number => {
        s = (s + 0x6d2b79f5) >>> 0;
        let t = Math.imul(s ^ (s >>> 15), s | 1);
        t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
        return ((t ^ (t >>> 14)) >>> 0) & 255;
    };
    for (let i = 0; i < n * n; i++) {
        data[i * 4] = rnd();
        data[i * 4 + 2] = rnd();
        data[i * 4 + 3] = 255;
    }
    for (let y = 0; y < n; y++) {
        for (let x = 0; x < n; x++) {
            data[(y * n + x) * 4 + 1] = data[(((y + 17) & (n - 1)) * n + ((x + 37) & (n - 1))) * 4];
        }
    }
    return data;
}

/**
 * @param tier          quality tier (octaves, domain warp)
 * @param noiseTexture  true: texture-based value noise (2 fetches per sample);
 *                      false: procedural hash noise (8 hashes per sample).
 *                      Both give the same look; the texture path is ~3-5x
 *                      cheaper on integrated GPUs. Kept switchable for benchmarks.
 */
export function fragmentShader(tier: ShaderTier, noiseTexture = true): string {
    const octaves = tier === 'high' ? 4 : tier === 'medium' ? 3 : 2;
    const warp = tier === 'low' ? 0 : 1;
    return `
precision highp float;
#define OCTAVES ${octaves}
#define WARP ${warp}
#define NOISE_TEX ${noiseTexture ? 1 : 0}

uniform sampler2D uNoise;

uniform vec2 uRes;
uniform float uTime;
uniform float uEnergy;
uniform float uDeform;
uniform float uHue;
uniform float uScale;
uniform float uGlow;
uniform float uSwirl;
uniform float uLevel;
uniform float uRing;
uniform float uPulse;

#if NOISE_TEX
// Value noise from the 2D texture: the hardware bilinear filter interpolates
// x/y (we pre-shape the fraction with smoothstep), R/G hold layers z and z+1.
float noise3(vec3 x) {
    vec3 p = floor(x);
    vec3 f = fract(x);
    f = f * f * (3.0 - 2.0 * f);
    vec2 uv = (p.xy + vec2(37.0, 17.0) * p.z) + f.xy;
    vec2 rg = texture2D(uNoise, (uv + 0.5) / ${NOISE_SIZE}.0).rg;
    return mix(rg.x, rg.y, f.z);
}
#else
float hash3(vec3 p) {
    p = fract(p * 0.3183099 + 0.1);
    p *= 17.0;
    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));
}

float noise3(vec3 x) {
    vec3 i = floor(x);
    vec3 f = fract(x);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(mix(hash3(i + vec3(0.0, 0.0, 0.0)), hash3(i + vec3(1.0, 0.0, 0.0)), f.x),
                   mix(hash3(i + vec3(0.0, 1.0, 0.0)), hash3(i + vec3(1.0, 1.0, 0.0)), f.x), f.y),
               mix(mix(hash3(i + vec3(0.0, 0.0, 1.0)), hash3(i + vec3(1.0, 0.0, 1.0)), f.x),
                   mix(hash3(i + vec3(0.0, 1.0, 1.0)), hash3(i + vec3(1.0, 1.0, 1.0)), f.x), f.y), f.z);
}
#endif

float fbm(vec3 p) {
    float a = 0.5;
    float s = 0.0;
    for (int i = 0; i < OCTAVES; i++) {
        s += a * noise3(p);
        p = p * 2.03 + vec3(1.7, 9.2, 3.1);
        a *= 0.5;
    }
    return s / (1.0 - pow(0.5, float(OCTAVES))); // normalise to ~0..1
}

// ARNday palette, cyclic: indigo -> electric cyan -> violet -> soft rose -> indigo.
// uHue rotates the whole cycle (thinking leans violet, listening leans cyan).
vec3 palette(float x) {
    float s = fract(x + uHue) * 4.0;
    vec3 c0 = vec3(0.22, 0.26, 0.85);
    vec3 c1 = vec3(0.24, 0.82, 1.00);
    vec3 c2 = vec3(0.62, 0.40, 1.00);
    vec3 c3 = vec3(1.00, 0.50, 0.74);
    vec3 c = mix(c0, c1, smoothstep(0.0, 1.0, s));
    c = mix(c, c2, smoothstep(1.0, 2.0, s));
    c = mix(c, c3, smoothstep(2.0, 3.0, s));
    c = mix(c, c0, smoothstep(3.0, 4.0, s));
    return c;
}

float dither(vec2 fc) {
    return fract(sin(dot(fc, vec2(12.9898, 78.233))) * 43758.5453);
}

void main() {
    float minRes = min(uRes.x, uRes.y);
    vec2 p = (gl_FragCoord.xy - 0.5 * uRes) / (0.5 * minRes);
    float px = 2.0 / minRes;
    float t = uTime;

    float r = length(p);
    vec2 dir = r > 1e-5 ? p / r : vec2(1.0, 0.0);

    // Silhouette: noise sampled on the unit circle => seamless deformation.
    float baseR = 0.52 * uScale * (1.0 + 0.035 * uPulse);
    float n1 = fbm(vec3(dir * 1.1, t * 0.35));
    float n2 = noise3(vec3(dir * 2.2 + 3.0, t * 0.65));
    float R = baseR * (1.0 + uDeform * ((n1 - 0.5) * 1.8 + (n2 - 0.5) * (0.25 + 0.5 * uEnergy)));
    float d = r - R;

    vec3 col = vec3(0.0);
    float alpha = 0.0;

    if (d < 2.0 * px) {
        float rr = clamp(r / R, 0.0, 1.0);
        float z = sqrt(max(1.0 - rr * rr, 0.0));

        float ang = uSwirl * (1.3 - rr) * 1.6 + t * 0.18 * uSwirl;
        float ca = cos(ang);
        float sa = sin(ang);
        vec2 q = mat2(ca, -sa, sa, ca) * (p / max(R, 1e-3));

        vec2 warpv = vec2(0.0);
#if WARP
        vec3 w = vec3(q * 0.9, t * 0.2);
        warpv = vec2(fbm(w), fbm(w + vec3(5.2, 1.3, 2.7))) - 0.5;
#endif
        // Two slow, low-frequency light layers instead of "terrain" detail.
        float f = fbm(vec3(q * 1.05 + warpv * (0.8 + 1.3 * uEnergy), t * 0.26));
        float f2 = fbm(vec3(q * 0.65 - warpv * 0.7 + 4.0, t * 0.17));

        // Base layer spans indigo -> cyan -> violet; rose appears only as an accent.
        vec3 inner = mix(palette(0.02 + f * 0.55), palette(0.4 + f2 * 0.45), smoothstep(0.35, 0.85, f2));

        // Luminous core: light comes from inside, brightest at the centre.
        float core = pow(z, 1.4);
        inner *= 0.42 + 0.78 * core * (0.75 + 0.45 * uEnergy);

        // Soft light ribbons where the flow field crosses its midline.
        float ribbon = 1.0 - smoothstep(0.0, 0.16, abs(f - 0.5));
        inner += palette(f + 0.3) * ribbon * (0.12 + 0.28 * uEnergy) * (0.4 + 0.6 * z);

        // Fresnel rim in the glow colour.
        float fres = pow(1.0 - z, 2.2);
        inner += palette(0.3 + 0.2 * f2) * fres * (0.35 + 0.55 * uGlow);

        // Small, soft specular highlight (glass feel).
        vec2 hl = q - vec2(-0.36, 0.42);
        inner += vec3(0.92, 0.96, 1.0) * 0.16 * exp(-dot(hl, hl) * 10.0);

        float edge = 1.0 - smoothstep(-1.5 * px, 1.5 * px, d);
        col = inner * edge;
        alpha = edge;
    }

    // Outer glow (premultiplied, composited under the sphere edge).
    float outside = max(d, 0.0);
    vec3 gcol = mix(palette(0.28), palette(0.55), 0.5 + 0.5 * sin(t * 0.4));
    float g = uGlow * (0.55 * exp(-outside * 11.0) + 0.2 * exp(-outside * 4.0));
    // Fade the glow to exactly zero before the canvas edge (no visible square).
    g *= 1.0 - smoothstep(0.72, 0.98, r);

    // Level-driven halo ring that follows the silhouette.
    float ringR = R * (1.1 + 0.16 * uLevel);
    float ringW = 0.010 + 0.018 * uLevel;
    float rd = (r - ringR) / ringW;
    g += uRing * 0.45 * exp(-rd * rd);

    g = clamp(g, 0.0, 1.0);
    col += gcol * g * (1.0 - alpha);
    alpha += g * (1.0 - alpha);

    // Fixed ordered-ish dither: removes banding, never animates (no shimmer).
    col += (dither(gl_FragCoord.xy) - 0.5) / 255.0 * alpha;

    gl_FragColor = vec4(clamp(col, 0.0, 1.0), clamp(alpha, 0.0, 1.0));
}
`;
}
