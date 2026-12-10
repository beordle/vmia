// Browser WebGPU backend for VMIA's Vulkan Compute forwarding (HOST_GPU_CAPSET_VULKAN = 26).
// Shares the same GPUDevice as WebGPUGl / screen.mjs when available, implementing HostVkApi
// buffer, compute shader, pipeline, and dispatch primitives directly on WebGPU.

export class WebGPUVk {
  #device;
  #adapterInfo;
  #buffers = new Map();   // id -> { gpu: GPUBuffer, size: number }
  #shaders = new Map();   // id -> { module: GPUShaderModule }
  #pipelines = new Map(); // id -> { pipeline: GPUComputePipeline }

  constructor(device, adapterInfo = null) {
    this.#device = device;
    this.#adapterInfo = adapterInfo;
  }

  static async create() {
    if (typeof navigator === 'undefined' || !navigator.gpu) return null;
    try {
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) return null;
      const device = await adapter.requestDevice();
      return new WebGPUVk(device, adapter.info ?? null);
    } catch {
      return null;
    }
  }

  static fromDevice(device, adapterInfo = null) {
    return device ? new WebGPUVk(device, adapterInfo) : null;
  }

  deviceInfo() {
    const limits = this.#device.limits;
    return {
      apiVersion: (1 << 22) | (1 << 12), // Vulkan 1.1
      vendorId: 0x1af4,
      deviceId: 0x1050,
      deviceType: 3, // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU
      maxWorkgroupCount: [
        limits.maxComputeWorkgroupsPerDimension,
        limits.maxComputeWorkgroupsPerDimension,
        limits.maxComputeWorkgroupsPerDimension,
      ],
      maxWorkgroupSize: [
        limits.maxComputeWorkgroupSizeX,
        limits.maxComputeWorkgroupSizeY,
        limits.maxComputeWorkgroupSizeZ,
      ],
      maxWorkgroupInvocations: limits.maxComputeInvocationsPerWorkgroup,
      maxPushConstantSize: 256,
      memoryHeapSize: Math.min(limits.maxStorageBufferBindingSize || 134217728, 512 * 1024 * 1024),
      deviceName: `VMIA WebGPU Vulkan (${this.#adapterInfo?.description || 'WebGPU'})`,
    };
  }

  createBuffer(id, size) {
    const aligned = Math.max(4, (Number(size) + 3) & ~3);
    const gpu = this.#device.createBuffer({
      size: aligned,
      usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
    });
    this.#buffers.set(id, { gpu, size: aligned });
    return 0;
  }

  destroyBuffer(id) {
    const b = this.#buffers.get(id);
    if (b) { b.gpu.destroy(); this.#buffers.delete(id); }
  }

  writeBuffer(id, offset, bytes) {
    const b = this.#buffers.get(id);
    if (!b) return -22;
    this.#device.queue.writeBuffer(b.gpu, Number(offset), bytes);
    return 0;
  }

  async readBuffer(id, offset, length) {
    const b = this.#buffers.get(id);
    if (!b) return null;
    const aligned = (length + 3) & ~3;
    const stage = this.#device.createBuffer({
      size: aligned,
      usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
    });
    const enc = this.#device.createCommandEncoder();
    enc.copyBufferToBuffer(b.gpu, Number(offset), stage, 0, aligned);
    this.#device.queue.submit([enc.finish()]);
    await stage.mapAsync(GPUMapMode.READ);
    const copy = new Uint8Array(stage.getMappedRange(0, length)).slice();
    stage.unmap();
    stage.destroy();
    return copy;
  }

  copyBuffer(srcId, dstId, srcOff, dstOff, size) {
    const s = this.#buffers.get(srcId), d = this.#buffers.get(dstId);
    if (!s || !d) return -22;
    const enc = this.#device.createCommandEncoder();
    enc.copyBufferToBuffer(s.gpu, Number(srcOff), d.gpu, Number(dstOff), Number(size));
    this.#device.queue.submit([enc.finish()]);
    return 0;
  }

  createShaderWGSL(id, wgslCode) {
    const module = this.#device.createShaderModule({ code: wgslCode });
    this.#shaders.set(id, { module });
    return 0;
  }

  destroyShader(id) { this.#shaders.delete(id); }

  createComputePipeline(id, shaderId, entryPoint = 'main') {
    const sh = this.#shaders.get(shaderId);
    if (!sh) return -22;
    const pipeline = this.#device.createComputePipeline({
      layout: 'auto',
      compute: { module: sh.module, entryPoint },
    });
    this.#pipelines.set(id, { pipeline });
    return 0;
  }

  destroyPipeline(id) { this.#pipelines.delete(id); }

  dispatch(pipeId, gx, gy, gz, bindings) {
    const p = this.#pipelines.get(pipeId);
    if (!p) return -22;
    const entries = bindings.map(b => {
      const buf = this.#buffers.get(b.bufId);
      return { binding: b.binding, resource: { buffer: buf.gpu, offset: Number(b.offset), size: Number(b.range) } };
    });
    const group = this.#device.createBindGroup({
      layout: p.pipeline.getBindGroupLayout(0),
      entries,
    });
    const enc = this.#device.createCommandEncoder();
    const pass = enc.beginComputePass();
    pass.setPipeline(p.pipeline);
    pass.setBindGroup(0, group);
    pass.dispatchWorkgroups(gx, gy, gz);
    pass.end();
    this.#device.queue.submit([enc.finish()]);
    return 0;
  }

  async waitIdle() {
    await this.#device.queue.onSubmittedWorkDone();
    return 0;
  }
}
