import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On 32-bit, the register pair of an i64 select's result could share a register with the pair of each operand.

let wat = `
(module
  (memory 1)
  (func (export "selectLoad") (param i64 i32) (result i64)
    (select (local.get 0) (i64.load8_u (i32.const 0)) (local.get 1)))
)
`;

let instance = await instantiate(wat);
for (let i = 0; i < 1000; ++i) {
    assert.eq(instance.exports.selectLoad(-1n, 0), 0n);
    assert.eq(instance.exports.selectLoad(0x123456789abcdef0n, 0), 0n);
    assert.eq(instance.exports.selectLoad(-1n, 1), -1n);
    assert.eq(instance.exports.selectLoad(0x123456789abcdef0n, 7), 0x123456789abcdef0n);
}
