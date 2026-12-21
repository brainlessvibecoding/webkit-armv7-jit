import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On 32-bit, an i64 argument of the division call whose register pair shared a register with its own destination
// was moved through the scratch registers, overwriting the constant divisor held there.

let wat = `
(module
  (func (export "remU") (param i64 i32) (result i64) (local i64)
    local.get 1
    i32.const 3
    i32.mul
    local.get 0
    i64.const 9
    i64.rem_u
    local.set 2
    i64.extend_i32_u
    local.get 2
    i64.add)
  (func (export "divU") (param i64 i32) (result i64) (local i64)
    local.get 1
    i32.const 15
    i32.add
    local.get 0
    i64.const 9
    i64.div_u
    local.set 2
    i64.extend_i32_s
    local.get 2
    i64.add)
)
`;

let instance = await instantiate(wat);
for (let i = 0; i < 1000; ++i) {
    assert.eq(instance.exports.remU(0n, 1), 3n);
    assert.eq(instance.exports.remU(100n, 2), 7n);
    assert.eq(instance.exports.remU(-1n, 0), 6n);
    assert.eq(instance.exports.remU(0x123456789abcdef0n, -7), 4294967281n);
    assert.eq(instance.exports.divU(0n, 1), 16n);
    assert.eq(instance.exports.divU(100n, 2), 28n);
    assert.eq(instance.exports.divU(-1n, 0), 2049638230412172416n);
    assert.eq(instance.exports.divU(0x123456789abcdef0n, -7), 145752051940421154n);
}
