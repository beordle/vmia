import {run} from './probe.mjs';
onmessage = ({data}) => run(r => postMessage(r), name => data.includes(name)).then(() => postMessage({done: true}));
