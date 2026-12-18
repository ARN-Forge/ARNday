// Minimal typings for the two Node built-ins the tests use, so the prototype
// does not need @types/node just for type-checking.
declare module 'node:test' {
    export function test(name: string, fn: () => void | Promise<void>): void;
    export function describe(name: string, fn: () => void): void;
}
declare module 'node:fs' {
    export function readFileSync(path: string, encoding: 'utf8'): string;
    export function readdirSync(path: string): string[];
    export function statSync(path: string): { isDirectory(): boolean };
}
declare module 'node:path' {
    export function join(...parts: string[]): string;
}
declare module 'node:url' {
    export function fileURLToPath(url: URL | string): string;
}
declare module 'node:assert/strict' {
    interface Assert {
        (value: unknown, message?: string): asserts value;
        ok(value: unknown, message?: string): asserts value;
        equal(actual: unknown, expected: unknown, message?: string): void;
        notEqual(actual: unknown, expected: unknown, message?: string): void;
        deepEqual(actual: unknown, expected: unknown, message?: string): void;
    }
    const assert: Assert;
    export default assert;
}
