// A browser context whose WebGL2 tells the limits it has on a Mac, where ANGLE draws with Metal
// (src/libANGLE/renderer/metal/DisplayMtl.mm, mtl_common.h), for hosts without one: the numbers alone, over whatever
// GPU there is, which draws as it does. Of a limit this GPU has less of, its own.
const LIMITS = {
  MAX_UNIFORM_BLOCK_SIZE: 16384, MAX_UNIFORM_BUFFER_BINDINGS: 32, MAX_COMBINED_UNIFORM_BLOCKS: 32,
  MAX_VERTEX_UNIFORM_BLOCKS: 16, MAX_FRAGMENT_UNIFORM_BLOCKS: 16, MAX_VERTEX_UNIFORM_VECTORS: 1024,
  MAX_FRAGMENT_UNIFORM_VECTORS: 1024, MAX_VERTEX_UNIFORM_COMPONENTS: 4096, MAX_FRAGMENT_UNIFORM_COMPONENTS: 4096,
  MAX_VARYING_VECTORS: 30, MAX_VERTEX_OUTPUT_COMPONENTS: 120, MAX_FRAGMENT_INPUT_COMPONENTS: 120,
  MAX_ARRAY_TEXTURE_LAYERS: 2048, MAX_3D_TEXTURE_SIZE: 2048, MAX_TEXTURE_IMAGE_UNITS: 16,
  MAX_VERTEX_TEXTURE_IMAGE_UNITS: 16, MAX_COMBINED_TEXTURE_IMAGE_UNITS: 32, MAX_VERTEX_ATTRIBS: 16,
  MAX_DRAW_BUFFERS: 8, MAX_COLOR_ATTACHMENTS: 8, MAX_PROGRAM_TEXEL_OFFSET: 7,
};

// Runs in the page's worker, where the GPU is.
function limit(limits) {
  const {prototype} = WebGL2RenderingContext, {getParameter} = prototype;
  const least = new Map(Object.entries(limits).map(([name, most]) => [prototype[name], most]));
  prototype.getParameter = function (name) {
    const value = getParameter.call(this, name);
    return least.has(name) ? Math.min(value, least.get(name)) : value;
  };
}

export async function asMetal(context) {
  await context.route(url => url.pathname.endsWith('/worker.mjs'), async route => {
    const response = await route.fetch();
    await route.fulfill({response, body: `(${limit})(${JSON.stringify(LIMITS)});\n${await response.text()}`});
  });
}
