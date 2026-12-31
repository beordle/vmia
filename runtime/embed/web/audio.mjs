// The page's part of the guest's sound (refactor/62-audio.md, section 4): it makes the AudioContext, once
// the guest plays something, and hands the ports of the workers to the mixer in it (mixer.mjs), so
// that no sound passes through the main thread. A browser plays nothing before the user did
// something in the page: until then the context waits, and what falls due meanwhile is not heard.
export class WebAudioPlayer {
  #context = null;
  #node = null;       // the AudioWorkletNode, once there is one
  #waiting = null;    // of the instance now: {early, ports}, while the page still listens to them
  #stats = {};
  #volume = 1;
  #gain = null;

  constructor() {
    const resume = () => this.#resume();
    for (const event of ['pointerdown', 'pointerup', 'keydown', 'touchend'])
      addEventListener(event, resume, {passive: true, capture: true});
  }

  // What the mixer last said of itself, and the context's state.
  get stats() { return {...this.#stats, state: this.#context?.state ?? 'none'}; }

  // How loud the page plays the guest's sound, 0 to 1: the guest is not told.
  get volume() { return this.#volume; }
  set volume(value) {
    this.#volume = Math.min(1, Math.max(0, value));
    if (this.#gain) this.#gain.gain.value = this.#volume;
  }

  // A port for a new instance's worker (`output.audio` of vmia.mjs), whose sound takes the last one's place.
  connect() {
    const {port1, port2} = new MessageChannel();
    this.#waiting = {early: [], ports: []};
    this.#listen(port1, this.#waiting);
    if (this.#node) this.#handOver();
    return port2;
  }

  #listen(port, waiting) {
    waiting.ports.push(port);
    port.onmessage = ({data}) => {
      if (data.what === 'port') return this.#listen(data.port, waiting);
      waiting.early.push(data);
      if (!this.#context) this.#start();
    };
  }

  // The ports go with what still waits in them.
  #handOver() {
    const {early, ports} = this.#waiting;
    this.#waiting = null;
    this.#node.port.postMessage({early, ports}, ports);
  }

  async #start() {
    this.#context = new (globalThis.AudioContext ?? globalThis.webkitAudioContext)({latencyHint: 'interactive'});
    this.#resume();
    const node = await this.#mixer(this.#context);
    node.port.onmessage = ({data}) => { this.#stats = data; };
    this.#gain = this.#context.createGain();
    this.#gain.gain.value = this.#volume;
    this.#gain.connect(this.#context.destination);
    node.connect(this.#gain);
    this.#node = node;
    if (this.#waiting) this.#handOver();
  }

  // Where a page may have no AudioWorklet (plain http from another machine), the same mixer on the
  // main thread, in blocks of 2048 frames.
  async #mixer(context) {
    if (context.audioWorklet) {
      await context.audioWorklet.addModule(new URL('mixer.mjs', import.meta.url));
      return new AudioWorkletNode(context, 'vmia-mixer', {numberOfInputs: 0, outputChannelCount: [2]});
    }
    const {mixerOf} = await import('./mixer.mjs');
    const node = context.createScriptProcessor(2048, 0, 2);
    let mixer = null;
    node.onaudioprocess = ({outputBuffer}) => {
      if (!mixer) return;
      mixer.render([outputBuffer.getChannelData(0), outputBuffer.getChannelData(1)], context.sampleRate);
      this.#stats = mixer.stats;
    };
    return {
      port: {postMessage: message => { mixer = mixerOf(message); }, onmessage: null},
      connect: destination => node.connect(destination),
    };
  }

  #resume() {
    if (this.#context && this.#context.state !== 'running') this.#context.resume().catch(() => {});
  }
}
