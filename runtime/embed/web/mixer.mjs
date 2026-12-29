// Plays the guest's sound in an AudioWorklet (refactor/62-audio.md, section 4): the messages of
// embed/js/audio.mjs come straight from the workers that run the guest, past the page's main thread.
//
// The guest's sound card keeps the time: a sample is due a fixed `lead` after its place in the stream
// (HostAudio.lead_ms, 50 ms), so a guest that is late by less, or a message that is, is not heard to
// be. A stream therefore starts `lead` after its first write, and then follows the clock:
//   - The device's clock and the computer's differ by some parts in ten thousand, which would empty or
//     fill the stock in an hour of music: the stream plays that much faster or slower (at most 0.5%).
//   - What fell due while nothing was played (a page whose sound waits for the first click, a
//     suspended tab) is not heard later: it is skipped.
//   - A stream that ran dry starts over as at first. If the guest went on within half a second it was
//     meant to go on, and the lead was too short for this machine: it grows by 50 ms, to 200 at most.
//     The guest is not told of the growth: its sound is that much later than it thinks. The lead is this
//     machine's, so every stream of the instance has the one that grew: also the one a snapshot begins
//     anew, whose sound so stays where it was against the picture.

const LEAD = 0.05, LEAD_STEP = 0.05, LEAD_MAX = 0.2; // seconds
const GOES_ON_WITHIN = 0.5, SKIP_PAST = 0.25;
const SMOOTHING = 2, CORRECTION = 10, SPEED_LIMIT = 0.005;
const TAIL = 0.98; // what is left of the last sample after each one of a break, which would click

class Stream {
  constructor(rate, channels, lead) {
    this.rate = rate;
    this.channels = channels;
    this.samples = new Float32Array(1 << 15); // stereo frames, round
    this.written = 0;  // frames
    this.position = 0; // of them played, with a fraction
    this.due = null;   // when frame 0 is, in seconds; null: nothing to play
    this.dryAt = null;
    this.lead = lead;
    this.lag = 0;      // seconds behind the clock, smoothed
    this.closing = false;
    this.last = [0, 0];
  }

  #room(frames) {
    let size = this.samples.length / 2;
    const first = Math.max(0, Math.floor(this.position) - 1);
    if (this.written + frames - first <= size) return;
    const old = this.samples, was = size;
    while (this.written + frames - first > size) size *= 2;
    this.samples = new Float32Array(size * 2);
    for (let i = first; i < this.written; ++i) {
      this.samples[(i % size) * 2] = old[(i % was) * 2];
      this.samples[(i % size) * 2 + 1] = old[(i % was) * 2 + 1];
    }
  }

  // Whether the stream had run dry in the middle of its sound. `lead` is for one that starts (over).
  write(pcm, at, now, lead) {
    const view = new DataView(pcm);
    const frames = Math.floor(pcm.byteLength / 2 / this.channels);
    if (!frames) return false;
    let broke = false;
    if (this.due === null) {
      broke = this.dryAt !== null && at - this.dryAt < GOES_ON_WITHIN;
      this.lead = broke ? Math.min(LEAD_MAX, Math.max(lead, this.lead + LEAD_STEP)) : lead;
      this.written = this.position = this.lag = 0;
      this.due = at + this.lead;
      this.dryAt = null;
    }
    this.#room(frames);
    const size = this.samples.length / 2, right = this.channels > 1 ? 1 : 0;
    for (let i = 0; i < frames; ++i) {
      const to = ((this.written + i) % size) * 2, from = i * this.channels;
      this.samples[to] = view.getInt16(from * 2, true) / 32768;
      this.samples[to + 1] = view.getInt16((from + right) * 2, true) / 32768;
    }
    this.written += frames;
    this.skipped(now);
    return broke;
  }

  // Skips what was due more than `past` ago: how many frames.
  skipped(now, past = SKIP_PAST) {
    if (this.due === null) return 0;
    const late = (now - this.due) - this.position / this.rate;
    if (late <= past) return 0;
    const from = this.position;
    this.position = Math.min(this.written, this.position + late * this.rate);
    this.lag = 0;
    return this.position - from;
  }

  drop() {
    this.due = this.dryAt = null;
    this.written = this.position = 0;
  }

  #sample(index, channel) {
    return index < 0 || index >= this.written ? 0 : this.samples[(index % (this.samples.length / 2)) * 2 + channel];
  }

  // Adds the stream to `out` (a Float32Array for each side); `now` is when its first sample is played.
  render(out, rate, now) {
    const length = out[0].length;
    let i = 0;
    if (this.due !== null) {
      if (this.position === 0 && now < this.due) i = Math.min(length, Math.round((this.due - now) * rate));
      else this.lag += ((now - this.due) - this.position / this.rate - this.lag) * Math.min(1, length / rate / SMOOTHING);
    }
    this.#fade(out, 0, i);
    const speed = 1 + Math.max(-SPEED_LIMIT, Math.min(SPEED_LIMIT, this.lag / CORRECTION));
    const step = this.rate / rate * speed;
    for (; i < length && this.due !== null; ++i) {
      if (this.position >= this.written) {
        this.due = null;
        this.dryAt = now + i / rate;
        break;
      }
      const at = Math.floor(this.position), part = this.position - at;
      for (let side = 0; side < 2; ++side) { // Catmull-Rom through the four frames around
        const a = this.#sample(at - 1, side), b = this.#sample(at, side);
        const c = this.#sample(at + 1, side), d = this.#sample(at + 2, side);
        const value = b + 0.5 * part * (c - a + part * (2 * a - 5 * b + 4 * c - d + part * (3 * (b - c) + d - a)));
        out[side][i] += value;
        this.last[side] = value;
      }
      this.position += step;
    }
    if (i < length) this.#fade(out, i, length);
  }

  #fade(out, from, to) {
    if (Math.abs(this.last[0]) + Math.abs(this.last[1]) < 1e-5) return;
    for (let i = from; i < to; ++i)
      for (let side = 0; side < 2; ++side) out[side][i] += this.last[side] *= TAIL;
  }

  get over() { return this.closing && this.due === null; }
  get stock() { return this.due === null ? 0 : (this.written - this.position) / this.rate; }
}

// The sound of one instance: the messages of all its workers, put in order.
export class Mixer {
  #streams = new Map();
  #next = 0;
  #early = new Map();
  #clock;
  #rendered = -Infinity;
  #lead = LEAD;
  stats = {opened: 0, received: 0, played: 0, breaks: 0, skipped: 0, peak: 0, stock: 0, lead: LEAD};

  constructor(clock = () => Date.now() / 1000) { this.#clock = clock; }

  take(message) {
    this.#early.set(message.order, message);
    for (let next; (next = this.#early.get(this.#next)); ) {
      this.#early.delete(this.#next);
      this.#next = (this.#next + 1) >>> 0;
      this.#handle(next);
    }
  }

  #handle({what, stream: id, at, rate, channels, pcm}) {
    if (what === 'open') {
      this.#streams.set(id, new Stream(rate, channels, this.#lead));
      ++this.stats.opened;
      return;
    }
    const stream = this.#streams.get(id);
    if (!stream) return;
    if (what === 'write') {
      this.stats.received += pcm.byteLength / 2 / stream.channels;
      if (stream.write(pcm, at / 1000, this.#clock(), this.#lead)) {
        ++this.stats.breaks;
        this.#lead = Math.max(this.#lead, stream.lead);
      }
    } else if (what === 'drop') stream.drop();
    else if (what === 'close') stream.closing = true;
  }

  // Fills `out`, a Float32Array for each side, at `rate`.
  render(out, rate) {
    const now = this.#clock();
    for (const side of out) side.fill(0);
    const resumed = now - this.#rendered > SKIP_PAST;
    this.#rendered = now;
    let stock = 0;
    for (const [id, stream] of this.#streams) {
      this.stats.skipped += stream.skipped(now, resumed ? 0 : SKIP_PAST);
      const before = stream.position;
      stream.render(out, rate, now);
      this.stats.played += Math.max(0, stream.position - before);
      stock = Math.max(stock, stream.stock);
      if (stream.over) this.#streams.delete(id);
    }
    this.stats.stock = stock;
    this.stats.lead = this.#lead;
    for (const value of out[0]) if (Math.abs(value) > this.stats.peak) this.stats.peak = Math.abs(value);
  }
}

// What the page sends its node: a new instance's ports, and what came from them before the node was there.
export function mixerOf({early, ports}) {
  const mixer = new Mixer();
  const listen = port => {
    port.onmessage = ({data}) => (data.what === 'port' ? listen(data.port) : mixer.take(data));
  };
  early.forEach(message => mixer.take(message));
  ports.forEach(listen);
  return mixer;
}

if (typeof registerProcessor === 'function') {
  registerProcessor('vmia-mixer', class extends AudioWorkletProcessor {
    #mixer = null;
    #reported = 0;
    constructor() {
      super();
      this.port.onmessage = ({data}) => { this.#mixer = mixerOf(data); };
    }
    process(inputs, [out]) {
      if (!this.#mixer) return true;
      this.#mixer.render(out, sampleRate);
      if (currentTime - this.#reported >= 0.25) {
        this.#reported = currentTime;
        this.port.postMessage(this.#mixer.stats);
      }
      return true;
    }
  });
}
