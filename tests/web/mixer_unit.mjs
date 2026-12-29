// The page's mixer (runtime/embed/web/mixer.mjs) on a clock the test turns: when a stream starts, what a
// late guest sounds like, the clocks' difference, sound that fell due while nothing played, order.
import assert from 'node:assert/strict';
import {Mixer} from '../../runtime/embed/web/mixer.mjs';

const RATE = 48000, BLOCK = 128;

// A guest that writes 10 ms of a 440 Hz sine at a time, and a device that renders on time.
function run({seconds, rate = 44100, channels = 2, writes, device = 1, from = 0}) {
  let now = 1000; // seconds
  const mixer = new Mixer(() => now), left = [], block = [new Float32Array(BLOCK), new Float32Array(BLOCK)];
  let order = 0, frame = 0;
  const send = (what, more) => mixer.take({what, order: order++, stream: 1, at: now * 1000, ...more});
  const write = ms => {
    const frames = Math.round(rate * ms / 1000), pcm = new Int16Array(frames * channels);
    for (let i = 0; i < frames; ++i, ++frame)
      for (let c = 0; c < channels; ++c) pcm[i * channels + c] = Math.round(16000 * Math.sin(2 * Math.PI * 440 * frame / rate));
    send('write', {pcm: pcm.buffer});
  };
  send('open', {rate, channels});
  const begin = now;
  for (let n = 0; n * BLOCK / RATE < seconds; ++n) {
    now = begin + n * BLOCK / RATE * device;
    writes(now - begin, write, send);
    if (now - begin >= from) {
      mixer.render(block, RATE);
      left.push(...block[0]);
    }
  }
  return {mixer, left};
}
// Writes 40 ms at once, then 10 ms every 10 ms, but nothing between `quiet` and `again`.
const steady = (quiet = Infinity, again = 0, until = Infinity) => {
  let next = 0;
  return (now, write) => {
    if (!next) { write(40); next = 0.01; }
    while (now >= next) {
      if (now < quiet || now >= again) { if (next < until) write(10); } else return;
      next += 0.01;
    }
  };
};
const crossings = (samples, a, b) => {
  let n = 0;
  for (let i = Math.floor(a * RATE) + 1; i < b * RATE; ++i) if (samples[i - 1] < 0 && samples[i] >= 0) ++n;
  return n;
};
const quietest = (samples, a, b) => { // the loudest sample of the quietest 5 ms
  let least = 1;
  for (let i = Math.floor(a * RATE); i + 240 < b * RATE; i += 240)
    least = Math.min(least, Math.max(...samples.slice(i, i + 240).map(Math.abs)));
  return least;
};

{ // starts 50 ms after the first write, at the right pitch and level
  const {mixer, left} = run({seconds: 2, writes: steady()});
  const first = left.findIndex(v => v !== 0) / RATE;
  assert.ok(Math.abs(first - 0.05) < 0.004, `started after ${first} s`);
  assert.ok(Math.abs(crossings(left, 0.5, 1.5) - 440) <= 1);
  assert.ok(Math.abs(mixer.stats.peak - 16000 / 32768) < 0.002);
  assert.equal(mixer.stats.breaks, 0);
}
{ // 80 ms without a write: the guest's own 40 and the lead's 50 cover it
  const {mixer, left} = run({seconds: 2, writes: steady(1, 1.08)});
  assert.equal(mixer.stats.breaks, 0);
  assert.ok(quietest(left, 0.5, 1.9) > 0.4);
}
{ // 150 ms without one do not: one break, and from then on a lead of 100 ms, which covers the next
  let writes = steady(1, 1.15);
  const {mixer, left} = run({seconds: 3, writes});
  assert.equal(mixer.stats.breaks, 1);
  assert.ok(Math.abs(mixer.stats.lead - 0.1) < 1e-9);
  assert.ok(quietest(left, 1.05, 1.3) < 0.01);
  assert.ok(quietest(left, 1.5, 2.9) > 0.4);
}
{ // a program that ended its sound and plays again a second later did not break off
  const {mixer} = run({seconds: 3, writes: steady(1, 2)});
  assert.equal(mixer.stats.breaks, 0);
  assert.equal(mixer.stats.lead, 0.05);
}
{ // a device 200 parts in a million slower or faster for ten minutes: the stock neither grows nor ends
  for (const device of [1.0002, 0.9998]) {
    const {mixer} = run({seconds: 600, rate: 8000, channels: 1, writes: steady(), device});
    assert.equal(mixer.stats.breaks, 0, `${device}`);
    assert.ok(mixer.stats.stock > 0.05 && mixer.stats.stock < 0.12, `${device}: ${mixer.stats.stock}`);
  }
}
{ // a page that waits 5 s for a click plays what is due then, not what was
  const {mixer, left} = run({seconds: 6, from: 5, writes: steady()});
  assert.ok(mixer.stats.stock < 0.12, `${mixer.stats.stock}`);
  assert.equal(mixer.stats.breaks, 0);
  assert.ok(quietest(left, 0.1, 0.9) > 0.4);
}
{ // drop: silence at once but for the tail; close: what was written is still heard, then nothing is kept
  const {left} = run({seconds: 1, writes: (now, write, send) => {
    if (now === 0) write(500);
    if (!run.dropped && now >= 0.3) { run.dropped = true; send('drop'); }
  }});
  assert.ok(quietest(left, 0.1, 0.29) > 0.4);
  assert.ok(Math.max(...left.slice(0.32 * RATE).map(Math.abs)) < 1e-3);
  const closed = run({seconds: 1, writes: (now, write, send) => { if (now === 0) { write(200); send('close'); } }});
  assert.ok(quietest(closed.left, 0.06, 0.24) > 0.4);
  assert.ok(Math.max(...closed.left.slice(0.3 * RATE).map(Math.abs)) < 1e-3);
}
{ // messages of two workers out of order
  const mixer = new Mixer(() => 1), pcm = () => new Int16Array(441).fill(1000).buffer;
  mixer.take({what: 'write', order: 2, stream: 1, at: 1000, pcm: pcm()});
  mixer.take({what: 'write', order: 1, stream: 1, at: 1000, pcm: pcm()});
  assert.equal(mixer.stats.received, 0);
  mixer.take({what: 'open', order: 0, stream: 1, at: 1000, rate: 44100, channels: 1});
  assert.equal(mixer.stats.received, 882);
}
console.log('mixer: ok');
