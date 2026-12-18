// SPDX-License-Identifier: MIT
//
// renderer-css.ts — fallback orb without WebGL.
//
// Used when WebGL is unavailable (blocklisted driver, remote desktop without
// GPU, context creation failure). Built from three layered radial gradients;
// per frame it only writes transform / opacity / filter on existing elements,
// which the compositor can animate cheaply. Same OrbParams input as WebGL.

import type { OrbParams } from './controller.ts';

export class CssOrbRenderer {
    readonly kind = 'css' as const;
    readonly tier = 'css' as const;
    private readonly root: HTMLElement;
    private readonly glow: HTMLElement;
    private readonly body: HTMLElement;
    private readonly sheen: HTMLElement;

    constructor(host: HTMLElement) {
        this.root = document.createElement('div');
        this.root.className = 'css-orb';
        this.glow = document.createElement('div');
        this.glow.className = 'css-orb-glow';
        this.body = document.createElement('div');
        this.body.className = 'css-orb-body';
        this.sheen = document.createElement('div');
        this.sheen.className = 'css-orb-sheen';
        this.body.appendChild(this.sheen);
        this.root.append(this.glow, this.body);
        host.appendChild(this.root);
    }

    setTier(): boolean {
        return true;
    }

    resize(): void {
        // Layout is pure CSS (percentages); nothing to do.
    }

    render(p: OrbParams): void {
        // Low-frequency wobble stands in for the shader's noise deformation.
        const t = p.time;
        const wob = p.deform * 0.6;
        const sx = p.scale * (1 + wob * Math.sin(t * 2.1) + 0.03 * p.pulse);
        const sy = p.scale * (1 + wob * Math.cos(t * 1.7) - 0.02 * p.pulse);
        const rot = (t * 40 * (0.3 + p.swirl)) % 360;
        this.body.style.transform = `scale(${sx.toFixed(4)}, ${sy.toFixed(4)}) rotate(${rot.toFixed(2)}deg)`;
        this.body.style.filter = `hue-rotate(${(p.hue * 360).toFixed(1)}deg) brightness(${(0.85 + 0.35 * p.energy).toFixed(3)})`;
        this.glow.style.opacity = Math.min(1, 0.35 + 0.6 * p.glow + 0.3 * p.ring).toFixed(3);
        this.glow.style.transform = `scale(${(p.scale * (1.15 + 0.12 * p.level)).toFixed(4)})`;
    }

    dispose(): void {
        this.root.remove();
    }
}
