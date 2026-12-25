// SPDX-License-Identifier: GPL-3.0-or-later
// AudioWorklet consumer reading stereo float32 PCM from a fixed SharedArrayBuffer ring.

const HEADER_INT32_COUNT = 4; // [0]=writeFrames, [1]=readFrames, [2]=underruns, [3]=capacityFrames

class Eka2l1AudioProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const sab = options?.processorOptions?.sab;
    if (!sab) {
      throw new Error("Missing SharedArrayBuffer for EKA2L1 AudioWorklet");
    }
    this.ctrl = new Int32Array(sab, 0, HEADER_INT32_COUNT);
    this.capacity = Atomics.load(this.ctrl, 3);
    this.samples = new Float32Array(sab, HEADER_INT32_COUNT * 4, this.capacity * 2);
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) {
      return true;
    }
    const left = out[0];
    const right = out.length > 1 ? out[1] : null;
    const frames = left.length;

    const writePos = Atomics.load(this.ctrl, 0);
    const readPos = Atomics.load(this.ctrl, 1);
    const avail = (writePos - readPos) >>> 0;
    const toRead = Math.min(frames, avail);
    const mask = this.capacity - 1;

    for (let i = 0; i < toRead; i++) {
      const idx = ((readPos + i) & mask) * 2;
      const l = this.samples[idx];
      const r = this.samples[idx + 1];
      left[i] = l;
      if (right) {
        right[i] = r;
      }
    }

    if (toRead < frames) {
      for (let i = toRead; i < frames; i++) {
        left[i] = 0;
        if (right) {
          right[i] = 0;
        }
      }
      if (toRead > 0) {
        Atomics.add(this.ctrl, 2, 1);
      }
    }

    if (toRead > 0) {
      Atomics.store(this.ctrl, 1, (readPos + toRead) | 0);
    }
    return true;
  }
}

registerProcessor("eka2l1-audio-processor", Eka2l1AudioProcessor);
