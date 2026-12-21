import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// An i64 unsigned compare against zero that can never be true, fused with br_if or if: on ARMv7,
// MacroAssembler::branch64(Below, ..., 0) returned an unset Jump, which BBQ then linked.

let wat = `
(module
  (func (export "le_u_br_if") (param i64) (result i32)
    (block (result i32)
      (i32.const 7)
      (i64.const 0)
      (local.get 0)
      (i64.le_u)
      (br_if 0)
      (drop)
      (i32.const 9)))
  (func (export "ge_u_br_if") (param i64) (result i32)
    (block (result i32)
      (i32.const 7)
      (local.get 0)
      (i64.const 0)
      (i64.ge_u)
      (br_if 0)
      (drop)
      (i32.const 9)))
  (func (export "ge_u_if") (param i64) (result i32)
    (if (result i32) (i64.ge_u (local.get 0) (i64.const 0))
      (then (i32.const 7))
      (else (i32.const 9))))
  (func (export "lt_u_if") (param i64) (result i32)
    (if (result i32) (i64.lt_u (local.get 0) (i64.const 0))
      (then (i32.const 7))
      (else (i32.const 9))))
)
`;

let instance = await instantiate(wat);
for (let value of [0n, 1n, 0xffffffffn, 0x100000000n, -1n]) {
    for (let i = 0; i < 1000; ++i) {
        assert.eq(instance.exports.le_u_br_if(value), 7);
        assert.eq(instance.exports.ge_u_br_if(value), 7);
        assert.eq(instance.exports.ge_u_if(value), 7);
        assert.eq(instance.exports.lt_u_if(value), 9);
    }
}
