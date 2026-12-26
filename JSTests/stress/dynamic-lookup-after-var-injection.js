// Lookups by name after an eval declared a variable, from all tiers.
function check(a, b) { if (a !== b) throw new Error("got " + a + " instead of " + b); }
var g1 = "global"; let l1 = "global lexical";
function f(code) { var a = "outer"; return (function () { var b = "b"; eval(code); return function () { return [typeof a === "undefined" ? "none" : a, b, g1, l1, typeof nowhere, typeof late]; }; })(); }
for (let i = 0; i < 3000; i++) {
    check(f("")().join(), "outer,b,global,global lexical,undefined,undefined");
    check(f("var a = 'injected'")().join(), "injected,b,global,global lexical,undefined,undefined");
    check(f("var g1 = 'shadow'; var l1 = 'shadow2'")().join(), "outer,b,shadow,shadow2,undefined,undefined");
    check(f("function late() {}")().join(), "outer,b,global,global lexical,undefined,function");
}
function del() { eval("var d = 1"); return [() => typeof d, () => delete d, () => { d = 5; return d; }]; }
for (let i = 0; i < 3000; i++) { let [t, x, s] = del(); check(t(), "number"); check(x(), true); check(t(), "undefined"); }
function tdz() { eval("var q = 1"); let r; let get = () => { try { return late; } catch (e) { return e.name; } }; r = get(); let late = 3; return r + get(); }
for (let i = 0; i < 3000; i++) check(tdz(), "ReferenceError3");
function w(o) { eval("var z = 1"); with (o) { return (() => p + z)(); } }
var p = 10; for (let i = 0; i < 3000; i++) { check(w({ p: 1 }), 2); check(w({}), 11); check(w({ p: 1, z: 5, [Symbol.unscopables]: { p: true } }), 15); }
function putvar() { var n = 0; eval("var m = 0"); let inc = () => { n++; m += 2; undeclaredGlobal = n; }; for (let i = 0; i < 5; i++) inc(); return n * 100 + m; }
for (let i = 0; i < 3000; i++) { check(putvar(), 510); check(undeclaredGlobal, 5); }
function args() { eval("var h = 1"); return (() => arguments[0] + h)(); } for (let i = 0; i < 3000; i++) check(args(4), 5);
function closureConst() { const c = 1; eval("var v = 2"); try { (() => { c = 2; })(); } catch (e) { return e.name + c + v; } } for (let i = 0; i < 3000; i++) check(closureConst(), "TypeError12");
