// Minimal typings for the Node built-ins used by the tests (no @types/node).
declare module 'node:test' {
    export function test(name: string, fn: () => void | Promise<void>): void;
    export function describe(name: string, fn: () => void): void;
}
declare module 'node:assert/strict' {
    interface Assert {
        (value: unknown, message?: string): asserts value;
        ok(value: unknown, message?: string): asserts value;
        equal(actual: unknown, expected: unknown, message?: string): void;
        notEqual(actual: unknown, expected: unknown, message?: string): void;
        deepEqual(actual: unknown, expected: unknown, message?: string): void;
        rejects(fn: Promise<unknown> | (() => Promise<unknown>), check?: unknown, message?: string): Promise<void>;
    }
    const assert: Assert;
    export default assert;
}
declare module 'node:fs' {
    export function readFileSync(path: string, encoding: 'utf8'): string;
    export function readdirSync(path: string): string[];
}
declare module 'node:path' {
    export function join(...parts: string[]): string;
}
declare module 'node:url' {
    export function fileURLToPath(url: URL | string): string;
}
