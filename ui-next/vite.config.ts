import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import path from "node:path";

// Build flat assets next to Hermit's other web/ files so embed_web.sh picks
 // them up without a nested-directory change.
export default defineConfig({
  plugins: [react()],
  root: path.resolve(__dirname),
  base: "/",
  server: {
    port: 5173,
    proxy: {
      "/api": "http://127.0.0.1:8787",
    },
  },
  build: {
    outDir: path.resolve(__dirname, "../web"),
    emptyOutDir: false,
    assetsDir: ".",
    cssCodeSplit: false,
    rollupOptions: {
      input: path.resolve(__dirname, "ui-next.html"),
      output: {
        // One JS + one CSS: Hermit's embed_web.sh only ships flat web/* files,
        // and lucide's per-icon chunks would otherwise flood the binary.
        inlineDynamicImports: true,
        entryFileNames: "ui-next.js",
        assetFileNames: (info) => {
          const n = info.name || "";
          if (n.endsWith(".css")) return "ui-next.css";
          return "ui-next-asset-[name][extname]";
        },
      },
    },
  },
});
