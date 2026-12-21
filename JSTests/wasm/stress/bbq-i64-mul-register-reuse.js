import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On ARMv7, MacroAssembler::mul64() took its short sequence when the destination reused the low word of an operand
// and then read that word after writing the destination.

let wat = `
(module
  (func $h (param i32 i64 f32 f64) (result i32) (local.get 0))
  (func (export "mul") (param i64) (result i64) (local i64)
    i32.const 3
    i64.const 0
    f32.const 0
    f64.const 0
    call $h
    local.get 0
    local.get 0
    local.get 0
    i64.and
    i64.mul
    local.set 1
    drop
    local.get 1)
)
`;

let instance = await instantiate(wat);
for (let i = 0; i < 1000; ++i) {
    assert.eq(instance.exports.mul(3n), 9n);
    assert.eq(instance.exports.mul(-1n), 1n);
    assert.eq(instance.exports.mul(0x123456789abcdef0n), -6493618294075612928n);
    assert.eq(instance.exports.mul(-0x2152411035014542n), -5578355824108985084n);
}
