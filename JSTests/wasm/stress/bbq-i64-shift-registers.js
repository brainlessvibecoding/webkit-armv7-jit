import { instantiate } from "../wabt-wrapper.js";
import * as assert from "../assert.js";

// On 32-bit, an i64 shift whose operands and result took all the allocatable registers between them left none for
// its scratches, and one whose result shared a register with lhs overwrote lhs before reading all of it.

let wat = `
(module
  (func (export "shifts") (param i64 i64 i64 i64) (result i64)
    (i64.xor
      (i64.shr_u (local.get 0) (local.get 1))
      (i64.shr_u (local.get 2) (i64.shr_s (local.get 3) (i64.const 43)))))
)
`;

let instance = await instantiate(wat);
for (let i = 0; i < 1000; ++i) {
    assert.eq(instance.exports.shifts(-1n, 5n, 0x123456789abcdef0n, 77n), 1570535294053327119n);
    assert.eq(instance.exports.shifts(-0x8000000000000000n, 63n, -2n, 0x1234n), -1n);
    assert.eq(instance.exports.shifts(-0x2152411035014542n, 33n, 0xffffffffn, -(1n << 50n)), 2427003016n);
}
