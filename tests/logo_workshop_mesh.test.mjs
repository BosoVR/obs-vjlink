import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { runInNewContext } from "node:vm";

const html = await readFile(new URL("../web-ui/logo-workshop.html", import.meta.url), "utf8");
const begin = html.indexOf("function addQuad(");
const end = html.indexOf("function rebuild(){", begin);
assert(begin >= 0 && end > begin, "workshop mesh functions must be present");

let pixels;
const controls = { mask: "auto", threshold: "45", depth: "30" };
const context = {
  $: (id) => ({ value: controls[id] }),
  document: { createElement: () => ({
    width: 0, height: 0,
    getContext: () => ({
      clearRect() {}, drawImage() {},
      getImageData: () => ({ data: pixels }),
    }),
  }) },
};
runInNewContext(html.slice(begin, end), context);

const makePixels = (paint) => {
  pixels = new Uint8ClampedArray(128 * 128 * 4);
  for (let y = 0; y < 128; y++) for (let x = 0; x < 128; x++) {
    const [r, g, b, a] = paint(x, y);
    const k = (y * 128 + x) * 4;
    pixels.set([r, g, b, a], k);
  }
};

// An opaque 2:1 JPEG gains transparent letterboxing when fitted to the
// square analysis canvas. Its border must not make auto mode extrude the
// entire white image rectangle.
makePixels((x, y) => {
  if (y < 32 || y >= 96) return [0, 0, 0, 0];
  if (x >= 40 && x < 88 && y >= 48 && y < 80) return [0, 0, 0, 255];
  return [255, 255, 255, y === 32 || y === 95 ? 180 : 255];
});
const opaque = context.makeMesh({ width: 256, height: 128 });
assert.equal(opaque.resolution, 128);
assert.equal(opaque.cells, 48 * 32);

// A logo with red and blue pieces on a uniform charcoal background must
// keep both pieces, even when neither is bright enough for luminance mode.
makePixels((x, y) => {
  if (y >= 35 && y < 85 && x >= 25 && x < 55) return [220, 40, 40, 255];
  if (y >= 35 && y < 85 && x >= 70 && x < 100) return [35, 100, 190, 255];
  return [50, 50, 50, 255];
});
const colorful = context.makeMesh({ width: 128, height: 128 });
assert.equal(colorful.cells, 3000, "automatic mask should preserve both colored logo pieces");

// A white ring on black should keep its hole and use merged front/back spans.
makePixels((x, y) => {
  const radius = Math.hypot(x + 0.5 - 64, y + 0.5 - 64) / 128;
  const white = radius > 0.11 && radius < 0.38;
  return white ? [255, 255, 255, 255] : [0, 0, 0, 255];
});
const ring = context.makeMesh({ width: 128, height: 128 });
assert.equal(ring.resolution, 128);
assert(ring.cells > 4000 && ring.cells < 7000);
assert(ring.vertices.length / 8 < 10000);
assert.equal(ring.indices.length % 3, 0);

// A transparent logo must preserve its interior hole in automatic alpha
// mode. Changing extrusion depth should move front/back faces while keeping
// the 2D mask and triangle topology unchanged.
makePixels((x, y) => {
  const radius = Math.hypot(x + 0.5 - 64, y + 0.5 - 64);
  const opaque = radius > 17 && radius < 43;
  return opaque ? [230, 230, 230, 255] : [0, 0, 0, 0];
});
controls.depth = "15";
const shallow = context.makeMesh({ width: 128, height: 128 });
controls.depth = "80";
const deep = context.makeMesh({ width: 128, height: 128 });
assert(shallow.cells > 4500 && shallow.cells < 5300);
assert.equal(deep.cells, shallow.cells);
assert.equal(deep.indices.length, shallow.indices.length);
const maxZ = (mesh) => {
  let value = 0;
  for (let i = 2; i < mesh.vertices.length; i += 8)
    value = Math.max(value, Math.abs(mesh.vertices[i]));
  return value;
};
assert(maxZ(deep) > maxZ(shallow) * 4);
console.log(`workshop mesh OK: opaque=${opaque.cells} cells, ring=${ring.vertices.length / 8} vertices, transparent=${shallow.cells} cells`);
