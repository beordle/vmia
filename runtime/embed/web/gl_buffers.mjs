// WebGL2 buffers whose bytes are in the module's memory (GL's persistent, coherent mappings).
//
//   const back = backBuffers(gl, () => memory);
//   back(buffer, at, size);   // buffer's bytes are the `size` ones at `at`; at 0: no more
//
// A program that maps a buffer once and for all writes it whenever it likes, and what a draw uses is
// what the buffer holds when the draw is made (GL_EXT_buffer_storage). WebGL maps no buffer, so
// the bytes in memory are the buffer, and WebGL's is a copy that is brought up to date before each
// command that reads it, over the ranges that command reads: the vertices of its enabled
// attributes, its indices, its uniform blocks. A second copy of those ranges is kept here to tell
// what has changed; only that is sent.
//
// What GL writes into such a buffer goes to memory: at once for the commands that carry the bytes,
// and after the command for those that make them (transform feedback, readPixels), which is then
// waited for.
//
// WebGL lets a buffer hold indices or anything else, not both; a program's large buffer holds both.
// A backed buffer has a copy for each use, made when it is first bound for it.
//
// The context keeps its own methods in front of WebGL's, as trackState's (gl_state.mjs), which must
// have been applied before: a command that touches no backed buffer goes straight on.

const PAGE = 1 << 16; // what is kept of a copy, made as it is first used
const DATA = 0, INDICES = 1; // the two uses

export function backBuffers(gl, memory) {
  const own = name => gl[name].bind(gl);
  const raw = Object.fromEntries(['bindBuffer', 'bufferData', 'bufferSubData', 'getBufferSubData', 'getParameter',
                                  'getIndexedParameter'].map(name => [name, own(name)]));
  const backed = new Map(); // buffer -> {buffer, at, size, copies: [DATA, INDICES]}
  const standsFor = new WeakMap(); // the second copy's WebGL buffer -> the buffer it is of
  const uses = new WeakMap(); // buffer -> the use it was first bound for
  const bound = new Map(); // target -> buffer, but for ELEMENT_ARRAY_BUFFER
  const uniforms = new Map(); // index -> {buffer, offset, size}, the backed ones
  const arrays = new WeakMap(); // vertex array -> {elements, attributes}
  const noArray = {elements: null, attributes: []}; // where none is bound
  let array = noArray;

  let heap8 = null, heap32 = null;
  const heap = () => {
    const buffer = memory().buffer;
    if (heap8?.buffer !== buffer) heap8 = new Uint8Array(buffer), heap32 = new Int32Array(buffer, 0, buffer.byteLength >>> 2);
    return heap8;
  };
  const at = target => backed.get(target === gl.ELEMENT_ARRAY_BUFFER ? array.elements : bound.get(target));
  const live = target => { const of = backed.size ? at(target) : undefined; return of?.at ? of : undefined; };

  // ---- Copies ------------------------------------------------------------------------------------

  // The WebGL buffer to bind to `target` for `buffer`.
  const named = (target, buffer) => {
    const of = backed.get(buffer);
    if (!of) return buffer;
    const use = target === gl.ELEMENT_ARRAY_BUFFER ? INDICES : DATA;
    if (!of.copies[use]) {
      const made = gl.createBuffer();
      raw.bindBuffer(target, made);
      raw.bufferData(target, of.size, gl.DYNAMIC_DRAW);
      standsFor.set(made, buffer);
      of.copies[use] = {buffer: made, pages: []};
    }
    return of.copies[use].buffer;
  };

  // Sends what has changed of bytes [from, to) since the copy was last brought up to date.
  const send = (of, use, from, to) => {
    from = Math.max(from, 0) & ~3;
    to = Math.min((to + 3) & ~3, of.size & ~3);
    const copy = of.copies[use];
    if (!of.at || !copy || from >= to) return;
    heap();
    let taken = false;
    for (let start = from; start < to;) {
      const index = Math.floor(start / PAGE), page = index * PAGE, end = Math.min(to, page + PAGE);
      const kept = copy.pages[index] ??= new Int32Array(PAGE / 4);
      const base = (of.at + page) / 4;
      let low = (start - page) / 4, high = (end - page) / 4;
      while (low < high && heap32[base + low] === kept[low]) ++low;
      if (low < high) {
        while (heap32[base + high - 1] === kept[high - 1]) --high;
        kept.set(heap32.subarray(base + low, base + high), low);
        if (!taken) raw.bindBuffer(gl.COPY_WRITE_BUFFER, copy.buffer), taken = true;
        raw.bufferSubData(gl.COPY_WRITE_BUFFER, page + 4 * low, kept, low, high - low);
      }
      start = end;
    }
    if (taken) raw.bindBuffer(gl.COPY_WRITE_BUFFER, named(gl.COPY_WRITE_BUFFER, bound.get(gl.COPY_WRITE_BUFFER) ?? null));
  };

  // Brings back what GL has written of bytes [from, to): only what differs from what was sent, as the
  // program may be writing elsewhere in the range. What was there has been sent before.
  const receive = (of, from, to) => {
    to = Math.min(to, of.size);
    if (!of.at || from >= to) return;
    const now = new Uint8Array(to - from);
    raw.bindBuffer(gl.COPY_READ_BUFFER, of.copies[DATA].buffer);
    raw.getBufferSubData(gl.COPY_READ_BUFFER, from, now);
    raw.bindBuffer(gl.COPY_READ_BUFFER, named(gl.COPY_READ_BUFFER, bound.get(gl.COPY_READ_BUFFER) ?? null));
    heap();
    for (let i = 0; i < now.length;) {
      const index = Math.floor((from + i) / PAGE), page = index * PAGE;
      const kept = new Uint8Array((of.copies[DATA].pages[index] ??= new Int32Array(PAGE / 4)).buffer);
      for (; i < now.length && from + i < page + PAGE; ++i) {
        if (now[i] === kept[from + i - page]) continue;
        kept[from + i - page] = heap8[of.at + from + i] = now[i];
      }
    }
  };

  // ---- What a draw reads ---------------------------------------------------------------------------

  const readsBacked = () => array.attributes.some(a => a?.enabled && backed.has(a.buffer));

  // Vertices [low, high) of `instances`, and the uniform blocks.
  const vertices = (low, high, instances) => {
    let of = null, from = 0, to = 0; // attributes side by side in one buffer are one range
    for (const a of array.attributes) {
      if (!a?.enabled) continue;
      const its = backed.get(a.buffer);
      if (!its) continue;
      const [first, end] = a.divisor ? [0, Math.ceil(instances / a.divisor)] : [low, high];
      if (first >= end) continue;
      const start = a.offset + first * a.stride, stop = a.offset + (end - 1) * a.stride + a.bytes;
      if (its === of && start <= to && stop >= from) {
        from = Math.min(from, start), to = Math.max(to, stop);
        continue;
      }
      if (of) send(of, DATA, from, to);
      of = its, from = start, to = stop;
    }
    if (of) send(of, DATA, from, to);
    for (const {buffer, offset, size} of uniforms.values()) {
      const its = backed.get(buffer);
      if (its) send(its, DATA, offset, size ? offset + size : its.size);
    }
  };

  const Indices = {[gl.UNSIGNED_BYTE]: Uint8Array, [gl.UNSIGNED_SHORT]: Uint16Array, [gl.UNSIGNED_INT]: Uint32Array};

  // The lowest and highest vertex, one past it, that `count` indices at `offset` name.
  const verticesOf = (count, type, offset) => {
    const Kind = Indices[type], size = count * Kind.BYTES_PER_ELEMENT, of = backed.get(array.elements);
    let list;
    if (of?.at) {
      if (offset + size > of.size) return [0, 0];
      list = (of.at + offset) % Kind.BYTES_PER_ELEMENT ? new Kind(heap().slice(of.at + offset, of.at + offset + size).buffer)
        : new Kind(heap().buffer, of.at + offset, count);
    } else {
      raw.getBufferSubData(gl.ELEMENT_ARRAY_BUFFER, offset, list = new Kind(count));
    }
    const restart = 2 ** (8 * Kind.BYTES_PER_ELEMENT) - 1; // WebGL2 always restarts at it
    let low = restart, high = -1;
    for (let i = 0; i < count; ++i) {
      const index = list[i];
      if (index === restart) continue;
      if (index < low) low = index;
      if (index > high) high = index;
    }
    return [low, high + 1];
  };

  const elements = (count, type, offset, instances, range) => {
    const of = backed.get(array.elements);
    if (!Indices[type] || count <= 0) return; // WebGL refuses it, or draws nothing
    if (of) send(of, INDICES, offset, offset + count * Indices[type].BYTES_PER_ELEMENT);
    const [low, high] = range ?? (readsBacked() ? verticesOf(count, type, offset) : [0, 0]);
    vertices(low, high, instances);
  };

  // ---- The context's methods -----------------------------------------------------------------------

  const before = (name, prepare) => {
    const call = own(name);
    gl[name] = (...args) => { if (backed.size) prepare(...args); return call(...args); };
  };
  const after = (name, record) => {
    const call = own(name);
    gl[name] = (...args) => { const result = call(...args); record(...args); return result; };
  };

  before('drawArrays', (mode, first, count) => vertices(first, first + count, 1));
  before('drawArraysInstanced', (mode, first, count, instances) => vertices(first, first + count, instances));
  before('drawElements', (mode, count, type, offset) => elements(count, type, offset, 1));
  before('drawElementsInstanced', (mode, count, type, offset, instances) => elements(count, type, offset, instances));
  before('drawRangeElements', (mode, start, end, count, type, offset) => elements(count, type, offset, 1, [start, end + 1]));

  const attribute = index => array.attributes[index] ??= {enabled: false, buffer: null, bytes: 16, stride: 16, offset: 0, divisor: 0};
  const BYTES = {[gl.BYTE]: 1, [gl.UNSIGNED_BYTE]: 1, [gl.SHORT]: 2, [gl.UNSIGNED_SHORT]: 2, [gl.HALF_FLOAT]: 2,
                 [gl.INT]: 4, [gl.UNSIGNED_INT]: 4, [gl.FLOAT]: 4};
  const point = (index, size, type, stride, offset) => {
    const bytes = BYTES[type] ? size * BYTES[type] : 4; // the packed types: four components in 32 bits
    Object.assign(attribute(index), {buffer: bound.get(gl.ARRAY_BUFFER) ?? null, bytes, stride: stride || bytes, offset});
  };
  after('enableVertexAttribArray', index => { attribute(index).enabled = true; });
  after('disableVertexAttribArray', index => { attribute(index).enabled = false; });
  after('vertexAttribDivisor', (index, divisor) => { attribute(index).divisor = divisor; });
  after('vertexAttribPointer', (index, size, type, normalized, stride, offset) => point(index, size, type, stride, offset));
  after('vertexAttribIPointer', (index, size, type, stride, offset) => point(index, size, type, stride, offset));
  after('bindVertexArray', object => {
    array = object ? arrays.get(object) : noArray;
    if (!array) arrays.set(object, array = {elements: null, attributes: []});
  });
  after('deleteVertexArray', object => { if (object && arrays.get(object) === array) array = noArray; });

  const use = (target, buffer) => {
    if (buffer && !uses.has(buffer)) uses.set(buffer, target === gl.ELEMENT_ARRAY_BUFFER ? INDICES : DATA);
  };
  gl.bindBuffer = (target, buffer) => {
    use(target, buffer);
    if (target === gl.ELEMENT_ARRAY_BUFFER) array.elements = buffer;
    else bound.set(target, buffer);
    raw.bindBuffer(target, named(target, buffer));
  };
  const indexed = (name, call) => (target, index, buffer, offset = 0, size = 0) => {
    use(target, buffer);
    const its = named(target, buffer);
    bound.set(target, buffer);
    if (target === gl.UNIFORM_BUFFER) {
      if (backed.has(buffer)) uniforms.set(index, {buffer, offset, size});
      else uniforms.delete(index);
    }
    if (name === 'bindBufferBase') call(target, index, its);
    else call(target, index, its, offset, size);
  };
  for (const name of ['bindBufferBase', 'bindBufferRange']) gl[name] = indexed(name, own(name));
  const theBuffer = value => backed.size && value instanceof WebGLBuffer ? standsFor.get(value) ?? value : value;
  gl.getParameter = name => theBuffer(raw.getParameter(name));
  gl.getIndexedParameter = (name, index) => theBuffer(raw.getIndexedParameter(name, index));
  const deleteBuffer = own('deleteBuffer');
  gl.deleteBuffer = buffer => {
    const of = backed.get(buffer);
    backed.delete(buffer);
    for (const copy of of?.copies ?? []) if (copy && copy.buffer !== buffer) deleteBuffer(copy.buffer);
    deleteBuffer(buffer);
    for (const [target, its] of bound) if (its === buffer) bound.set(target, null);
    for (const [index, its] of uniforms) if (its.buffer === buffer) uniforms.delete(index);
    if (buffer && array.elements === buffer) array.elements = null;
  };

  // ---- Commands that read and write a buffer's bytes ---------------------------------------------

  gl.bufferData = (target, ...rest) => {
    if (!live(target)) raw.bufferData(target, ...rest); // a backed buffer's store is for good
  };
  gl.bufferSubData = (target, offset, data, start = 0, length = 0) => {
    const of = live(target);
    if (!of) return raw.bufferSubData(target, offset, data, start, length);
    const unit = data.BYTES_PER_ELEMENT ?? 1, bytes = length ? length * unit : data.byteLength - start * unit;
    if (offset < 0 || offset + bytes > of.size) return;
    heap().set(new Uint8Array(data.buffer ?? data, (data.byteOffset ?? 0) + start * unit, bytes), of.at + offset);
  };
  gl.getBufferSubData = (target, offset, data, start = 0, length = 0) => {
    const of = live(target);
    if (!of) return raw.getBufferSubData(target, offset, data, start, length);
    const unit = data.BYTES_PER_ELEMENT ?? 1, bytes = length ? length * unit : data.byteLength - start * unit;
    if (offset < 0 || offset + bytes > of.size) return;
    new Uint8Array(data.buffer, data.byteOffset + start * unit, bytes).set(heap().subarray(of.at + offset, of.at + offset + bytes));
  };
  const copyBufferSubData = own('copyBufferSubData');
  gl.copyBufferSubData = (from, to, fromAt, toAt, size) => {
    const source = live(from), target = live(to);
    if (!source && !target) return copyBufferSubData(from, to, fromAt, toAt, size);
    if (fromAt < 0 || toAt < 0 || size <= 0) return;
    if ((source && fromAt + size > source.size) || (target && toAt + size > target.size)) return;
    if (!target) return raw.bufferSubData(to, toAt, heap(), source.at + fromAt, size);
    if (source) return void heap().copyWithin(target.at + toAt, source.at + fromAt, source.at + fromAt + size);
    const bytes = new Uint8Array(size);
    raw.getBufferSubData(from, fromAt, bytes);
    heap().set(bytes, target.at + toAt);
  };
  // Pixels: how far they go in the buffer is the pixel store's to say, so to its end.
  const pixels = target => (...args) => {
    const offset = args.at(-1), of = typeof offset === 'number' ? at(target) : undefined;
    return of ? [of, offset, of.size] : null;
  };
  const unpacked = pixels(gl.PIXEL_UNPACK_BUFFER), packed = pixels(gl.PIXEL_PACK_BUFFER);
  for (const name of ['texImage2D', 'texImage3D', 'texSubImage2D', 'texSubImage3D'])
    before(name, (...args) => { const its = unpacked(...args); if (its) send(its[0], DATA, its[1], its[2]); });
  before('compressedTexSubImage2D', (...args) => { const of = at(gl.PIXEL_UNPACK_BUFFER); if (of) send(of, DATA, args[8], args[8] + args[7]); });
  before('compressedTexSubImage3D', (...args) => { const of = at(gl.PIXEL_UNPACK_BUFFER); if (of) send(of, DATA, args[10], args[10] + args[9]); });
  before('readPixels', (...args) => { const its = packed(...args); if (its) send(its[0], DATA, its[1], its[2]); });
  after('readPixels', (...args) => { const its = backed.size && packed(...args); if (its) receive(...its); });
  // The buffers vertices are recorded into, which WebGL lets nothing else touch while they are bound.
  const bindBase = own('bindBufferBase'), bindRange = own('bindBufferRange');
  const recorded = each => {
    const target = gl.TRANSFORM_FEEDBACK_BUFFER, found = [];
    for (let i = 0; i < raw.getParameter(gl.MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS); ++i) {
      const of = backed.get(gl.getIndexedParameter(gl.TRANSFORM_FEEDBACK_BUFFER_BINDING, i));
      if (of) found.push([of, i, raw.getIndexedParameter(gl.TRANSFORM_FEEDBACK_BUFFER_START, i),
                          raw.getIndexedParameter(gl.TRANSFORM_FEEDBACK_BUFFER_SIZE, i)]);
    }
    if (!found.length) return;
    for (const [, i] of found) bindBase(target, i, null);
    for (const [of, , start, size] of found) each(of, start, size ? start + size : of.size);
    for (const [of, i, start, size] of found) {
      if (size) bindRange(target, i, of.copies[DATA].buffer, start, size);
      else bindBase(target, i, of.copies[DATA].buffer);
    }
    raw.bindBuffer(target, named(target, bound.get(target) ?? null));
  };
  before('beginTransformFeedback', () => recorded((of, from, to) => send(of, DATA, from, to)));
  after('endTransformFeedback', () => { if (backed.size) recorded(receive); });

  // `buffer`, whose store is `size` zeroed bytes and which nothing has written since, is backed.
  return (buffer, place, size) => {
    const of = backed.get(buffer);
    if (!place) {
      if (of) of.at = 0;
      return;
    }
    const copies = [null, null];
    copies[uses.get(buffer) ?? DATA] = {buffer, pages: []};
    backed.set(buffer, {buffer, at: place >>> 0, size, copies});
  };
}
