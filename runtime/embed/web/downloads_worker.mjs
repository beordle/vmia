// The worker behind downloads.mjs: it only waits for the network and for messages. By import(), for a
// module that cannot load is told to nobody by a static one in every browser (worker.mjs).
const {fetchModule} = await import('./downloads.mjs').catch(() => ({}));

onmessage = async ({data: {id, url, integrity}}) => {
  try {
    postMessage({id, module: await fetchModule(url, integrity)});
  } catch (error) {
    postMessage({id, error: error.message});
  }
};
postMessage(fetchModule ? 'ready' : 'failed');
