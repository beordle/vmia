// Main-thread WebAudio player for vmia.wasm (/dev/dsp S16LE PCM chunks via postMessage).
// Works without COOP/COEP or SharedArrayBuffer; unlocks AudioContext on first user gesture.
export class WebAudioPlayer {
  #ctx = null;
  #streams = new Map(); // id -> {rate, channels, nextTime}
  #pending = []; // queued chunks before AudioContext is unlocked
  #stats = {streamsOpened: 0, chunksPlayed: 0, framesPlayed: 0, state: 'idle'};

  constructor() {
    const unlock = () => this.unlock();
    window.addEventListener('pointerdown', unlock, {passive: true});
    window.addEventListener('keydown', unlock, {passive: true});
  }

  get stats() { return {...this.#stats, state: this.#ctx?.state ?? this.#stats.state}; }

  #ensureContext() {
    if (this.#ctx) return this.#ctx;
    const AudioCtx = window.AudioContext || window.webkitAudioContext;
    if (!AudioCtx) return null;
    this.#ctx = new AudioCtx();
    this.#stats.state = this.#ctx.state;
    return this.#ctx;
  }

  unlock() {
    const ctx = this.#ensureContext();
    if (!ctx) return;
    if (ctx.state === 'suspended') {
      ctx.resume().then(() => {
        this.#stats.state = ctx.state;
        this.#drainPending();
      }).catch(() => {});
    } else {
      this.#drainPending();
    }
  }

  open(id, rate, channels, bits) {
    this.#streams.set(id, {rate: rate || 48000, channels: channels || 2, bits: bits || 16, nextTime: 0});
    this.#stats.streamsOpened++;
    this.#ensureContext();
  }

  write(id, pcmBytes) {
    const stream = this.#streams.get(id);
    if (!stream || !pcmBytes.byteLength) return;
    const ctx = this.#ensureContext();
    if (!ctx) return;
    const sampleCount = Math.floor(pcmBytes.byteLength / 2);
    const frameCount = Math.floor(sampleCount / stream.channels);
    if (frameCount <= 0) return;

    const view = new DataView(pcmBytes.buffer, pcmBytes.byteOffset, pcmBytes.byteLength);
    const buffer = ctx.createBuffer(stream.channels, frameCount, stream.rate);
    for (let ch = 0; ch < stream.channels; ++ch) {
      const dst = buffer.getChannelData(ch);
      for (let i = 0; i < frameCount; ++i) {
        const s = view.getInt16((i * stream.channels + ch) * 2, true);
        dst[i] = s / 32768.0;
      }
    }
    this.#stats.chunksPlayed++;
    this.#stats.framesPlayed += frameCount;

    if (ctx.state === 'suspended') {
      this.#pending.push({id, buffer});
      if (this.#pending.length > 64) this.#pending.shift();
      ctx.resume().then(() => this.#drainPending()).catch(() => {});
      return;
    }
    this.#schedule(stream, buffer);
  }

  #schedule(stream, buffer) {
    const ctx = this.#ctx;
    if (!ctx) return;
    const now = ctx.currentTime;
    const startAt = Math.max(now + 0.02, stream.nextTime || now + 0.02);
    const src = ctx.createBufferSource();
    src.buffer = buffer;
    src.connect(ctx.destination);
    src.start(startAt);
    stream.nextTime = startAt + buffer.duration;
  }

  #drainPending() {
    if (!this.#ctx || this.#ctx.state !== 'running') return;
    const items = this.#pending.splice(0);
    for (const {id, buffer} of items) {
      const stream = this.#streams.get(id);
      if (stream) this.#schedule(stream, buffer);
    }
  }

  close(id) {
    this.#streams.delete(id);
  }
}
