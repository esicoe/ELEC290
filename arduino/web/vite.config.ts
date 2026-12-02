import preact from "@preact/preset-vite";
import tailwindcss from "@tailwindcss/vite";
import { defineConfig } from "vite";

// Where "npm run dev" sends API calls. Change and save; Vite restarts itself.
//   "board": this computer on a module's WiFi
//   "mock":  "npm run mock" (mock/server.mjs) running on this computer
// API_TARGET=http://host:port npm run dev overrides it for one run.
const API: keyof typeof API_HOSTS = "mock";

const API_HOSTS = {
  board: "http://192.168.4.1",
  mock: "http://localhost:8080",
};
const API_TARGET = process.env.API_TARGET ?? API_HOSTS[API];

// Which module this browser is, for the mock (it plays both). Override per tab
// with ?node=Node01 in the page URL, or MOCK_NODE=Node01 npm run dev.
// The board ignores it, and production builds never send it.
const NODE = "Node02";

export default defineConfig({
  plugins: [preact(), tailwindcss()],
  publicDir: false,
  define: { __NODE__: JSON.stringify(process.env.MOCK_NODE ?? NODE) },
  server: {
    proxy: {
      ...Object.fromEntries(["/status", "/messages", "/send"].map((path) => [path, API_TARGET])),
      // Only the mock serves /ws; on the board the UI falls back to polling.
      "/ws": { target: API_TARGET, ws: true },
    },
  },
  build: {
    assetsDir: "a",
    modulePreload: { polyfill: false },
    rolldownOptions: {
      output: {
        // Short names: the firmware only accepts 95-byte request lines.
        entryFileNames: "a/[hash].js",
        chunkFileNames: "a/[hash].js",
        assetFileNames: "a/[hash][extname]",
        // One bundle would exceed the per-file limit in scripts/embed.mjs.
        codeSplitting: {
          groups: [{ name: "preact", test: /node_modules[\\/]preact[\\/]dist/ }],
        },
      },
    },
  },
});
