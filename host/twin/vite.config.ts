import { readFile } from 'node:fs/promises';
import { basename, join } from 'node:path';
import { defineConfig, type Plugin } from 'vite';

// /usd/* goes to usdd on the gateway, which answers only this host (its allow list), never the browser.
// /bento/* goes to the twin updater on the host (host/bento, port 8093): the history for the replay.
const usdd = process.env.USDD ?? 'http://192.0.2.26:8098';
const bento = process.env.BENTO ?? 'http://127.0.0.1:8093';
// /ops/* goes to the operator workstation backend (host/ops, port 8091), for the operator screen (operator.html).
const ops = process.env.OPS ?? 'http://127.0.0.1:8091';
const proxy = {
  '/usd': { target: usdd, changeOrigin: true, rewrite: (p: string) => p.replace(/^\/usd/, '') },
  '/bento': { target: bento, changeOrigin: true, rewrite: (p: string) => p.replace(/^\/bento/, '') },
  '/ops': { target: ops, changeOrigin: true },
};

// A local CA certificate dropped into public/ (the desk view's HTTPS, host/ar) is served as a CA certificate, so a
// phone offers to install it; the static server would send it with no type.
const caCert: Plugin = {
  name: 'ca-cert',
  configurePreviewServer(server) {
    server.middlewares.use(async (req, res, next) => {
      const name = basename((req.url ?? '').split('?')[0]);
      if (!/^[\w.-]+\.crt$/.test(name)) return next();
      try {
        const body = await readFile(join(server.config.build.outDir, name));
        res.setHeader('Content-Type', 'application/x-x509-ca-cert');
        res.setHeader('Content-Disposition', `attachment; filename="${name}"`);
        res.end(body);
      } catch { next(); }
    });
  },
};

export default defineConfig({
  plugins: [caCert],
  build: { rollupOptions: { input: { twin: 'index.html', operator: 'operator.html', habitat: 'habitat.html' } } },
  server: { port: 8099, proxy },
  preview: { port: 8099, proxy },
});
