import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On 32-bit, a branch with an i64 and two more values can need moves in two cycles at once, or a pair whose words
// are in different cycles. The values were mixed up.

let wat = `
(module
  (func (export "lll") (param i64 i64 i64 i64 i32) (result i64 i64 i64)
    (block (result i64 i64 i64)
      local.get 0
      local.get 4
      local.get 1
      local.get 2
      local.get 3
      br 0))
  (func (export "ill") (param i64 i32 i32 i64 i64) (result i32 i64 i64)
    (block (result i32 i64 i64)
      local.get 0
      local.get 1
      local.get 2
      local.get 3
      local.get 4
      br 0))
  (func (export "iee") (param i64 i32 i32 externref externref) (result i32 externref externref)
    (block (result i32 externref externref)
      local.get 0
      local.get 1
      local.get 2
      local.get 3
      local.get 4
      br 0))
)
`;

let instance = await instantiate(wat, {}, { reference_types: true });
const a = 0x1111111122222222n;
const b = 0x3333333344444444n;
const c = 0x5555555566666666n;
for (let i = 0; i < wasmTestLoopCount; ++i) {
    assert.eq(instance.exports.lll(1n, a, b, c, 9), [a, b, c]);
    assert.eq(instance.exports.ill(1n, 8, 7, a, b), [7, a, b]);
    assert.eq(instance.exports.iee(1n, 8, 7, "x", "y"), [7, "x", "y"]);
}
