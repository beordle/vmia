// The page's translator (refactor/39-aot.md, section 10): a Web Worker the vmia worker (worker.mjs)
// starts, with an instance of its own of the same vmia.wasm, which runs no guest: it translates what
// the vmia worker's interpreter ran of a region (Vmia.aotPending) with the translator vmia-aot-build
// has (Vmia.aotBuild), joined with what the page made of that region before, so that one image a
// region holds all of it; compiles the modules, keeps the image and its modules (store.mjs) and
// hands them back, compiled, for the instance that runs to take at once. Translating here keeps the
// terminal's worker free while it is done.
//
// Messages: in {type: 'start', module} (vmia.wasm, compiled), {type: 'build', request} (aotPending's);
// out {type: 'built', region, index, modules: [{name, module}], blocks, units, ms} or
// {type: 'failed', region, text}.
import {Vmia} from './sdk.mjs';
import {AotStore} from './store.mjs';

let vmia = null, store = null;
let started = null; // the instance and the store, once both are there
let last = Promise.resolve(); // one build after another

onmessage = ({data}) => {
  if (data.type === 'start') {
    started = (async () => {
      vmia = await Vmia.load(data.module, {stderr: bytes => console.warn(new TextDecoder().decode(bytes))});
      store = await AotStore.open(vmia.translator());
    })();
  } else if (data.type === 'build') {
    last = last.then(() => started).then(() => build(data.request))
      .catch(error => postMessage({type: 'failed', region: data.request.region, text: error?.message ?? String(error)}));
  } else if (data.type === 'build_super') {
    last = last.then(() => started).then(() => buildSuper(data.requests, data.roRegions, data.hotProfile))
      .catch(error => postMessage({type: 'failed', region: 'super-module', text: error?.message ?? String(error)}));
  }
};

async function build(request) {
  try {
    const began = performance.now();
    const before = await store?.image(request.region);
    const profile = (before?.profile ?? '') + request.profile;
    const built = vmia.aotBuild({...request, profile});
    const ms = performance.now() - began;
    // Kept as Blobs (store.mjs): the vmia worker compiles them from there, their bytes never in its heap.
    const modules = await Promise.all(built.modules.map(async m =>
      ({name: m.name, bytes: new Blob([m.bytes]), module: await WebAssembly.compile(m.bytes)})));
    await store?.putImage({region: request.region, profile, index: built.index, blocks: built.translated}, modules)
      .catch(error => console.warn(`vmia: the image made here was not kept: ${error?.message ?? error}`));
    postMessage({type: 'built', region: request.region, index: built.index, blocks: built.translated,
      units: built.units, ms, cached: vmia.cachedRegions(), modules: modules.map(({name, module}) => ({name, module}))});
  } catch (error) {
    postMessage({type: 'failed', region: request.region, text: error?.message ?? String(error)});
  }
}

async function buildSuper(requests, roRegions, hotProfile) {
  try {
    const began = performance.now();
    const merged = await Promise.all(requests.map(async req => {
      const before = await store?.image(req.region);
      return {...req, profile: (before?.profile ?? '') + req.profile};
    }));
    const built = vmia.aotBuildMulti(merged, roRegions ?? [], hotProfile ?? '');
    const ms = performance.now() - began;
    const modules = await Promise.all(built.modules.map(async m =>
      ({name: m.name, module: await WebAssembly.compile(m.bytes)})));
    postMessage({type: 'built_super', index: built.index, blocks: built.translated,
      units: built.units, ms, cached: vmia.cachedRegions(), modules});
  } catch (error) {
    postMessage({type: 'failed', region: 'super-module', text: error?.message ?? String(error)});
  }
}
