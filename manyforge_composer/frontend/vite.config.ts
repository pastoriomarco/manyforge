import { fileURLToPath } from 'node:url';
import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

/** The FlatBuffers TypeScript runtime, imported as `flatbuffers`: the Lyrical
 * image's pinned 25.12.19 `ts/` sources compiled as upstream's ES-module build
 * by scripts/frontend-check.sh --generate (OD-562 (3); tsconfig `paths`). */
const FLATBUFFERS = fileURLToPath(new URL('./src/generated/flatbuffers/flatbuffers.js', import.meta.url));

export default defineConfig(() => {
  const backend = process.env.MANYFORGE_COMPOSER_PROXY_TARGET
    ?? 'http://localhost:9000';
  return {
    plugins: [react()],
    resolve: {
      alias: [{ find: /^flatbuffers$/, replacement: FLATBUFFERS }],
    },
    server: {
      port: 3000,
      proxy: {
        '/api': backend,
        '/ws': { target: backend, ws: true },
      },
    },
    build: {
      outDir: 'dist',
      rolldownOptions: {
        output: {
          codeSplitting: {
            groups: [{
              name: 'vendor',
              test: /node_modules[\\/]/,
              entriesAware: true,
            }],
          },
        },
      },
    },
  };
});
