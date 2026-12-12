import { readFileSync } from 'node:fs';
import react from '@vitejs/plugin-react';
import { defineConfig } from 'vite';

// ViroReact on the web: its .web.js files first, react-native as react-native-web, and the renderer's WASM left
// out of the dependency pre-bundling (src/main.tsx hands its URLs to the renderer).
// Phone AR needs HTTPS (camera and motion sensors): AR_CERT and AR_KEY name the certificate and its key (made by
// the local CA, never in git); without them it serves plain HTTP, enough for a desktop browser on localhost.
// /usd/* goes to usdd on the gateway, as in host/twin.
const web = ['.web.tsx', '.web.ts', '.web.jsx', '.web.js', '.tsx', '.ts', '.jsx', '.js', '.json'];
const https = process.env.AR_CERT && process.env.AR_KEY
  ? { cert: readFileSync(process.env.AR_CERT), key: readFileSync(process.env.AR_KEY) }
  : undefined;
const usdd = process.env.USDD ?? 'http://192.0.2.26:8098';
const proxy = { '/usd': { target: usdd, changeOrigin: true, rewrite: (p: string) => p.replace(/^\/usd/, '') } };

export default defineConfig({
  plugins: [react()],
  resolve: { extensions: web, alias: { 'react-native': 'react-native-web' } },
  optimizeDeps: {
    exclude: ['@reactvision/viro-web-renderer'],
    esbuildOptions: { resolveExtensions: web },
  },
  server: { port: 8100, https, proxy },
  preview: { port: 8100, https, proxy },
});
