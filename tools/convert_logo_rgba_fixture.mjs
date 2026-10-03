import assert from "node:assert/strict";
import { readFile, writeFile } from "node:fs/promises";
import { runInNewContext } from "node:vm";

const [input, output] = process.argv.slice(2);
if (!input || !output) throw new Error("Usage: node tools/convert_logo_rgba_fixture.mjs input-128.rgba output.vjmesh");
const pixels = await readFile(input);
assert.equal(pixels.length, 128 * 128 * 4, "fixture must be 128×128 RGBA");
const html = await readFile(new URL("../web-ui/logo-workshop.html", import.meta.url), "utf8");
const begin = html.indexOf("function addQuad(");
const end = html.indexOf("function rebuild(){", begin);
assert(begin >= 0 && end > begin);
const context = {
  $: (id) => ({ value: { mask: "auto", threshold: "45", depth: "30" }[id] }),
  document: { createElement: () => ({
    getContext: () => ({ clearRect() {}, drawImage() {}, getImageData: () => ({ data: pixels }) }),
  }) },
};
runInNewContext(html.slice(begin, end), context);
const mesh = context.makeMesh({ width: 128, height: 128 });
const bytes = Buffer.alloc(16 + mesh.vertices.byteLength + mesh.indices.byteLength);
bytes.write("VJMESH1\0", 0, "ascii");
bytes.writeUInt32LE(mesh.vertices.length / 8, 8);
bytes.writeUInt32LE(mesh.indices.length, 12);
Buffer.from(mesh.vertices.buffer).copy(bytes, 16);
Buffer.from(mesh.indices.buffer).copy(bytes, 16 + mesh.vertices.byteLength);
await writeFile(output, bytes);
console.log(JSON.stringify({ cells: mesh.cells, resolution: mesh.resolution, vertices: mesh.vertices.length / 8, triangles: mesh.indices.length / 3, bytes: bytes.length, output }));
