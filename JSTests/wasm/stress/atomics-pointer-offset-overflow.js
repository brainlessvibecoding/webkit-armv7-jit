//@ requireOptions("--useWasmFaultSignalHandler=0")
import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On 32-bit, the pointer plus the offset of an atomic access wrapped around instead of being out of bounds.

let wat = `
(module
  (memory (export "memory") 1)
  (func (export "load") (param i32) (result i32) local.get 0 i32.atomic.load offset=8)
  (func (export "store") (param i32 i32) local.get 0 local.get 1 i32.atomic.store offset=8)
  (func (export "load64") (param i32) (result i64) local.get 0 i64.atomic.load offset=16)
  (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.atomic.rmw.add offset=8)
  (func (export "loadHuge") (param i32) (result i32) local.get 0 i32.atomic.load offset=0xfffffffd)
  (func (export "cmpxchg") (param i32 i32 i32) (result i32) local.get 0 local.get 1 local.get 2 i32.atomic.rmw.cmpxchg offset=8)
)
`;

let instance = await instantiate(wat, {}, { threads: true });
let { memory, load, store, load64, add, loadHuge, cmpxchg } = instance.exports;
let words = new Uint32Array(memory.buffer);
words[1] = 0x1234;
const message = "Out of bounds memory access";
for (let i = 0; i < wasmTestLoopCount; ++i) {
    assert.throws(() => load(-4), WebAssembly.RuntimeError, message);
    assert.throws(() => store(-4, 7), WebAssembly.RuntimeError, message);
    assert.throws(() => load64(-8), WebAssembly.RuntimeError, message);
    assert.throws(() => add(-4, 1), WebAssembly.RuntimeError, message);
    assert.throws(() => loadHuge(3), WebAssembly.RuntimeError, message);
    assert.throws(() => cmpxchg(-4, 0x1234, 1), WebAssembly.RuntimeError, message);
    assert.eq(words[1], 0x1234);
}
