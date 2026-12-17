import { cp, mkdir, rm, writeFile } from "node:fs/promises";
import { dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const website = dirname(fileURLToPath(import.meta.url));
const output = resolve(website, "../dist");
const publicFiles = [
  "index.html",
  "docs.html",
  "styles.css",
  "app.js",
  "assets",
];

await rm(output, { recursive: true, force: true });
await mkdir(output, { recursive: true });
for (const file of publicFiles) {
  await cp(resolve(website, file), resolve(output, file), { recursive: true });
}
await writeFile(resolve(output, ".nojekyll"), "");
console.log(`Piskra website built in ${output}`);
