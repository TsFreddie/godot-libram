import { compile as svelteCompile, type CompileOptions } from 'svelte/compiler';

export function compile(source: string, options: CompileOptions) {
    return svelteCompile(source, {
      ...options,
      runes: true,
      hmr: options.hmr === true,
      experimental: {
        ...options.experimental,
        customRenderer: "__svelte-renderer__"
      }
    })
}