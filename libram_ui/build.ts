import { build } from "bun";
import { generateSvelteElementTypings } from "./generate-svelte-elements.ts";
import { generateEmbeddedSvelteModules } from "./generate-svelte-embedded.ts";

await build({
  entrypoints: ['./compiler.ts', './renderer.ts', './svelte-internal.js'],
  outdir: './dist',
  sourcemap: "inline",
  conditions: ["svelte-custom-renderer"],
});

generateSvelteElementTypings();
generateEmbeddedSvelteModules();