"""Differential fuzzer program generator for Octopus vs C.

Generates paired Octopus (`.oct`) and C (`.c`) programs exercising:
- One integer type T in {i8, u8, i16, u16, i32, u32, i64, u64} per program
- One float type F in {f32, f64} per program
- Checked integer arithmetic (+ - * / % << >> and unary -), wrapping ops (+% -% *%)
- IEEE 754 float ops (+ - * / unary -, comparisons with NaN/-0.0/Inf, casts)
- Optionals (orelse), error unions (catch), enums + match, defer, bounds-checked indexing,
  arrays of structs, and intermediate prints.
- Top-level constants: forward references, aggregates (arrays, structs, enum values) declared
  before their types, derived constants, slices of constant arrays, and local constant arrays.
- `if` / `match` / blocks used as values (only the taken branch runs, like C's `?:`), `loop` with
  `break value`, labeled `break` / `continue`, and `for i, x in xs`.
- Move-only owning resources (`OwnTok`, `OwnPair`, `OwnBox`) moved through branches, loops,
  early returns, `defer`, `errdefer` + `try`, `with`, `if let`, `orelse`, `match`, and `mem.replace`/`swap`.
- Interfaces: static calls through bounded generics, `*mut dyn` vtable calls, `@derive(Eq, Ord)`
  driving `==` / `<` and `std.sort.sort`, and an `Iterator[i64]` impl driving `for x in it`.

The C reference mirrors Octopus runtime semantics: checked helpers flush stdout and exit 101
on overflow, division by zero, MIN / -1, out-of-range shift, or out-of-bounds index.
"""

import random

TYPES = {
    "i8": ("int8_t", 8, True),
    "u8": ("uint8_t", 8, False),
    "i16": ("int16_t", 16, True),
    "u16": ("uint16_t", 16, False),
    "i32": ("int32_t", 32, True),
    "u32": ("uint32_t", 32, False),
    "i64": ("int64_t", 64, True),
    "u64": ("uint64_t", 64, False),
}
FTYPES = {
    "f32": ("float", "u32", "uint32_t", "0x7fc00000"),
    "f64": ("double", "u64", "uint64_t", "0x7ff8000000000000"),
}


class G:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.T = self.r.choice(list(TYPES))
        self.ct, self.bits, self.sgn = TYPES[self.T]
        self.F = self.r.choice(list(FTYPES))
        self.fct, self.fbit_o, self.fbit_c, self.fnan = FTYPES[self.F]
        self.F_other = "f64" if self.F == "f32" else "f32"
        self.fct_other = FTYPES[self.F_other][0]
        self.lo = -(1 << (self.bits - 1)) if self.sgn else 0
        self.hi = (1 << (self.bits - 1)) - 1 if self.sgn else (1 << self.bits) - 1
        self.fns = []      # pure integer functions (no prints)
        self.ffns = []     # pure float functions (no prints)
        self.all_fns = []  # called from main
        self.all_ffns = [] # float functions called from main
        self.pure = False
        self.uid = 0
        self.kleaves = []  # integer constant reads usable as expression leaves
        self.fkleaves = [] # float constant reads usable as expression leaves

    def lit_val(self):
        pool = [0, 1, 2, 3, 5, 7, 13, 100, self.hi, self.hi - 1, self.hi // 2]
        if self.sgn:
            pool += [-1, -2, -5, -100, self.lo, self.lo + 1]
        pool = [p for p in pool if self.lo <= p <= self.hi]
        if self.r.random() < 0.6:
            pool = [p for p in pool if -16 <= p <= 16]
        return self.r.choice(pool)

    def lit(self, v=None):
        v = self.lit_val() if v is None else v
        suf = "LL" if self.sgn else "ULL"
        if self.sgn and v == -(1 << 63):
            cv = "((int64_t)(-9223372036854775807LL - 1))"
        else:
            cv = f"(({self.ct})({v}{suf}))"
        return (f"({v} as {self.T})", cv, True)

    def wrap(self, v):
        v &= (1 << self.bits) - 1
        if self.sgn and v >= (1 << (self.bits - 1)):
            v -= 1 << self.bits
        return v

    def consts(self):
        """Top-level constants: (octopus decls, C decls). Octopus decls go before the types they use."""
        r, T, ct, F, fct = self.r, self.T, self.ct, self.F, self.fct
        kb = self.lit_val()
        px, py = self.lit_val(), self.lit_val()
        kw = self.wrap(px + kb)
        tv = [self.lit_val() for _ in range(8)]
        kb_slot = r.randrange(8)
        tv[kb_slot] = kb
        ks = (self.lit_val(), self.lit_val())
        fa, fb = self.flit(), self.flit()
        fl = [self.flit() for _ in range(4)]
        L = self.lit
        tlits = [("KB" if i == kb_slot else L(v)[0]) for i, v in enumerate(tv)]
        po = [f"const KA: {T} = KB",
              f"const KW: {T} = KP.x +% KB",
              f"const KP: Pt = Pt {{ x: {L(px)[0]}, y: {L(py)[0]} }}",
              f"const KB: {T} = {L(kb)[0]}",
              f"const KT: [8]{T} = [{', '.join(tlits)}]",
              f"const KS: Sh = Sh.Two({L(ks[0])[0]}, {L(ks[1])[0]})",
              f"const KF: FPt = FPt {{ a: {fa[0]}, b: {fb[0]} }}",
              f"const KFA: [4]{F} = [{', '.join(x[0] for x in fl)}]"]
        pc = [f"static const {ct} KA = {L(kb)[1]};",
              f"static const {ct} KW = {L(kw)[1]};",
              f"static const Pt KP = {{ {L(px)[1]}, {L(py)[1]} }};",
              f"static const {ct} KB = {L(kb)[1]};",
              f"static const {ct} KT[8] = {{ {', '.join(L(v)[1] for v in tv)} }};",
              f"static const {fct} KFA[4] = {{ {', '.join(x[1] for x in fl)} }};",
              f"static const FPt KF = {{ {fa[1]}, {fb[1]} }};"]
        # KA and KB fold at compile time, so checked arithmetic on them is checked by the compiler
        self.kleaves = [("KA", "KA", True), ("KB", "KB", True), ("KW", "KW"), ("KP.x", "KP.x"), ("KP.y", "KP.y"),
                        ("shv(KS)", f"shv_two({L(ks[0])[1]}, {L(ks[1])[1]})")]
        self.kleaves += [(f"KT[{i}]", f"KT[{i}]") for i in r.sample(range(8), 2)]
        self.fkleaves = [("KF.a", "KF.a"), ("KF.b", "KF.b")]
        self.fkleaves += [(f"KFA[{i}]", f"KFA[{i}]") for i in r.sample(range(4), 2)]
        return po, pc

    def W(self, ac, op, bc):
        return f"(({self.ct})((uint64_t)({ac}) {op} (uint64_t)({bc})))"

    def flit(self, s=None):
        if s is None:
            pool = ["0.0", "-0.0", "1.0", "-1.0", "0.5", "-0.5", "2.0", "3.25", "-7.5",
                    "0.125", "100.0", "-100.0", "1e20", "1e-20"]
            s = self.r.choice(pool)
        suf = "f" if self.F == "f32" else ""
        if s.startswith("-"):
            mag = s[1:]
            return (f"(-({mag} as {self.F}))", f"(-({self.fct})({mag}{suf}))")
        return (f"({s} as {self.F})", f"(({self.fct})({s}{suf}))")

    def fexpr(self, fvs, ivs=(), d=0):
        r, F, fct = self.r, self.F, self.fct
        if d > 3 or r.random() < 0.3:
            if fvs and r.random() < 0.75:
                return r.choice(fvs)
            return self.flit()
        k = r.randrange(13)
        a = self.fexpr(fvs, ivs, d + 1)
        b = self.fexpr(fvs, ivs, d + 1)
        if k <= 3:
            op = r.choice(["+", "-", "*", "/"])
            return (f"({a[0]} {op} {b[0]})", f"(({fct})(({a[1]}) {op} ({b[1]})))")
        if k == 4:
            return (f"(-{a[0]})", f"(({fct})(-({a[1]})))")
        if k == 5:
            op = r.choice(["<", "<=", ">", ">=", "==", "!="])
            x = self.fexpr(fvs, ivs, d + 1)
            y = self.fexpr(fvs, ivs, d + 1)
            return (f"fif_sel({a[0]} {op} {b[0]}, {x[0]}, {y[0]})",
                    f"fif_sel(({a[1]}) {op} ({b[1]}), {x[1]}, {y[1]})")
        if k == 6:
            op = r.choice(["<", ">", "==", "!="])
            dflt = self.flit()
            return (f"(fopt(({a[0]}) {op} ({b[0]}), {a[0]}) orelse {dflt[0]})",
                    f"fopt_or(({a[1]}) {op} ({b[1]}), {a[1]}, {dflt[1]})")
        if k == 7:
            return (f"(({a[0]} as {self.F_other}) as {F})",
                    f"(({fct})({self.fct_other})({a[1]}))")
        if k == 8 and ivs:
            iv = r.choice(ivs)
            return (f"({iv[0]} as {F})", f"(({fct})({iv[1]}))")
        if k == 9 and self.ffns and d < 2:
            name, n = r.choice(self.ffns)
            args = [self.fexpr(fvs, ivs, d + 2) for _ in range(n)]
            iarg = r.choice(ivs) if ivs else self.lit()
            return (f"{name}({', '.join(x[0] for x in args)}, {iarg[0]})",
                    f"{name}({', '.join(x[1] for x in args)}, {iarg[1]})")
        if k == 10:
            z = self.flit("0.0")
            if r.random() < 0.5:
                return (f"({z[0]} / {z[0]})", f"(({fct})({z[1]} / {z[1]}))")
            return (f"({a[0]} / {z[0]})", f"(({fct})({a[1]} / {z[1]}))")
        return (f"({a[0]} + {b[0]})", f"(({fct})(({a[1]}) + ({b[1]})))")

    def expr(self, vs, d=0):
        r, T, ct = self.r, self.T, self.ct
        if d > 3 or r.random() < 0.3:
            if vs and r.random() < 0.75:
                v = r.choice(vs)
                # a third element marks a folded constant, which behaves like a literal
                return (v[0], v[1], len(v) > 2 and v[2])
            return self.lit()
        k = r.randrange(20)
        a = self.expr(vs, d + 1)
        b = self.expr(vs, d + 1)
        both = a[2] and b[2]
        if k <= 2:
            op = r.choice(["+", "-", "*"])
            if both:
                return (f"({a[0]} {op}% {b[0]})", self.W(a[1], op, b[1]), True)
            fn = {"+": "chk_add", "-": "chk_sub", "*": "chk_mul"}[op]
            return (f"({a[0]} {op} {b[0]})", f"{fn}({a[1]}, {b[1]})", False)
        if k <= 4:
            op = r.choice(["+", "-", "*"])
            return (f"({a[0]} {op}% {b[0]})", self.W(a[1], op, b[1]), both)
        if k == 5:
            op = r.choice(["/", "%"])
            if both:
                return (f"({a[0]} +% {b[0]})", self.W(a[1], "+", b[1]), True)
            if b[2]:
                b = self.lit(r.choice([v for v in [1, 2, 3, 7, -1, -3] if self.lo <= v <= self.hi]))
            fn = "chk_div" if op == "/" else "chk_mod"
            return (f"({a[0]} {op} {b[0]})", f"{fn}({a[1]}, {b[1]})", False)
        if k == 6:
            op = r.choice(["<<", ">>"])
            if b[2] or a[2]:
                amt = r.randrange(0, self.bits)
                b = self.lit(amt)
                if a[2]:
                    return (
                        f"({a[0]} {op} {b[0]})",
                        f"(({ct})((uint64_t)({a[1]}) << {amt}))"
                        if op == "<<"
                        else f"(({ct})(({a[1]}) >> {amt}))",
                        True,
                    )
            fn = "chk_shl" if op == "<<" else "chk_shr"
            return (f"({a[0]} {op} {b[0]})", f"{fn}({a[1]}, {b[1]})", False)
        if k == 7:
            if not self.sgn or a[2]:
                return (f"(~{a[0]})", f"(({ct})~({a[1]}))", a[2])
            return (f"(-{a[0]})", f"chk_sub(({ct})0, {a[1]})", False)
        if k == 8:
            op = r.choice(["&", "|", "^"])
            return (f"({a[0]} {op} {b[0]})", f"(({ct})(({a[1]}) {op} ({b[1]})))", both)
        if k == 9:
            op = r.choice(["<", "<=", ">", ">=", "==", "!="])
            x = self.expr(vs, d + 1)
            y = self.expr(vs, d + 1)
            return (f"if_sel({a[0]} {op} {b[0]}, {x[0]}, {y[0]})",
                    f"if_sel(({a[1]}) {op} ({b[1]}), {x[1]}, {y[1]})", False)
        if k == 10:
            op = r.choice(["<", ">", "=="])
            dflt = self.lit()
            return (f"(opt(({a[0]}) {op} ({b[0]}), {a[0]}) orelse {dflt[0]})",
                    f"opt_or(({a[1]}) {op} ({b[1]}), {a[1]}, {dflt[1]})", False)
        if k == 11:
            dflt = self.lit()
            return (f"(ediv({a[0]}, {b[0]}) catch {dflt[0]})",
                    f"ediv_or({a[1]}, {b[1]}, {dflt[1]})", False)
        if k == 12:
            v = r.randrange(3)
            if v == 0:
                return ("shv(Sh.Nothing)", "shv_none()", False)
            if v == 1:
                return (f"shv(Sh.One({a[0]}))", f"shv_one({a[1]})", False)
            return (f"shv(Sh.Two({a[0]}, {b[0]}))", f"shv_two({a[1]}, {b[1]})", False)
        if k == 13 and self.fns and d < 2:
            name, n = r.choice(self.fns)
            args = [self.expr(vs, d + 2) for _ in range(n)]
            return (f"{name}({', '.join(x[0] for x in args)})",
                    f"{name}({', '.join(x[1] for x in args)})", False)
        if k == 14:
            return (f"(({a[0]} as u8) as {T})", f"(({ct})(uint8_t)({a[1]}))", a[2])
        if k == 15:
            fe = self.fexpr([], vs, d + 2)
            return (f"(f2i({fe[0]}) as {T})", f"(({ct})f2i({fe[1]}))", False)
        if k == 16:
            # Only the taken branch runs, so a panic in the other one must not happen
            op = r.choice(["<", "<=", ">", ">=", "==", "!="])
            x = self.expr(vs, d + 1)
            y = self.expr(vs, d + 1)
            return (f"(if {a[0]} {op} {b[0]} {{ {x[0]} }} else {{ {y[0]} }})",
                    f"((({a[1]}) {op} ({b[1]})) ? ({x[1]}) : ({y[1]}))", False)
        if k == 17:
            x = self.expr(vs, d + 1)
            y = self.expr(vs, d + 1)
            self.uid += 1
            t = f"t{self.uid}"
            key_o = f"(({a[0]}) as u64 % 3)"
            key_c = f"((uint64_t)({a[1]}) % 3)"
            return (f"(match {key_o} {{ 0 => {b[0]}, 1 => {{ let {t}: {T} = {x[0]}; {t} +% {y[0]} }}, _ => {y[0]} }})",
                    f"(({key_c} == 0) ? ({b[1]}) : ({key_c} == 1) ? {self.W(x[1], '+', y[1])} : ({y[1]}))",
                    False)
        return (f"({a[0]} +% {b[0]})", self.W(a[1], "+", b[1]), both)

    def idx(self, e, n):
        if e[2]:
            i = self.r.randrange(n)
            return (f"{i}", f"{i}")
        return (f"((({e[0]}) as u64 % {n + 1}) as usize)", f"((uint64_t)({e[1]}) % {n + 1})")

    def block(self, vs, depth, out, co, ind, top=False):
        r, T, ct = self.r, self.T, self.ct
        p = "    " * ind
        local = list(vs)
        defers = []
        muts = lambda: [v for v in local if v[0].startswith("v")]
        for _ in range(r.randrange(2, 6)):
            k = r.randrange(17)
            if k <= 1 or not muts():
                self.uid += 1
                name = f"v{self.uid}"
                e = self.expr(local)
                out.append(f"{p}var {name}: {T} = {e[0]}")
                co.append(f"{p}{ct} {name} = {e[1]};")
                local.append((name, name))
            elif k == 2:
                v = r.choice(muts())[0]
                e = self.expr(local)
                out.append(f"{p}{v} = {e[0]}")
                co.append(f"{p}{v} = {e[1]};")
            elif k == 3 and depth < 3:
                a, b = self.expr(local), self.expr(local)
                out.append(f"{p}if {a[0]} > {b[0]} {{")
                co.append(f"{p}if (({a[1]}) > ({b[1]})) {{")
                self.block(local, depth + 1, out, co, ind + 1)
                out.append(f"{p}}} else {{")
                co.append(f"{p}}} else {{")
                self.block(local, depth + 1, out, co, ind + 1)
                out.append(f"{p}}}")
                co.append(f"{p}}}")
            elif k == 4 and depth < 3:
                self.uid += 1
                it = f"ix{self.uid}"
                n = r.randrange(1, 10)
                out.append(f"{p}for {it} in 0..{n} {{")
                co.append(f"{p}for (uint64_t {it} = 0; {it} < {n}; {it}++) {{")
                self.block(local + [(f"({it} as {T})", f"(({ct}){it})")], depth + 1, out, co, ind + 1)
                out.append(f"{p}}}")
                co.append(f"{p}}}")
            elif k == 5:
                v = r.choice(muts())[0]
                io_, ic = self.idx(self.expr(local), 8)
                out.append(f"{p}arr[{io_}] = {v}")
                co.append(f"{p}arr[chk_idx({ic}, 8)] = {v};")
            elif k == 6:
                v = r.choice(muts())[0]
                io_, ic = self.idx(self.expr(local), 8)
                out.append(f"{p}{v} = {v} +% arr[{io_}]")
                co.append(f"{p}{v} = " + self.W(v, "+", f"arr[chk_idx({ic}, 8)]") + ";")
            elif k == 7:
                v = r.choice(muts())[0]
                io_, ic = self.idx(self.expr(local), 2)
                fld = r.choice(["x", "y"])
                out.append(f"{p}pts[{io_}].{fld} = pts[{io_}].{fld} ^ {v}")
                co.append(f"{p}{{ uint64_t t_ = chk_idx({ic}, 2); pts[t_].{fld} = ({ct})(pts[t_].{fld} ^ {v}); }}")
            elif k == 8:
                v = r.choice(muts())[0]
                out.append(f"{p}acc = acc *% ({31} as {T}) +% {v}")
                co.append(f"{p}acc = " + self.W(self.W("acc", "*", "31"), "+", v) + ";")
            elif k == 9 and not self.pure:
                e = self.expr(local)
                out.append(f"{p}show({e[0]})")
                co.append(f"{p}show({e[1]});")
            elif k == 10 and not self.pure:
                v = r.choice(muts())[0]
                out.append(f"{p}defer show({v})")
                defers.append(f"{p}show({v});")
            elif k == 11:
                v = r.choice(muts())[0]
                if r.random() < 0.5:
                    io_, ic = self.idx(self.expr(local), 8)
                    out.append(f"{p}{v} = {v} +% KT[{io_}]")
                    co.append(f"{p}{v} = " + self.W(v, "+", f"KT[chk_idx({ic}, 8)]") + ";")
                else:
                    lo = r.randrange(0, 9)
                    hi = r.randrange(lo, 9)
                    out.append(f"{p}{v} = {v} ^ sumk(KT[{lo}..{hi}])")
                    co.append(f"{p}{v} = ({ct})({v} ^ sumk(KT + {lo}, {hi - lo}));")
            elif k == 13:
                # a block used as a value
                self.uid += 1
                name, t = f"v{self.uid}", f"bt{self.uid}"
                e1, e2 = self.expr(local), self.expr(local)
                out.append(f"{p}var {name}: {T} = {{")
                out.append(f"{p}    let {t}: {T} = {e1[0]}")
                out.append(f"{p}    {t} +% {e2[0]}")
                out.append(f"{p}}}")
                co.append(f"{p}{ct} {name} = " + self.W(e1[1], "+", e2[1]) + ";")
                local.append((name, name))
            elif k == 14:
                # `loop` producing a value with `break value`
                self.uid += 1
                name = f"v{self.uid}"
                a, b = self.expr(local), self.expr(local)
                x, y = self.expr(local), self.expr(local)
                out.append(f"{p}var {name}: {T} = loop {{")
                out.append(f"{p}    if {a[0]} > {b[0]} {{ break {x[0]} }}")
                out.append(f"{p}    break {y[0]}")
                out.append(f"{p}}}")
                co.append(f"{p}{ct} {name} = (({a[1]}) > ({b[1]})) ? ({x[1]}) : ({y[1]});")
                local.append((name, name))
            elif k == 15 and depth < 3:
                # labeled loops: `continue outer` / `break outer` from the inner loop
                self.uid += 1
                u = self.uid
                v = r.choice(muts())[0]
                n, m = r.randrange(1, 6), r.randrange(1, 6)
                jump = r.choice(["continue", "break"])
                out.append(f"{p}lb{u}: for li{u} in 0..{n} {{")
                out.append(f"{p}    for lj{u} in 0..{m} {{")
                out.append(f"{p}        if lj{u} > li{u} {{ {jump} lb{u} }}")
                out.append(f"{p}        {v} = {v} +% (lj{u} as {T})")
                out.append(f"{p}    }}")
                out.append(f"{p}}}")
                target = f"lb{u}_next" if jump == "continue" else f"lb{u}_end"
                co.append(f"{p}for (uint64_t li{u} = 0; li{u} < {n}; li{u}++) {{")
                co.append(f"{p}    for (uint64_t lj{u} = 0; lj{u} < {m}; lj{u}++) {{")
                co.append(f"{p}        if (lj{u} > li{u}) goto {target};")
                co.append(f"{p}        {v} = " + self.W(v, "+", f"({ct})lj{u}") + ";")
                co.append(f"{p}    }}")
                co.append(f"{p}    lb{u}_next: ;")
                co.append(f"{p}}}")
                co.append(f"{p}lb{u}_end: ;")
            elif k == 16:
                # `for i, x in arr`
                self.uid += 1
                u = self.uid
                v = r.choice(muts())[0]
                out.append(f"{p}for k{u}, x{u} in arr {{ {v} = {v} +% (x{u} ^ (k{u} as {T})) }}")
                co.append(f"{p}for (uint64_t k{u} = 0; k{u} < 8; k{u}++) {{ {ct} x{u} = arr[k{u}]; "
                          f"{v} = " + self.W(v, "+", f"({ct})(x{u} ^ ({ct})k{u})") + "; }")
            else:
                v = r.choice(muts())[0]
                e = self.expr(local)
                out.append(f"{p}{v} += {e[0]}" if not e[2] else f"{p}{v} = {v} +% {e[0]}")
                co.append(f"{p}{v} = chk_add({v}, {e[1]});" if not e[2] else f"{p}{v} = " + self.W(v, "+", e[1]) + ";")
        if top:
            return defers
        co.extend(reversed(defers))
        return []

    def func(self, idx):
        T, ct = self.T, self.ct
        self.pure = self.r.random() < 0.5
        n = self.r.randrange(1, 4)
        params = [(f"p{i}", f"p{i}") for i in range(n)]
        out = [f"fn f{idx}({', '.join(p + ': ' + T for p, _ in params)}) -> {T} {{",
               f"    var acc: {T} = (17 as {T})",
               f"    var arr: [8]{T} = [1, 2, 3, 4, 5, 6, 7, 8]",
               f"    var pts: [2]Pt = [Pt {{ x: (1 as {T}), y: (2 as {T}) }}, Pt {{ x: (3 as {T}), y: (4 as {T}) }}]"]
        co = [f"static {ct} f{idx}({', '.join(ct + ' ' + p for p, _ in params)}) {{",
              f"    {ct} acc = 17;", f"    {ct} arr[8] = {{1, 2, 3, 4, 5, 6, 7, 8}};",
              "    Pt pts[2] = {{1, 2}, {3, 4}};"]
        leaves = list(self.kleaves)
        if self.r.random() < 0.4:
            lk = self.lit()
            out.append(f"    const LK: [2]{T} = [KB, {lk[0]}]")
            co.append(f"    const {ct} LK[2] = {{KB, {lk[1]}}};")
            leaves.append(("LK[1]", "LK[1]"))
        defers = self.block(params + self.r.sample(leaves, 3), 0, out, co, 1, top=True)
        out.append(f"    return acc ^ pts[1].y ^ arr[3]\n}}")
        co.append(f"    {ct} r_ = ({ct})(acc ^ pts[1].y ^ arr[3]);")
        co += list(reversed(defers))
        co.append("    return r_;\n}")
        if self.pure:
            self.fns.append((f"f{idx}", n))
        self.all_fns.append((f"f{idx}", n))
        return "\n".join(out), "\n".join(co)

    def fblock(self, fvs, ivs, depth, out, co, ind):
        r, F, fct = self.r, self.F, self.fct
        p = "    " * ind
        local = list(fvs)
        muts = lambda: [v for v in local if v[0].startswith("fv")]
        for _ in range(r.randrange(2, 5)):
            k = r.randrange(9)
            if k <= 1 or not muts():
                self.uid += 1
                name = f"fv{self.uid}"
                e = self.fexpr(local, ivs)
                out.append(f"{p}var {name}: {F} = {e[0]}")
                co.append(f"{p}{fct} {name} = {e[1]};")
                local.append((name, name))
            elif k == 2:
                v = r.choice(muts())[0]
                e = self.fexpr(local, ivs)
                out.append(f"{p}{v} = {e[0]}")
                co.append(f"{p}{v} = {e[1]};")
            elif k == 3 and depth < 2:
                op = r.choice(["<", "<=", ">", ">=", "==", "!="])
                a, b = self.fexpr(local, ivs), self.fexpr(local, ivs)
                out.append(f"{p}if {a[0]} {op} {b[0]} {{")
                co.append(f"{p}if (({a[1]}) {op} ({b[1]})) {{")
                self.fblock(local, ivs, depth + 1, out, co, ind + 1)
                out.append(f"{p}}} else {{")
                co.append(f"{p}}} else {{")
                self.fblock(local, ivs, depth + 1, out, co, ind + 1)
                out.append(f"{p}}}")
                co.append(f"{p}}}")
            elif k == 4:
                v = r.choice(muts())[0]
                i = r.randrange(4)
                out.append(f"{p}farr[{i}] = {v}")
                co.append(f"{p}farr[{i}] = {v};")
            elif k == 5:
                v = r.choice(muts())[0]
                i = r.randrange(4)
                out.append(f"{p}{v} = {v} + farr[{i}]")
                co.append(f"{p}{v} = ({fct})({v} + farr[{i}]);")
            elif k == 6:
                v = r.choice(muts())[0]
                fld = r.choice(["a", "b"])
                out.append(f"{p}fp.{fld} = -({v})")
                co.append(f"{p}fp.{fld} = ({fct})(-({v}));")
            elif k == 7 and not self.pure:
                e = self.fexpr(local, ivs)
                out.append(f"{p}fshow({e[0]})")
                co.append(f"{p}fshow({e[1]});")
            else:
                v = r.choice(muts())[0]
                out.append(f"{p}facc = facc + {v}")
                co.append(f"{p}facc = ({fct})(facc + {v});")

    def ffunc(self, idx):
        F, fct = self.F, self.fct
        self.pure = self.r.random() < 0.5
        n = self.r.randrange(1, 4)
        fparams = [(f"fp{i}", f"fp{i}") for i in range(n)]
        suf = "f" if F == "f32" else ""
        out = [f"fn ff{idx}({', '.join(p + ': ' + F for p, _ in fparams)}, iv: {self.T}) -> {F} {{",
               f"    var facc: {F} = (1.5 as {F})",
               f"    var farr: [4]{F} = [(0.0 as {F}), (-0.0 as {F}), (1.25 as {F}), (-2.5 as {F})]",
               f"    var fp: FPt = FPt {{ a: (0.5 as {F}), b: (-0.5 as {F}) }}"]
        co = [f"static {fct} ff{idx}({', '.join(fct + ' ' + p for p, _ in fparams)}, {self.ct} iv) {{",
              f"    {fct} facc = ({fct})(1.5{suf});",
              f"    {fct} farr[4] = {{({fct})(0.0{suf}), ({fct})(-0.0{suf}), ({fct})(1.25{suf}), ({fct})(-2.5{suf})}};",
              f"    FPt fp = {{({fct})(0.5{suf}), ({fct})(-0.5{suf})}};"]
        self.fblock(fparams + self.r.sample(self.fkleaves, 2), [("iv", "iv")], 0, out, co, 1)
        out.append(f"    return (facc + fp.a) - (fp.b + farr[2])\n}}")
        co.append(f"    return ({fct})(({fct})(facc + fp.a) - ({fct})(fp.b + farr[2]));\n}}")
        if self.pure:
            self.ffns.append((f"ff{idx}", n))
        self.all_ffns.append((f"ff{idx}", n))
        return "\n".join(out), "\n".join(co)

    def own_decls(self):
        """Paired Octopus and C helpers exercising move-only owning resources."""
        r = self.r
        k_branch = r.randrange(0, 4)
        k_fail = r.choice([0, 1])
        k_opt = r.choice([0, 1])
        k_enum = r.choice([0, 1])
        k_iters = r.randrange(2, 6)
        k_break_at = r.randrange(0, k_iters)
        k_cont_at = r.randrange(0, k_iters)
        k_a = r.randrange(1, 50)
        k_b = r.randrange(1, 50)
        k_c = r.randrange(1, 50)

        po = [
            "import std.mem",
            "error OwnErr { Fail }",
            "struct OwnTok {\n"
            "    st: [*]mut i64,\n"
            "    id: i64,\n"
            "    pub fn new(st: [*]mut i64, id: i64) -> OwnTok {\n"
            "        unsafe { st[0] = st[0] +% 1 }\n"
            "        return OwnTok { st: st, id: id }\n"
            "    }\n"
            "    pub fn get(self) -> i64 { return self.id }\n"
            "    pub fn add(mut self, d: i64) { self.id = self.id +% d }\n"
            "    pub fn deinit(take self) {\n"
            "        unsafe {\n"
            "            self.st[0] = self.st[0] -% 1\n"
            "            self.st[1] = (self.st[1] *% 31) +% self.id\n"
            "        }\n"
            "    }\n"
            "}",
            "struct OwnPair {\n"
            "    pub a: OwnTok,\n"
            "    pub b: OwnTok,\n"
            "    pub fn into_first(take self) -> OwnTok {\n"
            "        self.b.deinit()\n"
            "        return self.a\n"
            "    }\n"
            "    pub fn deinit(take self) {\n"
            "        self.a.deinit()\n"
            "        self.b.deinit()\n"
            "    }\n"
            "}",
            "enum OwnBox {\n"
            "    Empty\n"
            "    Full(OwnTok)\n"
            "}",
            "fn own_step(fail: bool) -> i64 ! OwnErr {\n"
            "    if fail { return OwnErr.Fail }\n"
            "    return 1\n"
            "}",
            "fn own_make_fallible(st: [*]mut i64, fail: bool, id: i64) -> OwnTok ! OwnErr {\n"
            "    var t = OwnTok.new(st, id)\n"
            "    errdefer t.deinit()\n"
            "    let _ = try own_step(fail)\n"
            "    t.add(7)\n"
            "    return t\n"
            "}",
            "fn own_maybe(st: [*]mut i64, make: bool, id: i64) -> ?OwnTok {\n"
            "    if make { return OwnTok.new(st, id) }\n"
            "    return null\n"
            "}",
            "fn own_early(st: [*]mut i64, c: i64) -> i64 {\n"
            "    var t = OwnTok.new(st, c +% 10)\n"
            "    defer t.deinit()\n"
            "    if c == 0 { return t.get() +% 1 }\n"
            "    t.add(5)\n"
            "    if c == 1 { return t.get() +% 2 }\n"
            "    return t.get() +% 3\n"
            "}",
            f"fn own_run() -> i64 {{\n"
            f"    var st: [2]i64 = [0, 0]\n"
            f"    let sp: [*]mut i64 = unsafe {{ (&mut st[0]) as [*]mut i64 }}\n"
            f"    var acc: i64 = own_early(sp, {k_branch})\n"
            f"    // Move through value-yielding if expression\n"
            f"    let chosen = if ({k_branch} & 1) == 0 {{\n"
            f"        var x = OwnTok.new(sp, {k_a})\n"
            f"        x.add(3)\n"
            f"        x\n"
            f"    }} else {{\n"
            f"        OwnTok.new(sp, {k_b})\n"
            f"    }}\n"
            f"    acc = acc +% chosen.get()\n"
            f"    chosen.deinit()\n"
            f"    // errdefer + try + catch\n"
            f"    let ftok = own_make_fallible(sp, {str(bool(k_fail)).lower()}, {k_c}) catch |_| {{ OwnTok.new(sp, {k_a} +% {k_b}) }}\n"
            f"    acc = acc +% ftok.get()\n"
            f"    ftok.deinit()\n"
            f"    // Optional if let + orelse\n"
            f"    let opt_t = own_maybe(sp, {str(bool(k_opt)).lower()}, {k_b} +% 4)\n"
            f"    let u_t = opt_t orelse OwnTok.new(sp, {k_c} +% 9)\n"
            f"    acc = acc +% u_t.get()\n"
            f"    u_t.deinit()\n"
            f"    // Enum match with owning payload\n"
            f"    let bx = if {k_enum} == 1 {{ OwnBox.Full(OwnTok.new(sp, {k_a} +% 2)) }} else {{ OwnBox.Empty }}\n"
            f"    let bval: i64 = match bx {{\n"
            f"        OwnBox.Empty => 13\n"
            f"        OwnBox.Full(t) => {{\n"
            f"            let v = t.get()\n"
            f"            t.deinit()\n"
            f"            v\n"
            f"        }}\n"
            f"    }}\n"
            f"    acc = acc +% bval\n"
            f"    // Loop with `with`, `continue`, `break`, and outer owner consumed on break\n"
            f"    for i in 0..{k_iters} {{\n"
            f"        with wt = OwnTok.new(sp, (i as i64) +% {k_a}) {{\n"
            f"            acc = acc +% wt.get()\n"
            f"            if (i as i64) == {k_cont_at} {{ continue }}\n"
            f"            if (i as i64) == {k_break_at} {{ break }}\n"
            f"        }}\n"
            f"    }}\n"
            f"    var outer_t = OwnTok.new(sp, {k_c})\n"
            f"    var step: i64 = 0\n"
            f"    let lval: i64 = loop {{\n"
            f"        outer_t.add(2)\n"
            f"        if step == {k_break_at} {{\n"
            f"            let res = outer_t.get()\n"
            f"            outer_t.deinit()\n"
            f"            break res\n"
            f"        }}\n"
            f"        step += 1\n"
            f"    }}\n"
            f"    acc = acc +% lval\n"
            f"    // Composite pair + mem.replace + mem.swap\n"
            f"    var pair = OwnPair {{ a: OwnTok.new(sp, {k_a}), b: OwnTok.new(sp, {k_b}) }}\n"
            f"    let rep = mem.replace(&mut pair.a, OwnTok.new(sp, {k_c}))\n"
            f"    acc = acc +% rep.get()\n"
            f"    rep.deinit()\n"
            f"    mem.swap(&mut pair.a, &mut pair.b)\n"
            f"    let first = pair.into_first()\n"
            f"    acc = acc +% first.get()\n"
            f"    first.deinit()\n"
            f"    return (st[0] *% 1000000) +% st[1] +% acc\n"
            f"}}",
        ]

        pc = [
            "typedef struct { int64_t *st; int64_t id; } OwnTok;\n"
            "static OwnTok own_tok_new(int64_t *st, int64_t id) { st[0] += 1; OwnTok t = { st, id }; return t; }\n"
            "static void own_tok_deinit(OwnTok t) { t.st[0] -= 1; t.st[1] = (int64_t)((uint64_t)t.st[1] * 31ULL + (uint64_t)t.id); }\n"
            "static int64_t own_early(int64_t *st, int64_t c) {\n"
            "    OwnTok t = own_tok_new(st, c + 10);\n"
            "    int64_t r;\n"
            "    if (c == 0) { r = t.id + 1; own_tok_deinit(t); return r; }\n"
            "    t.id += 5;\n"
            "    if (c == 1) { r = t.id + 2; own_tok_deinit(t); return r; }\n"
            "    r = t.id + 3; own_tok_deinit(t); return r;\n"
            "}\n"
            f"static int64_t own_run(void) {{\n"
            f"    int64_t st[2] = {{0, 0}};\n"
            f"    int64_t acc = own_early(st, {k_branch});\n"
            f"    OwnTok chosen;\n"
            f"    if (({k_branch} & 1) == 0) {{ chosen = own_tok_new(st, {k_a}); chosen.id += 3; }}\n"
            f"    else {{ chosen = own_tok_new(st, {k_b}); }}\n"
            f"    acc += chosen.id; own_tok_deinit(chosen);\n"
            f"    OwnTok ftok = own_tok_new(st, {k_c});\n"
            f"    if ({k_fail}) {{ own_tok_deinit(ftok); ftok = own_tok_new(st, {k_a} + {k_b}); }}\n"
            f"    else {{ ftok.id += 7; }}\n"
            f"    acc += ftok.id; own_tok_deinit(ftok);\n"
            f"    OwnTok u_t = {k_opt} ? own_tok_new(st, {k_b} + 4) : own_tok_new(st, {k_c} + 9);\n"
            f"    acc += u_t.id; own_tok_deinit(u_t);\n"
            f"    if ({k_enum} == 1) {{ OwnTok bt = own_tok_new(st, {k_a} + 2); acc += bt.id; own_tok_deinit(bt); }}\n"
            f"    else {{ acc += 13; }}\n"
            f"    for (int64_t i = 0; i < {k_iters}; i++) {{\n"
            f"        OwnTok wt = own_tok_new(st, i + {k_a});\n"
            f"        acc += wt.id;\n"
            f"        if (i == {k_cont_at}) {{ own_tok_deinit(wt); continue; }}\n"
            f"        if (i == {k_break_at}) {{ own_tok_deinit(wt); break; }}\n"
            f"        own_tok_deinit(wt);\n"
            f"    }}\n"
            f"    OwnTok outer_t = own_tok_new(st, {k_c});\n"
            f"    int64_t step = 0, lval = 0;\n"
            f"    for (;;) {{\n"
            f"        outer_t.id += 2;\n"
            f"        if (step == {k_break_at}) {{ lval = outer_t.id; own_tok_deinit(outer_t); break; }}\n"
            f"        step += 1;\n"
            f"    }}\n"
            f"    acc += lval;\n"
            f"    OwnTok pa = own_tok_new(st, {k_a}), pb = own_tok_new(st, {k_b});\n"
            f"    OwnTok rep = pa; pa = own_tok_new(st, {k_c});\n"
            f"    acc += rep.id; own_tok_deinit(rep);\n"
            f"    OwnTok tmp = pa; pa = pb; pb = tmp;\n"
            f"    own_tok_deinit(pb);\n"
            f"    acc += pa.id; own_tok_deinit(pa);\n"
            f"    return (int64_t)((uint64_t)st[0] * 1000000ULL + (uint64_t)st[1] + (uint64_t)acc);\n"
            f"}}",
        ]
        return po, pc

    def iface_decls(self):
        """Paired Octopus and C helpers exercising interfaces, impls, dyn dispatch and derive."""
        r = self.r
        xs = [r.randrange(-1000, 1001) for _ in range(r.randrange(3, 9))]
        keys = [(r.randrange(-3, 4), r.randrange(-50, 51)) for _ in range(r.randrange(3, 8))]
        s2_init = r.randrange(-100, 101)
        m2_init = r.randrange(-100, 101)
        st_a = r.randrange(-10, 11)
        st_b = st_a + r.randrange(0, 41)
        st_c = r.randrange(1, 6)
        n_dyn = r.randrange(1, 4)

        xs_o = ", ".join(str(x) for x in xs)
        keys_o = ", ".join(f"Key {{ a: {a}, b: {b} }}" for a, b in keys)
        dyn_targets = ["&mut s2", "&mut m2", "&mut m1"][:n_dyn]
        po = [
            "import std.sort",
            "interface Acc {\n"
            "    fn feed(mut self, x: i64)\n"
            "    fn total(self) -> i64\n"
            "}",
            "struct SumAcc { s: i64 }",
            "impl Acc for SumAcc {\n"
            "    fn feed(mut self, x: i64) { self.s = self.s +% x }\n"
            "    fn total(self) -> i64 { return self.s }\n"
            "}",
            "struct MixAcc { h: i64, n: i64 }",
            "impl Acc for MixAcc {\n"
            "    fn feed(mut self, x: i64) {\n"
            "        self.h = (self.h *% 31) +% x\n"
            "        self.n += 1\n"
            "    }\n"
            "    fn total(self) -> i64 { return self.h +% self.n }\n"
            "}",
            "fn acc_feed_all[A: Acc](a: *mut A, xs: []i64) {\n"
            "    for x in xs { a.feed(x) }\n"
            "}",
            "fn acc_dyn(accs: []*mut dyn Acc, xs: []i64) -> i64 {\n"
            "    for i, x in xs { accs[i % accs.len].feed(x) }\n"
            "    var t: i64 = 0\n"
            "    for a in accs { t = t +% a.total() }\n"
            "    return t\n"
            "}",
            "@derive(Eq, Ord)\nstruct Key { a: i64, b: i64 }",
            "struct Stepper { cur: i64, end: i64, step: i64 }",
            "impl Iterator[i64] for Stepper {\n"
            "    fn next(mut self) -> ?i64 {\n"
            "        if self.cur >= self.end { return null }\n"
            "        let v = self.cur\n"
            "        self.cur += self.step\n"
            "        return v\n"
            "    }\n"
            "}",
            f"fn key_run() -> i64 {{\n"
            f"    var ks: [{len(keys)}]Key = [{keys_o}]\n"
            f"    sort.sort(ks[..])\n"
            f"    var h: i64 = 0\n"
            f"    var marks: i64 = 0\n"
            f"    for i, k in ks {{\n"
            f"        h = (h *% 1000003) +% (k.a *% 7) +% k.b\n"
            f"        if i > 0 and ks[i - 1] < k {{ marks += 1 }}\n"
            f"        if i > 0 and ks[i - 1] == k {{ marks += 100 }}\n"
            f"    }}\n"
            f"    return h +% marks\n"
            f"}}",
            f"fn iface_run() -> i64 {{\n"
            f"    let xs: [{len(xs)}]i64 = [{xs_o}]\n"
            f"    var s1 = SumAcc {{ s: 0 }}\n"
            f"    var m1 = MixAcc {{ h: 0, n: 0 }}\n"
            f"    acc_feed_all(&mut s1, xs[..])\n"
            f"    var s2 = SumAcc {{ s: {s2_init} }}\n"
            f"    var m2 = MixAcc {{ h: {m2_init}, n: 0 }}\n"
            f"    var dt: i64 = 0\n"
            f"    {{\n"
            f"        let accs: [{n_dyn}]*mut dyn Acc = [{', '.join(dyn_targets)}]\n"
            f"        dt = acc_dyn(accs[..], xs[..])\n"
            f"    }}\n"
            f"    var it = Stepper {{ cur: {st_a}, end: {st_b}, step: {st_c} }}\n"
            f"    var st: i64 = 0\n"
            f"    for v in it {{ st = (st *% 3) +% v }}\n"
            f"    return s1.total() +% m1.total() +% s2.total() +% m2.total() +% dt +% st +% key_run()\n"
            f"}}",
        ]

        xs_c = ", ".join(f"{x}LL" for x in xs)
        keys_c = ", ".join(f"{{{a}LL, {b}LL}}" for a, b in keys)
        pc = [
            "typedef struct { int64_t a, b; } Key;\n"
            "static int key_cmp(const void *pa, const void *pb) {\n"
            "    const Key *x = (const Key *)pa, *y = (const Key *)pb;\n"
            "    if (x->a != y->a) return x->a < y->a ? -1 : 1;\n"
            "    if (x->b != y->b) return x->b < y->b ? -1 : 1;\n"
            "    return 0;\n"
            "}\n"
            f"static int64_t key_run(void) {{\n"
            f"    Key ks[{len(keys)}] = {{{keys_c}}};\n"
            f"    qsort(ks, {len(keys)}, sizeof(Key), key_cmp);\n"
            f"    uint64_t h = 0; int64_t marks = 0;\n"
            f"    for (int i = 0; i < {len(keys)}; i++) {{\n"
            f"        h = h * 1000003ULL + (uint64_t)ks[i].a * 7ULL + (uint64_t)ks[i].b;\n"
            f"        if (i > 0 && key_cmp(&ks[i - 1], &ks[i]) < 0) marks += 1;\n"
            f"        if (i > 0 && key_cmp(&ks[i - 1], &ks[i]) == 0) marks += 100;\n"
            f"    }}\n"
            f"    return (int64_t)(h + (uint64_t)marks);\n"
            f"}}\n"
            f"static int64_t iface_run(void) {{\n"
            f"    const int64_t xs[{len(xs)}] = {{{xs_c}}};\n"
            f"    uint64_t s1 = 0, s2 = (uint64_t){s2_init}LL, m1h = 0, m2h = (uint64_t){m2_init}LL;\n"
            f"    int64_t m1n = 0, m2n = 0;\n"
            f"    for (int i = 0; i < {len(xs)}; i++) s1 += (uint64_t)xs[i];\n"
            f"    for (int i = 0; i < {len(xs)}; i++) {{\n"
            f"        int t = i % {n_dyn};\n"
            f"        if (t == 0) s2 += (uint64_t)xs[i];\n"
            f"        else if (t == 1) {{ m2h = m2h * 31ULL + (uint64_t)xs[i]; m2n += 1; }}\n"
            f"        else {{ m1h = m1h * 31ULL + (uint64_t)xs[i]; m1n += 1; }}\n"
            f"    }}\n"
            f"    uint64_t m1t = m1h + (uint64_t)m1n, m2t = m2h + (uint64_t)m2n;\n"
            f"    uint64_t dt = s2 + ({n_dyn} > 1 ? m2t : 0) + ({n_dyn} > 2 ? m1t : 0);\n"
            f"    uint64_t st = 0;\n"
            f"    for (int64_t v = {st_a}; v < {st_b}; v += {st_c}) st = st * 3ULL + (uint64_t)v;\n"
            f"    return (int64_t)(s1 + m1t + s2 + m2t + dt + st + (uint64_t)key_run());\n"
            f"}}",
        ]
        return po, pc

    def sys_decls(self):
        # Exercises Step 4 features: mutable globals & static slices, tuples & destructuring,
        # bit/overflow intrinsics, @bit_cast, @memcpy/@memset, enum backing values, extern union,
        # non-capturing function literals, and program-wide error codes / anyerror match.
        g_init = self.r.randrange(-50, 50)
        g_tbl = [self.r.randrange(-100, 100) for _ in range(4)]
        u32_v = self.r.choice([0, 1, 0x80000000, 0x11223344, self.r.randrange(0, 1 << 32)])
        u16_v = self.r.choice([0, 1, 0x8000, 0xABCD, self.r.randrange(0, 1 << 16)])
        u8_v = self.r.choice([0, 1, 0x80, 0xFF, self.r.randrange(0, 256)])
        u64_v = self.r.choice([0, 1, 0x8000000000000000, 0x0102030405060708,
                               self.r.randrange(0, 1 << 64)])
        oa = self.r.choice([-9223372036854775808, -1, 0, 1, 9223372036854775807,
                            self.r.randrange(-100000, 100000)])
        ob = self.r.choice([-9223372036854775808, -1, 0, 1, 2, 9223372036854775807,
                            self.r.randrange(-100000, 100000)])
        ua = self.r.choice([0, 1, 2, 0xFFFFFFFFFFFFFFFF, self.r.randrange(0, 1 << 64)])
        ub = self.r.choice([0, 1, 2, 0xFFFFFFFFFFFFFFFF, self.r.randrange(0, 1 << 64)])
        fval = self.r.choice([0.0, -0.0, 1.0, -2.5, 3.125, 1024.5])
        err_k = self.r.randrange(0, 5)
        fn_add = self.r.randrange(1, 30)

        def o_i64(v):
            if v == -9223372036854775808:
                return "(-9223372036854775807 - 1)"
            return str(v)

        def c_i64(v):
            if v == -9223372036854775808:
                return "INT64_MIN"
            return f"{v}LL"

        tbl_o = ", ".join(str(x) for x in g_tbl)
        tbl_c = ", ".join(f"{x}LL" for x in g_tbl)

        po = [
            f"const SYS_TBL: [4]i64 = [{tbl_o}]",
            f"var sys_acc: i64 = {g_init}",
            "var sys_buf: [4]i64 = [1, 2, 3, 4]",
            "enum SysTag: i16 { Lo = -5, Mid = 0, Hi = 300 }",
            "extern union SysBits { f: f64, u: u64, b: [8]u8 }",
            "error SysE1 { Alpha, Beta }",
            "error SysE2 { Gamma, Delta }",
            "fn sys_tbl_slice() -> []i64 { return SYS_TBL }",
            "fn sys_tup(a: i64, b: i64) -> (i64, i64, bool) { return (a +% b, a -% b, a < b) }",
            "fn sys_apply(f: fn(i64) -> i64, x: i64) -> i64 { return f(x) }",
            "fn sys_may_fail(k: i32) -> !i64 {\n"
            "    if k == 0 { return SysE1.Alpha }\n"
            "    if k == 1 { return SysE1.Beta }\n"
            "    if k == 2 { return SysE2.Gamma }\n"
            "    if k == 3 { return SysE2.Delta }\n"
            "    return 77\n"
            "}",
            f"fn sys_run() -> i64 {{\n"
            f"    let sl = sys_tbl_slice()\n"
            f"    sys_acc = sys_acc +% sl[0] +% sl[3]\n"
            f"    @memset(&mut sys_buf, sl[1])\n"
            f"    @memcpy(sys_buf[0..2], sl[2..4])\n"
            f"    let (ta, tb, tc) = sys_tup(sys_acc, sys_buf[0] +% sys_buf[3])\n"
            f"    let t_mix: i64 = ta +% tb +% (if tc {{ 1 }} else {{ 0 }})\n"
            f"    let x32: u32 = {u32_v}\n"
            f"    let x16: u16 = {u16_v}\n"
            f"    let x8: u8 = {u8_v}\n"
            f"    let x64: u64 = {u64_v}\n"
            f"    let bits_h: u64 = ((@popcount(x32) as u64) +% ((@clz(x32) as u64) *% 3) +% ((@ctz(x32) as u64) *% 7)\n"
            f"        +% ((@clz(x16) as u64) *% 11) +% ((@ctz(x16) as u64) *% 13)\n"
            f"        +% ((@clz(x8) as u64) *% 17) +% ((@ctz(x8) as u64) *% 19)\n"
            f"        +% ((@popcount(x64) as u64) *% 23) +% ((@clz(x64) as u64) *% 29) +% ((@ctz(x64) as u64) *% 31)\n"
            f"        +% (@bswap(x32) as u64) +% (@bswap(x16) as u64) +% @bswap(x64))\n"
            f"    let oa: i64 = {o_i64(oa)}\n"
            f"    let ob: i64 = {o_i64(ob)}\n"
            f"    let (sa, o1) = @add_overflow(oa, ob)\n"
            f"    let (sb, o2) = @sub_overflow(oa, ob)\n"
            f"    let (sc, o3) = @mul_overflow(oa, ob)\n"
            f"    let ua: u64 = {ua}\n"
            f"    let ub: u64 = {ub}\n"
            f"    let (usa, uo1) = @add_overflow(ua, ub)\n"
            f"    let (usb, uo2) = @sub_overflow(ua, ub)\n"
            f"    let (usc, uo3) = @mul_overflow(ua, ub)\n"
            f"    let ovf_h: u64 = ((sa as u64) +% (sb as u64) +% (sc as u64) +% usa +% usb +% usc\n"
            f"        +% (if o1 {{ 1 }} else {{ 0 }}) +% (if o2 {{ 2 }} else {{ 0 }}) +% (if o3 {{ 4 }} else {{ 0 }})\n"
            f"        +% (if uo1 {{ 8 }} else {{ 0 }}) +% (if uo2 {{ 16 }} else {{ 0 }}) +% (if uo3 {{ 32 }} else {{ 0 }}))\n"
            f"    var ubits = SysBits {{ f: {fval} }}\n"
            f"    let fb: u64 = @bit_cast(u64, {fval} as f64)\n"
            f"    let uu: u64 = unsafe {{ ubits.u }}\n"
            f"    let ub7: u64 = unsafe {{ ubits.b[7] as u64 }}\n"
            f"    let tag_h: i64 = (SysTag.Lo as i64) +% (SysTag.Mid as i64) +% (SysTag.Hi as i64)\n"
            f"    let fn_h: i64 = sys_apply(fn(z: i64) -> i64 {{ return (z *% 3) +% {fn_add} }}, t_mix)\n"
            f"    let err_h: i64 = sys_may_fail({err_k}) catch |e| match e {{\n"
            f"        SysE1.Alpha => 100 +% (@error_name(e).len as i64),\n"
            f"        SysE2.Gamma => 200 +% (@error_name(e).len as i64),\n"
            f"        _ => 300 +% (@error_name(e).len as i64),\n"
            f"    }}\n"
            f"    return (bits_h +% ovf_h +% fb +% uu +% ub7) as i64 +% t_mix +% tag_h +% fn_h +% err_h\n"
            f"}}",
        ]

        pc = [
            f"static const int64_t SYS_TBL[4] = {{{tbl_c}}};\n"
            f"static int64_t sys_acc = {g_init}LL;\n"
            "static int64_t sys_buf[4] = {1, 2, 3, 4};\n"
            "static uint64_t c_pop64(uint64_t x) { return (uint64_t)__builtin_popcountll(x); }\n"
            "static uint64_t c_clz_w(uint64_t x, int w) { if (!x) return (uint64_t)w; return (uint64_t)(__builtin_clzll(x) - (64 - w)); }\n"
            "static uint64_t c_ctz_w(uint64_t x, int w) { if (!x) return (uint64_t)w; return (uint64_t)__builtin_ctzll(x); }\n"
            f"static int64_t sys_run(void) {{\n"
            f"    sys_acc = (int64_t)((uint64_t)sys_acc + (uint64_t)SYS_TBL[0] + (uint64_t)SYS_TBL[3]);\n"
            f"    for (int i = 0; i < 4; i++) sys_buf[i] = SYS_TBL[1];\n"
            f"    sys_buf[0] = SYS_TBL[2]; sys_buf[1] = SYS_TBL[3];\n"
            f"    uint64_t bval = (uint64_t)sys_buf[0] + (uint64_t)sys_buf[3];\n"
            f"    uint64_t ta = (uint64_t)sys_acc + bval;\n"
            f"    uint64_t tb = (uint64_t)sys_acc - bval;\n"
            f"    int tc = sys_acc < (int64_t)bval;\n"
            f"    int64_t t_mix = (int64_t)(ta + tb + (uint64_t)(tc ? 1 : 0));\n"
            f"    uint32_t x32 = {u32_v}u; uint16_t x16 = {u16_v}u; uint8_t x8 = {u8_v}u; uint64_t x64 = {u64_v}ULL;\n"
            f"    uint64_t bits_h = c_pop64(x32) + c_clz_w(x32, 32) * 3ULL + c_ctz_w(x32, 32) * 7ULL\n"
            f"        + c_clz_w(x16, 16) * 11ULL + c_ctz_w(x16, 16) * 13ULL\n"
            f"        + c_clz_w(x8, 8) * 17ULL + c_ctz_w(x8, 8) * 19ULL\n"
            f"        + c_pop64(x64) * 23ULL + c_clz_w(x64, 64) * 29ULL + c_ctz_w(x64, 64) * 31ULL\n"
            f"        + (uint64_t)__builtin_bswap32(x32) + (uint64_t)__builtin_bswap16(x16) + __builtin_bswap64(x64);\n"
            f"    int64_t oa = {c_i64(oa)}, ob = {c_i64(ob)}, sa = 0, sb = 0, sc = 0;\n"
            f"    int o1 = __builtin_add_overflow(oa, ob, &sa);\n"
            f"    int o2 = __builtin_sub_overflow(oa, ob, &sb);\n"
            f"    int o3 = __builtin_mul_overflow(oa, ob, &sc);\n"
            f"    uint64_t ua = {ua}ULL, ub = {ub}ULL, usa = 0, usb = 0, usc = 0;\n"
            f"    int uo1 = __builtin_add_overflow(ua, ub, &usa);\n"
            f"    int uo2 = __builtin_sub_overflow(ua, ub, &usb);\n"
            f"    int uo3 = __builtin_mul_overflow(ua, ub, &usc);\n"
            f"    uint64_t ovf_h = (uint64_t)sa + (uint64_t)sb + (uint64_t)sc + usa + usb + usc\n"
            f"        + (o1 ? 1ULL : 0ULL) + (o2 ? 2ULL : 0ULL) + (o3 ? 4ULL : 0ULL)\n"
            f"        + (uo1 ? 8ULL : 0ULL) + (uo2 ? 16ULL : 0ULL) + (uo3 ? 32ULL : 0ULL);\n"
            f"    union {{ double f; uint64_t u; uint8_t b[8]; }} ubits; ubits.f = {fval};\n"
            f"    uint64_t fb = ubits.u, uu = ubits.u, ub7 = ubits.b[7];\n"
            f"    int64_t tag_h = -5LL + 0LL + 300LL;\n"
            f"    int64_t fn_h = (int64_t)((uint64_t)t_mix * 3ULL + {fn_add}ULL);\n"
            f"    int64_t err_h = ({err_k} == 0 ? 105LL : ({err_k} == 1 ? 304LL : ({err_k} == 2 ? 205LL : ({err_k} == 3 ? 305LL : 77LL))));\n"
            f"    return (int64_t)(bits_h + ovf_h + fb + uu + ub7 + (uint64_t)t_mix + (uint64_t)tag_h + (uint64_t)fn_h + (uint64_t)err_h);\n"
            f"}}",
        ]
        return po, pc

    def program(self):
        T, ct, bits = self.T, self.ct, self.bits
        F, fct = self.F, self.fct
        suf = "f" if F == "f32" else ""
        pr_o = "io.println_u64(x as u64)" if T == "u64" else "io.println_i64(x as i64)"
        pr_c = 'printf("%llu\\n", (unsigned long long)x);' if T == "u64" else 'printf("%lld\\n", (long long)x);'
        mn = "INT64_MIN" if bits == 64 else f"INT{bits}_MIN"
        kpo, kpc = self.consts()
        opo, opc = self.own_decls()
        ipo, ipc = self.iface_decls()
        spo, spc = self.sys_decls()
        po = ["import std.io", opo[0], ipo[0]] + kpo + opo[1:] + ipo[1:] + spo + [
              f"struct Pt {{ x: {T}, y: {T} }}",
              f"struct FPt {{ a: {F}, b: {F} }}",
              "error E { Zero }",
              f"enum Sh {{\n    Nothing\n    One({T})\n    Two({T}, {T})\n}}",
              f"fn g_sel[X](c: bool, a: X, b: X) -> X {{ if c {{ return a }} return b }}",
              f"fn g_add_k[X, K: usize](x: X) -> X {{ return x +% (K as X) }}",
              f"struct GPair[X] {{\n    a: X,\n    b: X,\n    pub fn make(a: X, b: X) -> GPair[X] {{ return GPair[X] {{ a: a, b: b }} }}\n    pub fn mix[Y](self, k: Y) -> X {{ return g_sel(k > (0 as Y), self.a, self.b) }}\n}}",
              f"fn if_sel(c: bool, a: {T}, b: {T}) -> {T} {{ return g_sel(c, a, b) }}",
              f"fn fif_sel(c: bool, a: {F}, b: {F}) -> {F} {{ return g_sel[{F}](c, a, b) }}",
              f"fn opt(c: bool, x: {T}) -> ?{T} {{ if c {{ return x }} return null }}",
              f"fn fopt(c: bool, x: {F}) -> ?{F} {{ if c {{ return x }} return null }}",
              f"fn ediv(a: {T}, b: {T}) -> {T} ! E {{\n    if b == (0 as {T}) {{ return E.Zero }}\n    return a / b\n}}",
              f"fn shv(s: Sh) -> {T} {{\n    match s {{\n        Sh.Nothing => return (7 as {T})\n        Sh.One(a) => return a\n        Sh.Two(a, b) => return a +% b\n    }}\n}}",
              f"fn f2i(x: {F}) -> i32 {{\n    if x > (-100000.0 as {F}) and x < (100000.0 as {F}) {{ return x as i32 }}\n    return 0\n}}",
              f"fn show(x: {T}) {{ {pr_o} }}",
              f"fn fbits(x: {F}) -> u64 {{\n    if x != x {{ return {self.fnan} }}\n    let v: {F} = x\n    unsafe {{\n        let p: *{self.fbit_o} = (&v as *{F}) as *{self.fbit_o}\n        return p.* as u64\n    }}\n}}",
              f"fn fshow(x: {F}) {{ io.println_u64(fbits(x)) }}",
              f"fn sumk(xs: []{T}) -> {T} {{\n    var t: {T} = (0 as {T})\n    for x in xs {{ t = t +% x }}\n    return t\n}}"]
        sgn_checks = (f"if (b == -1) {{ if (a == {mn}) die(); return ({ct})0 - a; }}" if self.sgn else "")
        mod_checks = ("if (b == -1) return 0;" if self.sgn else "")
        pc = ["#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>",
              f"typedef struct {{ {ct} x, y; }} Pt;",
              f"typedef struct {{ {fct} a, b; }} FPt;",
              "static void die(void) { fflush(stdout); exit(101); }",
              f"static {ct} chk_add({ct} a, {ct} b) {{ {ct} r; if (__builtin_add_overflow(a, b, &r)) die(); return r; }}",
              f"static {ct} chk_sub({ct} a, {ct} b) {{ {ct} r; if (__builtin_sub_overflow(a, b, &r)) die(); return r; }}",
              f"static {ct} chk_mul({ct} a, {ct} b) {{ {ct} r; if (__builtin_mul_overflow(a, b, &r)) die(); return r; }}",
              f"static {ct} chk_div({ct} a, {ct} b) {{ if (b == 0) die(); {sgn_checks} return ({ct})(a / b); }}",
              f"static {ct} chk_mod({ct} a, {ct} b) {{ if (b == 0) die(); {mod_checks} return ({ct})(a % b); }}",
              f"static {ct} chk_shl({ct} a, {ct} b) {{ if ((uint64_t)(int64_t)b >= {bits}u) die(); return ({ct})((uint64_t)a << b); }}",
              f"static {ct} chk_shr({ct} a, {ct} b) {{ if ((uint64_t)(int64_t)b >= {bits}u) die(); return ({ct})(a >> b); }}",
              "static uint64_t chk_idx(uint64_t i, uint64_t n) { if (i >= n) die(); return i; }",
              f"static {ct} if_sel(int c, {ct} a, {ct} b) {{ return c ? a : b; }}",
              f"static {fct} fif_sel(int c, {fct} a, {fct} b) {{ return c ? a : b; }}",
              f"static {ct} opt_or(int c, {ct} x, {ct} d) {{ return c ? x : d; }}",
              f"static {fct} fopt_or(int c, {fct} x, {fct} d) {{ return c ? x : d; }}",
              f"static {ct} ediv_or({ct} a, {ct} b, {ct} d) {{ if (b == 0) return d; return chk_div(a, b); }}",
              f"static {ct} shv_none(void) {{ return 7; }}",
              f"static {ct} shv_one({ct} a) {{ return a; }}",
              f"static {ct} shv_two({ct} a, {ct} b) {{ return ({ct})((uint64_t)a + (uint64_t)b); }}",
              f"static int32_t f2i({fct} x) {{ if (x > ({fct})(-100000.0{suf}) && x < ({fct})(100000.0{suf})) return (int32_t)x; return 0; }}",
              f"static void show({ct} x) {{ {pr_c} }}",
              f"static uint64_t fbits({fct} x) {{ if (x != x) return {self.fnan}ULL; {self.fbit_c} b = 0; memcpy(&b, &x, sizeof(b)); return (uint64_t)b; }}",
              f"static void fshow({fct} x) {{ printf(\"%llu\\n\", (unsigned long long)fbits(x)); }}",
              f"static {ct} sumk(const {ct} *xs, size_t n) {{ {ct} t = 0; for (size_t i = 0; i < n; i++) t = ({ct})((uint64_t)t + (uint64_t)xs[i]); return t; }}"]
        pc[3:3] = kpc + opc + ipc + spc
        if not self.sgn:
            pc = [l.replace("(uint64_t)(int64_t)b", "(uint64_t)b") for l in pc]
        for i in range(self.r.randrange(2, 4)):
            o, c = self.ffunc(i)
            po.append(o)
            pc.append(c)
        for i in range(self.r.randrange(2, 5)):
            o, c = self.func(i)
            po.append(o)
            pc.append(c)
        mo = ["fn main() -> i32 {", "    show(sumk(KT))", "    show(KA ^ KW)", "    fshow(KF.a + KFA[3])"]
        mc = ["int main(void) {", "    show(sumk(KT, 8));", f"    show(({ct})(KA ^ KW));",
              f"    fshow(({fct})(KF.a + KFA[3]));"]
        for _ in range(4):
            name, n = self.r.choice(self.all_ffns)
            fargs = [self.flit() for _ in range(n)]
            iarg = self.lit()
            mo.append(f"    fshow({name}({', '.join(a[0] for a in fargs)}, {iarg[0]}))")
            mc.append(f"    fshow({name}({', '.join(a[1] for a in fargs)}, {iarg[1]}));")
        for _ in range(6):
            name, n = self.r.choice(self.all_fns)
            args = [self.lit() for _ in range(n)]
            mo.append(f"    show({name}({', '.join(a[0] for a in args)}))")
            mc.append(f"    show({name}({', '.join(a[1] for a in args)}));")
        # Exercise generic structs, generic methods, and const-generic fns at multiple widths
        ga, gb = self.lit(), self.lit()
        gk = self.r.randrange(1, 17)
        gsel = self.r.choice([-3, 0, 5])
        mo.append(f"    let gp = GPair[{T}].make({ga[0]}, {gb[0]})")
        mo.append(f"    show(g_add_k[{T}, {gk}](gp.mix[i32]({gsel})))")
        mc.append(f"    show(({ct})((uint64_t)({ga[1] if gsel > 0 else gb[1]}) + {gk}u));")
        gw_a = self.r.randrange(0, 200)
        gw_b = self.r.randrange(0, 200)
        mo.append(f"    let gp8 = GPair[u8].make({gw_a} as u8, {gw_b} as u8)")
        mo.append(f"    io.println_u64(g_add_k[u8, {gk}](gp8.mix[i64]({gsel})) as u64)")
        exp_u8 = ((gw_a if gsel > 0 else gw_b) + gk) & 0xFF
        mc.append(f"    printf(\"%llu\\n\", (unsigned long long){exp_u8}u);")
        mo.append("    io.println_i64(own_run())")
        mc.append("    printf(\"%lld\\n\", (long long)own_run());")
        mo.append("    io.println_i64(iface_run())")
        mc.append("    printf(\"%lld\\n\", (long long)iface_run());")
        mo.append("    io.println_i64(sys_run())")
        mc.append("    printf(\"%lld\\n\", (long long)sys_run());")
        mo.append("    return 0\n}")
        mc.append("    return 0;\n}")
        po.append("\n".join(mo))
        pc.append("\n".join(mc))
        return "\n\n".join(po) + "\n", "\n\n".join(pc) + "\n"
