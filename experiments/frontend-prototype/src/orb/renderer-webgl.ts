// SPDX-License-Identifier: MIT
//
// renderer-webgl.ts — draws OrbParams with one full-screen triangle.
//
// Works on an HTMLCanvasElement (main-thread mode) or an OffscreenCanvas
// (worker mode). Per frame it only writes 12 float uniforms and issues one
// draw call: no allocations, no buffer uploads, no state queries.
//
// Quality tiers trade shader octaves and render resolution:
//   high   : 4 octaves + domain warp, DPR capped at 2.0, 100 % resolution
//   medium : 3 octaves + domain warp, DPR capped at 1.25, 85 % resolution
//   low    : 2 octaves, no warp,      DPR capped at 1.0,  60 % resolution
// The CSS renderer (renderer-css.ts) is the final fallback without WebGL.

import type { OrbParams } from './controller.ts';
import { NOISE_SIZE, VERTEX_SHADER, fragmentShader, makeNoiseTexture, type ShaderTier } from './shaders.ts';

type AnyCanvas = HTMLCanvasElement | OffscreenCanvas;
type GL = WebGLRenderingContext | WebGL2RenderingContext;

const TIER_CONFIG: Record<ShaderTier, { dprCap: number; scale: number }> = {
    high: { dprCap: 2.0, scale: 1.0 },
    medium: { dprCap: 1.25, scale: 0.85 },
    low: { dprCap: 1.0, scale: 0.6 },
};

const UNIFORMS = [
    'uRes', 'uTime', 'uEnergy', 'uDeform', 'uHue', 'uScale',
    'uGlow', 'uSwirl', 'uLevel', 'uRing', 'uPulse',
] as const;
type UniformName = typeof UNIFORMS[number];

export class WebGLOrbRenderer {
    readonly kind: 'webgl2' | 'webgl1';
    private readonly canvas: AnyCanvas;
    private gl: GL;
    private program: WebGLProgram | null = null;
    private buffer: WebGLBuffer | null = null;
    private noiseTex: WebGLTexture | null = null;
    private readonly useNoiseTexture: boolean;
    private loc: Partial<Record<UniformName, WebGLUniformLocation | null>> = {};
    private tier_: ShaderTier;
    private cssW = 1;
    private cssH = 1;
    private dpr = 1;
    private lost = false;

    /** Returns null when WebGL is unavailable or the shader fails to compile. */
    static create(canvas: AnyCanvas, tier: ShaderTier, noiseTexture = true): WebGLOrbRenderer | null {
        const attrs: WebGLContextAttributes = {
            alpha: true,
            premultipliedAlpha: true,
            antialias: false,          // the shader does its own edge AA
            depth: false,
            stencil: false,
            preserveDrawingBuffer: false,
            powerPreference: 'low-power', // integrated GPU is enough; spares battery
        };
        let gl: GL | null = canvas.getContext('webgl2', attrs) as WebGL2RenderingContext | null;
        let kind: 'webgl2' | 'webgl1' = 'webgl2';
        if (!gl) {
            gl = canvas.getContext('webgl', attrs) as WebGLRenderingContext | null;
            kind = 'webgl1';
        }
        if (!gl) return null;
        const r = new WebGLOrbRenderer(canvas, gl, kind, tier, noiseTexture);
        return r.build() ? r : null;
    }

    private constructor(canvas: AnyCanvas, gl: GL, kind: 'webgl2' | 'webgl1', tier: ShaderTier,
                        noiseTexture: boolean) {
        this.canvas = canvas;
        this.gl = gl;
        this.kind = kind;
        this.tier_ = tier;
        this.useNoiseTexture = noiseTexture;
        const target = canvas as unknown as EventTarget;
        target.addEventListener('webglcontextlost', (e: Event) => {
            e.preventDefault(); // allow restoration
            this.lost = true;
            this.program = null;
            this.buffer = null;
            this.noiseTex = null;
        });
        target.addEventListener('webglcontextrestored', () => {
            this.lost = false;
            this.build();
            this.applySize();
        });
    }

    get tier(): ShaderTier {
        return this.tier_;
    }

    get noise(): 'texture' | 'procedural' {
        return this.useNoiseTexture ? 'texture' : 'procedural';
    }

    get isLost(): boolean {
        return this.lost;
    }

    /** Pixel size of the drawing buffer (for diagnostics). */
    get bufferSize(): { w: number; h: number } {
        return { w: this.canvas.width, h: this.canvas.height };
    }

    setTier(tier: ShaderTier): boolean {
        if (tier === this.tier_) return true;
        const prev = this.tier_;
        this.tier_ = tier;
        if (!this.build()) {
            this.tier_ = prev;
            this.build();
            return false;
        }
        this.applySize();
        return true;
    }

    resize(cssW: number, cssH: number, dpr: number): void {
        this.cssW = Math.max(1, cssW);
        this.cssH = Math.max(1, cssH);
        this.dpr = dpr > 0 ? dpr : 1;
        this.applySize();
    }

    render(p: OrbParams): void {
        const gl = this.gl;
        if (this.lost || !this.program) return;
        const l = this.loc;
        gl.uniform2f(l.uRes ?? null, this.canvas.width, this.canvas.height);
        gl.uniform1f(l.uTime ?? null, p.time);
        gl.uniform1f(l.uEnergy ?? null, p.energy);
        gl.uniform1f(l.uDeform ?? null, p.deform);
        gl.uniform1f(l.uHue ?? null, p.hue);
        gl.uniform1f(l.uScale ?? null, p.scale);
        gl.uniform1f(l.uGlow ?? null, p.glow);
        gl.uniform1f(l.uSwirl ?? null, p.swirl);
        gl.uniform1f(l.uLevel ?? null, p.level);
        gl.uniform1f(l.uRing ?? null, p.ring);
        gl.uniform1f(l.uPulse ?? null, p.pulse);
        gl.clearColor(0, 0, 0, 0);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
    }

    dispose(): void {
        const gl = this.gl;
        if (this.program) gl.deleteProgram(this.program);
        if (this.buffer) gl.deleteBuffer(this.buffer);
        if (this.noiseTex) gl.deleteTexture(this.noiseTex);
        this.program = null;
        this.buffer = null;
        this.noiseTex = null;
    }

    private applySize(): void {
        const cfg = TIER_CONFIG[this.tier_];
        const ratio = Math.min(this.dpr, cfg.dprCap) * cfg.scale;
        const w = Math.max(1, Math.round(this.cssW * ratio));
        const h = Math.max(1, Math.round(this.cssH * ratio));
        if (this.canvas.width !== w) this.canvas.width = w;
        if (this.canvas.height !== h) this.canvas.height = h;
        if (!this.lost) this.gl.viewport(0, 0, w, h);
    }

    private build(): boolean {
        const gl = this.gl;
        if (gl.isContextLost()) return false;
        const vs = compile(gl, gl.VERTEX_SHADER, VERTEX_SHADER);
        const fs = compile(gl, gl.FRAGMENT_SHADER, fragmentShader(this.tier_, this.useNoiseTexture));
        if (!vs || !fs) return false;
        const prog = gl.createProgram();
        if (!prog) return false;
        gl.attachShader(prog, vs);
        gl.attachShader(prog, fs);
        gl.bindAttribLocation(prog, 0, 'aPos');
        gl.linkProgram(prog);
        gl.deleteShader(vs);
        gl.deleteShader(fs);
        if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
            console.error('orb: program link failed', gl.getProgramInfoLog(prog));
            gl.deleteProgram(prog);
            return false;
        }
        if (this.program) gl.deleteProgram(this.program);
        this.program = prog;
        gl.useProgram(prog);
        for (const name of UNIFORMS) this.loc[name] = gl.getUniformLocation(prog, name);

        if (!this.buffer) {
            this.buffer = gl.createBuffer();
            gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);
            // One triangle covering the viewport.
            gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 3, -1, -1, 3]), gl.STATIC_DRAW);
            gl.enableVertexAttribArray(0);
            gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);
        }
        if (this.useNoiseTexture && !this.noiseTex) {
            const tex = gl.createTexture();
            if (!tex) return false;
            gl.activeTexture(gl.TEXTURE0);
            gl.bindTexture(gl.TEXTURE_2D, tex);
            gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
            gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, NOISE_SIZE, NOISE_SIZE, 0,
                          gl.RGBA, gl.UNSIGNED_BYTE, makeNoiseTexture());
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.REPEAT);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.REPEAT);
            this.noiseTex = tex;
        }
        const samplerLoc = gl.getUniformLocation(prog, 'uNoise');
        if (samplerLoc) gl.uniform1i(samplerLoc, 0);

        gl.disable(gl.DEPTH_TEST);
        gl.disable(gl.BLEND); // we write premultiplied colour straight into a transparent canvas
        return true;
    }
}

function compile(gl: GL, type: number, src: string): WebGLShader | null {
    const sh = gl.createShader(type);
    if (!sh) return null;
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
        console.error('orb: shader compile failed', gl.getShaderInfoLog(sh));
        gl.deleteShader(sh);
        return null;
    }
    return sh;
}
