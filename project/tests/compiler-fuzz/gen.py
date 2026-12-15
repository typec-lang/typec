#!/usr/bin/env python3
"""Generate one Type-C program for the compiler fuzz run.

    gen.py SEED [SIZE]      print the program for SEED to stdout

The same SEED and SIZE always give the same program. SIZE (default 12) sets how many
statements `main` gets, how deep expressions and nested types go (generic nesting up to 50)
and how many helper functions and classes appear. One seed in four turns on broken mode:
a few sites are written wrong on purpose (unknown field, valueless `do`, wrong type, missing
type arguments...), so the checker's refusal path is exercised as well.

ROUND=1 in the environment turns the second round of shapes off (processes, channels,
`when`, coroutines, strings, permissions, operators, line breaks, spreads and rests) and
gives the first round's program for the seed again. The second round draws from its own
random stream, so it never changes what the first round would have drawn.
"""
import os
import random
import re
import sys

# ---- types -----------------------------------------------------------------------------
# A type is a tuple: ('int',) ('uint',) ('f64',) ('bool',) ('string',) ('color',) ('shade',)
# ('num',) ('box', T) ('cell', T) ('opt', T) ('arr', T) ('pair', A, B) ('var', T)
# ('fn', P, R) ('cls', k) ('tv', 'T') — a type parameter inside a generic body.

INT, UINT, F64, BOOL, STR = ('int',), ('uint',), ('f64',), ('bool',), ('string',)
COLOR, SHADE, NUM = ('color',), ('shade',), ('num',)
SCALARS = [INT, UINT, F64, BOOL, STR]
BASES = SCALARS + [COLOR, SHADE, NUM]


def opt(t):
    return t if t[0] == 'opt' else ('opt', t)


def has(t, kinds):
    if t[0] in kinds:
        return True
    return any(isinstance(c, tuple) and has(c, kinds) for c in t[1:])


PRELUDE = """\
type Box<T> = struct { v: T }
type Pair<A, B> = struct { a: A, b: B }
type Opt<T> = variant { Some(value: T), None() }
type Color = "red" | "green" | "blue"
type Shade = enum { Dark, Light }
type Cell<T> = class {
    let v: T
    fn init(v: T) { this.v = v }
    fn get() -> T = this.v
    fn put(v: T) -> Self {
        this.v = v
        return this
    }
    fn map<U>(f: fn(x: T) -> U) -> Cell<U> = new Cell<U>(f(this.v))
}
type Num = class {
    let n: int
    fn init(n: int) { this.n = n }
    fn +(o: Num) -> Num = new Num(this.n + o.n)
    fn -() -> Num = new Num(0 - this.n)
}
fn idf<T>(x: T) -> T = x
fn mkBox<T>(v: T) -> Box<T> = {v: v}
fn unbox<T>(b: Box<T>) -> T = b.v
fn mkPair<A, B>(a: A, b: B) -> Pair<A, B> = {a: a, b: b}
fn first<T>(xs: T[]) -> T = xs[0u]
fn two<T>(a: T, b: T) -> T[] = [a, b]
fn some<T>(x: T) -> Opt<T> = Opt.Some(x)
fn orElse<T>(o: Opt<T>, d: T) -> T = match o {
    Opt.Some(value) => value,
    Opt.None() => d
}
fn apply<A, R>(f: fn(x: A) -> R, a: A) -> R = f(a)
fn addc<T || (T + T) -> T>(a: T, b: T) -> T = a + b
fn mx<T: int | f64>(a: T, b: T) -> T = if a > b => a else b
fn note(n: int) -> int = n
"""

# ---- second round ----------------------------------------------------------------------
VEC = ('vec',)
SCAL = (INT, UINT, F64, BOOL, STR, SHADE, COLOR)

IMPORTS2 = 'from std.concurrent.primitives import ChannelStatus, ProcessStatus, exitOf'

PRELUDE2 = """\
type Vec = class {
    let x: int
    let y: int
    fn init(x: int, y: int) {
        this.x = x
        this.y = y
    }
    fn +(o: Vec) -> Vec = new Vec(this.x + o.x, this.y + o.y)
    fn -(o: Vec) -> Vec = new Vec(this.x - o.x, this.y - o.y)
    fn -() -> Vec = new Vec(0 - this.x, 0 - this.y)
    fn *(k: int) -> Vec = new Vec(this.x * k, this.y * k)
    fn [](i: uint) -> int = if i == 0u => this.x else this.y
    fn []=(i: uint, v: int) -> void {
        if i == 0u { this.x = v } else { this.y = v }
    }
    fn [-](i: uint) -> int = if i == 1u => this.y else this.x
    fn ()(k: int) -> int = this.x * k + this.y
    fn ++() -> Vec = new Vec(this.x + 1, this.y + 1)
    fn <(o: Vec) -> bool = this.x < o.x
    fn #() -> string = "(" + this.x + ", " + this.y + ")"
}
type Indexed = interface { pure fn [](i: uint) -> int }
type Callable = interface { pure fn ()(k: int) -> int }
type IxCall = Indexed & Callable
type Shown = interface { pure fn #() -> string  pure fn +(o: Vec) -> Vec }
local type KN = struct { k: Color, n: int }
type RedKN = KN & { @k: "red", z: int }
type IBox = struct { v: int }
type BoxW = IBox & { w: string }
type Hold<T> = class {
    let item: T
    fn init(item: T) { this.item = item }
    fn get() -> T = this.item
}
fn useIx<T: IxCall>(x: T) -> int = x[0u] + x(1)
fn bump(mut b: Box<int>, n: int) -> int {
    b.v = b.v + n
    return b.v
}
fn peek(b: const Box<int>) -> int = b.v
"""

# Message types an ordinary send copies (spec 3.10.3), and types only a builder can send.
LIGHT = [INT, UINT, F64, BOOL, STR, SHADE, COLOR, ('box', INT), ('pair', INT, STR),
         ('var', INT), ('opt', INT), ('opt', STR), ('box', ('opt', INT)), ('pair', F64, SHADE)]
HEAVY = [('arr', INT), ('arr', STR), ('box', ('arr', INT)), ('cell', INT), ('cell', STR),
         ('pair', ('box', INT), INT), ('arr', ('box', INT)), NUM, VEC, ('opt', ('arr', INT))]


def is_scalar(t):
    return t in SCAL or (t[0] == 'opt' and t[1] in SCAL)


def is_light(t):
    if is_scalar(t):
        return True
    if t[0] in ('box', 'var'):
        return is_scalar(t[1])
    if t[0] == 'pair':
        return is_scalar(t[1]) and is_scalar(t[2])
    if t[0] == 'opt' and t[1][0] in ('box', 'var', 'pair'):
        return is_light(t[1])
    return False


class Gen:
    def __init__(self, seed, size):
        self.r = random.Random(seed)
        self.size = max(1, size)
        self.n = 0
        self.decls = []       # top-level declarations, in order
        self.classes = {}     # k -> list of field types
        self.aliases = {}     # spelling -> alias name
        self.bad = self.r.random() < 0.25
        self.bad_left = self.r.randint(1, 3) if self.bad else 0
        self.depth = 2 + min(self.size // 3, 4)
        self.fn_budget = 2 + self.size
        # Second round: its own stream, so the first round's draws stay as they were.
        self.new = os.environ.get('ROUND', '2') != '1'
        self.r2 = random.Random(seed * 1000003 + 7)

    # ---- helpers --------------------------------------------------------------------
    def in_r2(self, f, *a):
        """Run `f` drawing from the second stream."""
        saved = self.r
        self.r = self.r2
        try:
            return f(*a)
        finally:
            self.r = saved

    def maybe2(self, p):
        """A second-round decision: never true with ROUND=1, never draws from the first stream."""
        return self.new and self.r2.random() < p

    def fresh(self, base):
        self.n += 1
        return '%s%d' % (base, self.n)

    def chance(self, p):
        return self.r.random() < p

    def pick(self, xs):
        return self.r.choice(xs)

    def oops(self, p=0.04):
        """In broken mode, say yes now and then (a few times per program at most)."""
        if self.bad_left > 0 and self.r.random() < p:
            self.bad_left -= 1
            return True
        return False

    def ts(self, t):
        k = t[0]
        if k in ('int', 'uint', 'f64', 'bool', 'string'):
            return k
        if k == 'color':
            return 'Color'
        if k == 'shade':
            return 'Shade'
        if k == 'num':
            return 'Num'
        if k == 'vec':
            return 'Vec'
        if k == 'tv':
            return t[1]
        if k == 'cls':
            return t[1]
        if k == 'box':
            return 'Box<%s>' % self.ts(t[1])
        if k == 'cell':
            return 'Cell<%s>' % self.ts(t[1])
        if k == 'var':
            return 'Opt<%s>' % self.ts(t[1])
        if k == 'pair':
            return 'Pair<%s, %s>' % (self.ts(t[1]), self.ts(t[2]))
        if k in ('opt', 'arr'):
            s = self.ts(t[1])
            if t[1][0] == 'fn':
                # `(fn…)?` does not parse as an explicit type argument: name it with an alias
                s = '(%s)%s' % (s, '?' if k == 'opt' else '[]')
                if s not in self.aliases:
                    self.aliases[s] = 'FnT%d' % (len(self.aliases) + 1)
                    if has(t, ('tv',)):
                        self.aliases[s] += '<T>'
                return self.aliases[s]
            return s + ('?' if k == 'opt' else '[]')
        if k == 'fn':
            r = self.ts(t[2])
            if t[2][0] == 'fn':
                r = '(%s)' % r
            return 'fn(x: %s) -> %s' % (self.ts(t[1]), r)
        raise ValueError(t)

    def tsb(self, t):
        """A type spelling, wrong now and then in broken mode."""
        s = self.ts(t)
        if self.oops(0.03):
            for a, b in (('Box<', 'Box'), ('int', 'string'), ('?', ''), ('Cell<', 'Cell')):
                if a in s:
                    if b in ('Box', 'Cell'):
                        return b      # bare generic name: TCE03004
                    return s.replace(a, b, 1)
        return s

    def rtype(self, d, tv=None):
        """A random type. `tv` is a type parameter that may appear in it."""
        if d <= 0 or self.chance(0.35):
            if self.maybe2(0.05):
                return VEC
            xs = BASES + ([tv] * 3 if tv else [])
            if self.classes and self.chance(0.2):
                return ('cls', self.pick(sorted(self.classes)))
            return self.pick(xs)
        k = self.pick(['box', 'box', 'cell', 'cell', 'opt', 'opt', 'arr', 'pair', 'var', 'fn'])
        if k == 'pair':
            return ('pair', self.rtype(d - 1, tv), self.rtype(d - 1, tv))
        if k == 'fn':
            return ('fn', self.rtype(d - 2, tv), self.rtype(d - 1, tv))
        inner = self.rtype(d - 1, tv)
        if k == 'opt':
            return opt(inner)
        return (k, inner)

    def infer_safe(self, t):
        """Whether a value of this type, written without context, has exactly this type."""
        return not has(t, ('opt', 'arr', 'var', 'color', 'fn', 'tv'))

    def targs(self, *ts):
        return '<%s>' % ', '.join(self.ts(t) for t in ts)


    # ---- expressions ----------------------------------------------------------------
    def asc(self, t, e):
        """Give `e` the exact type `t` where nothing around it does."""
        if self.chance(0.6):
            return 'idf<%s>(%s)' % (self.ts(t), e)
        n = self.fresh('t')
        return 'do { let %s: %s = %s  return %s }' % (n, self.ts(t), e, n)

    def vars_of(self, env, t):
        return [n for (n, vt, _) in env if vt == t]

    def ex(self, t, d, env, ctx=True):
        """An expression of type exactly `t`. `ctx`: the position gives the type."""
        if d <= 0:
            return self.leaf(t, env, ctx)
        vs = self.vars_of(env, t)
        if vs and self.chance(0.25):
            return self.pick(vs)
        forms = [self.f_leaf] * 2 + [self.g_if, self.g_match, self.g_do, self.g_unwrap,
                                   self.g_unwrap, self.g_call, self.g_idf, self.g_lambda_call]
        forms += [self.special] * 4
        if t[0] == 'opt':
            forms += [self.g_narrow, self.g_chain]
        return self.pick(forms)(t, d, env, ctx)

    def leaf(self, t, env, ctx):
        """A value of `t` from a variable or a direct construction."""
        vs = self.vars_of(env, t)
        if vs and (self.chance(0.6) or t[0] == 'tv'):
            return self.pick(vs)
        return self.build(t, -1, env, ctx)

    def f_leaf(self, t, d, env, ctx):
        vs = self.vars_of(env, t)
        if vs and self.chance(0.5):
            return self.pick(vs)
        return self.build(t, d - 1, env, ctx)

    def rv(self, e):
        """A receiver: a `do` block or a `new` gets parentheses before `.`."""
        if e.startswith('do ') or (e.startswith('new ') and self.chance(0.5)):
            return '(%s)' % e
        return e

    def build(self, t, d, env, ctx):
        k = t[0]
        r = self.r
        if k == 'int':
            if self.oops():
                return '"oops"'
            return str(r.randint(0, 60)) if r.random() < 0.9 else '(0 - %d)' % r.randint(1, 9)
        if k == 'uint':
            return '%du' % r.randint(0, 60)
        if k == 'f64':
            return '%d.%d' % (r.randint(0, 9), r.randint(0, 9))
        if k == 'bool':
            return self.pick(['true', 'false'])
        if k == 'string':
            return '"s%d"' % r.randint(0, 99)
        if k == 'color':
            e = '"%s"' % self.pick(['red', 'green', 'blue'])
            return e if ctx else self.asc(t, e)
        if k == 'shade':
            return self.pick(['Shade.Dark', 'Shade.Light'])
        if k == 'num':
            return 'new Num(%s)' % self.ex(INT, d, env)
        if k == 'vec':
            return 'new Vec(%s, %s)' % (self.ex(INT, d, env), self.ex(INT, d, env))
        if k == 'tv':
            vs = self.vars_of(env, t)
            return self.pick(vs)                  # a generic body always has one
        if k == 'cls':
            return self.new_cls(t, d, env)
        a = t[1] if len(t) > 1 else None
        if k == 'box':
            if ctx and r.random() < 0.3:
                return '({v: %s})' % self.ex(a, d, env)
            ta = self.targs(a) if (r.random() < 0.7 or not self.infer_safe(a)) else ''
            return 'mkBox%s(%s)' % (ta, self.ex(a, d, env, bool(ta)))
        if k == 'cell':
            ta = self.targs(a) if (r.random() < 0.7 or not self.infer_safe(a)) else ''
            e = 'new Cell%s(%s)' % (ta, self.ex(a, d, env, bool(ta)))
            if a in SCALARS and r.random() < 0.3:
                e = '%s.put(%s)' % (self.rv(e), self.ex(a, d, env))
            return e
        if k == 'pair':
            b = t[2]
            if ctx and r.random() < 0.3:
                return '({a: %s, b: %s})' % (self.ex(a, d, env), self.ex(b, d, env))
            return 'mkPair%s(%s, %s)' % (self.targs(a, b), self.ex(a, d, env), self.ex(b, d, env))
        if k == 'opt':
            if r.random() < 0.3:
                e = 'null'
            else:
                e = self.ex(a, d, env)
            return e if ctx else self.asc(t, e)
        if k == 'arr':
            n = r.randint(1, 3)
            items = [self.ex(a, d, env, self.chance(0.2)) for _ in range(n)]
            if r.random() < 0.2:
                e = 'two%s(%s, %s)' % (self.targs(a), items[0], self.ex(a, d, env))
                return e
            if len(items) > 1 and r.random() < 0.2:
                e = '[%s, ...%s]' % (items[0], self.ex(t, d, env, False))
            else:
                e = '[%s]' % ', '.join(items)
            return e if ctx else self.asc(t, e)
        if k == 'var':
            if r.random() < 0.4:
                return 'some%s(%s)' % (self.targs(a), self.ex(a, d, env))
            e = ('Opt.Some(%s)' % self.ex(a, d, env)) if r.random() < 0.7 else 'Opt.None()'
            return e if ctx else self.asc(t, e)
        if k == 'fn':
            return self.lam(t, d, env)
        raise ValueError(t)

    def lam(self, t, d, env):
        p, res = t[1], t[2]
        x = self.fresh('x')
        inner = env + [(x, p, False)]
        if self.chance(0.5):
            return '(fn(%s: %s) -> %s = %s)' % (x, self.ts(p), self.ret_ts(res), self.ex(res, d - 1, inner))
        body = self.block(res, d - 1, inner, 1 + self.r.randint(0, 1))
        return '(fn(%s: %s) -> %s { %s })' % (x, self.ts(p), self.ret_ts(res), body)

    def ret_ts(self, t):
        s = self.ts(t)
        return '(%s)' % s if t[0] == 'fn' else s

    def block(self, t, d, env, nstmts, ctx=True):
        """One-line statements ending in a return of `t`; keywords start every statement."""
        out = []
        env = list(env)
        for _ in range(nstmts):
            vt = self.rtype(1, self.tv_of(env))
            n = self.fresh('l')
            out.append('let %s: %s = %s' % (n, self.ts(vt), self.ex(vt, d, env)))
            env.append((n, vt, True))
        if self.chance(0.3):
            out.append('if %s { return %s }' % (self.ex(BOOL, d, env), self.ex(t, d, env, ctx)))
        out.append('return %s' % self.ex(t, d, env, ctx))
        return '  '.join(out)

    def tv_of(self, env):
        for (_, vt, _) in env:
            if vt[0] == 'tv':
                return vt
        return None

    def g_if(self, t, d, env, ctx):
        return '(if %s => %s else %s)' % (self.ex(BOOL, d - 1, env), self.ex(t, d - 1, env, ctx),
                                          self.ex(t, d - 1, env, ctx))

    def g_match(self, t, d, env, ctx):
        k = self.r.randint(0, 3)
        if k == 0:
            n = self.fresh('m')
            inner = env + [(n, INT, False)]
            return '(match %s { 0 => %s, %s if %s > 2 => %s, _ => %s })' % (
                self.ex(INT, d - 1, env), self.ex(t, d - 1, env, ctx), n, n,
                self.ex(t, d - 1, inner, ctx), self.ex(t, d - 1, env, ctx))
        if k == 1:
            return '(match %s { Shade.Dark => %s, Shade.Light => %s })' % (
                self.ex(SHADE, d - 1, env), self.ex(t, d - 1, env, ctx), self.ex(t, d - 1, env, ctx))
        if k == 2:
            arms = ['"%s" => %s' % (c, self.ex(t, d - 1, env, ctx)) for c in ('red', 'green', 'blue')]
            if self.oops():
                arms.pop()                    # not exhaustive: TCE11001
            return '(match %s { %s })' % (self.ex(COLOR, d - 1, env, False), ', '.join(arms))
        a = self.rtype(1, self.tv_of(env))
        n = self.fresh('w')
        inner = env + [(n, a, False)]
        return '(match %s { Opt.Some(%s) => %s, Opt.None() => %s })' % (
            self.ex(('var', a), d - 1, env, False), n, self.ex(t, d - 1, inner, ctx),
            self.ex(t, d - 1, env, ctx))

    def g_do(self, t, d, env, ctx):
        k = self.r.randint(0, 3)
        if self.oops(0.06):
            return 'do { let %s = %s }' % (self.fresh('q'), self.ex(t, d - 1, env))   # valueless do
        if k == 0:
            n = self.fresh('t')
            return 'do { let %s: %s = %s  return %s }' % (n, self.ts(t), self.ex(t, d - 1, env), n)
        if k == 1:
            return 'do { if %s { return %s } return %s }' % (
                self.ex(BOOL, d - 1, env), self.ex(t, d - 1, env, False), self.ex(t, d - 1, env, False))
        if k == 2:
            c, i = self.fresh('c'), self.fresh('i')
            return 'do { let %s = 0  foreach %s in 0, %d { %s = %s + %s }  if %s > 1 { return %s } return %s }' % (
                c, i, self.r.randint(1, 4), c, c, i, c, self.ex(t, d - 1, env, False), self.ex(t, d - 1, env, False))
        return 'do { %s }' % self.block(t, d - 1, env, 1, False)

    def g_idf(self, t, d, env, ctx):
        if self.infer_safe(t) and self.chance(0.4):
            return 'idf(%s)' % self.ex(t, d - 1, env, False)
        return 'idf<%s>(%s)' % (self.ts(t), self.ex(t, d - 1, env))

    def g_lambda_call(self, t, d, env, ctx):
        p = self.rtype(1, self.tv_of(env))
        f = ('fn', p, t)
        if p in SCALARS and self.chance(0.4):
            return 'apply<%s, %s>(%s, %s)' % (self.ts(p), self.ts(t), self.ex(f, d - 1, env),
                                              self.ex(p, d - 1, env))
        return '%s(%s)' % (self.lam(f, d - 1, env), self.ex(p, d - 1, env))

    def g_unwrap(self, t, d, env, ctx):
        """Wrap `t` in something, build that, take `t` back out."""
        k = self.pick(['box', 'cell', 'pair', 'arr', 'var', 'opt', 'cellmap'])
        tv = self.tv_of(env)
        if k == 'box':
            b = self.ex(('box', t), d - 1, env, False)
            if self.chance(0.3):
                return 'unbox%s(%s)' % (self.targs(t), b)
            return '%s.%s' % (self.rv(b), 'nothere' if self.oops() else 'v')
        if k == 'cell':
            c = self.ex(('cell', t), d - 1, env, False)
            return '%s.%s' % (self.rv(c), self.pick(['get()', 'v']))
        if k == 'cellmap' and t[0] != 'opt':
            p = self.pick(SCALARS)
            c = self.ex(('cell', p), d - 1, env, False)
            return '%s.map%s(%s).get()' % (self.rv(c), self.targs(t), self.ex(('fn', p, t), d - 1, env))
        if k == 'pair':
            o = self.rtype(1, tv)
            if self.chance(0.5):
                return '%s.a' % self.rv(self.ex(('pair', t, o), d - 1, env, False))
            return '%s.b' % self.rv(self.ex(('pair', o, t), d - 1, env, False))
        if k == 'arr':
            a = self.ex(('arr', t), d - 1, env, False)
            return ('first%s(%s)' % (self.targs(t), a)) if self.chance(0.3) else '%s[0u]' % self.rv(a)
        if k == 'var':
            v = self.ex(('var', t), d - 1, env, False)
            if self.chance(0.4):
                return 'orElse%s(%s, %s)' % (self.targs(t), v, self.ex(t, d - 1, env))
            n = self.fresh('w')
            return '(match %s { Opt.Some(%s) => %s, Opt.None() => %s })' % (
                v, n, self.ex(t, d - 1, env + [(n, t, False)], ctx), self.ex(t, d - 1, env, ctx))
        # opt
        if t[0] == 'opt':
            return '(%s ?? %s)' % (self.ex(t, d - 1, env, False), self.ex(t, d - 1, env, False))
        return '(%s ?? %s)' % (self.ex(opt(t), d - 1, env, False), self.ex(t, d - 1, env, False))

    def g_narrow(self, t, d, env, ctx):
        """`t` is nullable here: test a nullable local, use it narrowed."""
        a = t[1]
        n = self.fresh('t')
        return 'do { let %s: %s = %s  if %s != null { return %s } return %s }' % (
            n, self.ts(t), self.ex(t, d - 1, env), n,
            self.ex(t, d - 1, env + [(n, a, False)], False), self.ex(t, d - 1, env, False))

    def g_chain(self, t, d, env, ctx):
        """`t` is nullable: reach it through `?.` on a nullable box or cell."""
        a = t[1]
        if self.chance(0.5):
            return '%s?.v' % self.rv(self.ex(opt(('box', a)), d - 1, env, False))
        return '%s?.get()' % self.rv(self.ex(opt(('cell', a)), d - 1, env, False))

    def g_call(self, t, d, env, ctx):
        if self.fn_budget <= 0 or has(t, ('tv',)):
            return self.f_leaf(t, d, env, ctx)
        self.fn_budget -= 1
        if self.chance(0.45):
            return self.generic_fn(t, d, env)
        return self.plain_fn(t, d, env)

    def args_for(self, params, d, env):
        return ', '.join(self.ex(p, d - 1, env) for p in params)

    def plain_fn(self, t, d, env):
        name = self.fresh('fu')
        tv = self.tv_of(env)
        params = [self.rtype(2) for _ in range(self.r.randint(0, 3))]
        pnames = [self.fresh('p') for _ in params]
        fenv = [(n, p, False) for n, p in zip(pnames, params)] + self.globals_env()
        sig = ', '.join('%s: %s' % (n, self.tsb(p)) for n, p in zip(pnames, params))
        if self.chance(0.4):
            body = '= %s' % self.ex(t, self.depth - 1, fenv)
        else:
            body = '{\n    %s\n}' % self.block(t, self.depth - 1, fenv, self.r.randint(0, 3)).replace('  ', '\n    ')
        if self.oops(0.05) and body.startswith('{'):
            body = body.replace('return ', '', 1)            # a path with no return
        vis = 'local ' if self.maybe2(0.15) else ''
        self.decls.append('%sfn %s(%s) -> %s %s' % (vis, name, sig, self.ret_ts(t), body))
        call_args = [self.ex(p, d - 1, env) for p in params]
        if self.oops(0.03):
            call_args.append('1')                             # one argument too many
        return '%s(%s)' % (name, ', '.join(call_args))

    def abstract(self, t):
        """Split `t` into a pattern over T and the type T stands for."""
        subs = []

        def walk(x):
            subs.append(x)
            for c in x[1:]:
                if isinstance(c, tuple):
                    walk(c)
        walk(t)
        c = self.pick(subs)
        T = ('tv', 'T')

        def rep(x):
            if x == c:
                return T
            return (x[0],) + tuple(rep(y) if isinstance(y, tuple) else y for y in x[1:])
        return rep(t), c

    def generic_fn(self, t, d, env):
        pat, c = self.abstract(t)
        T = ('tv', 'T')
        name = self.fresh('g')
        params = [T] + [self.rtype(2, T) for _ in range(self.r.randint(0, 2))]
        self.r.shuffle(params)
        pnames = [self.fresh('p') for _ in params]
        fenv = [(n, p, False) for n, p in zip(pnames, params)] + self.globals_env()
        sig = ', '.join('%s: %s' % (n, self.ts(p)) for n, p in zip(pnames, params))
        if self.chance(0.4):
            body = '= %s' % self.ex(pat, self.depth - 1, fenv)
        else:
            body = '{\n    %s\n}' % self.block(pat, self.depth - 1, fenv, self.r.randint(0, 2)).replace('  ', '\n    ')
        self.decls.append('fn %s<T>(%s) -> %s %s' % (name, sig, self.ret_ts(pat), body))
        concrete = [self.subst(p, c) for p in params]
        explicit = self.chance(0.75) or not self.infer_safe(c)
        ta = '<%s>' % self.ts(c) if explicit else ''
        args = ', '.join(self.ex(cp, d - 1, env, explicit or not has(p, ('tv',)))
                         for p, cp in zip(params, concrete))
        return '%s%s(%s)' % (name, ta, args)

    def subst(self, t, c):
        if t == ('tv', 'T'):
            return c
        return (t[0],) + tuple(self.subst(y, c) if isinstance(y, tuple) else y for y in t[1:])

    def globals_env(self):
        return [(n, t, False) for (n, t) in self.globals]

    # Type-specific forms.
    def special(self, t, d, env, ctx):
        k = t[0]
        if k == 'vec' or self.maybe2(0.25):
            s2 = self.in_r2(self.special2, t, d, env, ctx)
            if s2 is not None:
                return s2
        e = lambda tt, c=True: self.ex(tt, d - 1, env, c)
        r = self.r
        if k == 'int':
            f = r.randint(0, 9)
            if f == 0:
                return '(%s %s %s)' % (e(INT), self.pick(['+', '-', '*']), e(INT))
            if f == 1:
                return 'addc%s(%s, %s)' % ('<int>' if r.random() < 0.5 else '', e(INT), e(INT))
            if f == 2:
                return 'mx(%s, %s)' % (e(INT), e(INT))
            if f == 3:
                return '(%s as int)' % e(UINT)
            if f == 4:
                return '(%s.length() as int)' % self.rv(e(STR, False))
            if f == 5:
                return '%s.n' % self.rv(self.ex(NUM, d - 1, env))
            if f == 6:
                return self.overload_call(t, d, env)
            if f == 7:
                return 'note(%s)' % e(INT)
            if f == 8:
                return self.union_dispatch(t, d, env)
            return '(%s.length as int)' % self.rv(e(('arr', self.rtype(1)), False))
        if k == 'uint':
            f = r.randint(0, 3)
            if f == 0:
                return '(%s + %s)' % (e(UINT), e(UINT))
            if f == 1:
                return '%s.length' % self.rv(e(('arr', self.rtype(1, self.tv_of(env))), False))
            if f == 2:
                return '%s.length()' % self.rv(e(STR, False))
            return 'addc<uint>(%s, %s)' % (e(UINT), e(UINT))
        if k == 'f64':
            f = r.randint(0, 3)
            if f == 0:
                return '(%s %s %s)' % (e(F64), self.pick(['+', '-', '*']), e(F64))
            if f == 1:
                return '(%s as f64)' % e(INT)
            if f == 2:
                return 'mx(%s, %s)' % (e(F64), e(F64))
            return 'addc<f64>(%s, %s)' % (e(F64), e(F64))
        if k == 'bool':
            f = r.randint(0, 6)
            if f == 0:
                return '(%s %s %s)' % (e(INT), self.pick(['<', '<=', '>', '>=', '==', '!=']), e(INT))
            if f == 1:
                return '(%s %s %s)' % (e(BOOL), self.pick(['&&', '||']), e(BOOL))
            if f == 2:
                return '(!%s)' % e(BOOL)
            if f == 3:
                return '(%s == %s)' % (e(STR), e(STR))
            if f == 4:
                a = self.rtype(1, self.tv_of(env))
                return '(%s == null)' % self.ex(opt(a), d - 1, env, False)
            if f == 5:
                a = self.rtype(1, self.tv_of(env))
                return '(%s is Opt.Some)' % self.ex(('var', a), d - 1, env, False)
            return '(%s == Shade.Dark)' % e(SHADE)
        if k == 'string':
            f = r.randint(0, 4)
            if f == 0:
                return '(%s + %s)' % (e(STR), e(STR))
            if f == 1:
                return '("n" + %s)' % e(self.pick([INT, UINT, F64, BOOL, SHADE]))
            if f == 2:
                return '(#%s)' % e(INT)
            if f == 3:
                return 'addc<string>(%s, %s)' % (e(STR), e(STR))
            return self.overload_call(t, d, env)
        if k == 'num':
            return '(%s + %s)' % (e(NUM), e(NUM)) if r.random() < 0.6 else 'addc(%s, %s)' % (e(NUM), e(NUM))
        if k == 'color':
            return self.pick(['"red"', '"green"', '"blue"']) if ctx else self.asc(t, '"red"')
        if k == 'cls':
            return self.new_cls(t, d, env)
        if k == 'tv' or k in ('box', 'cell', 'pair', 'arr', 'var', 'opt', 'fn'):
            return self.build(t, d - 1, env, ctx)
        return self.build(t, d - 1, env, ctx)

    def overload_call(self, t, d, env):
        """A set of overloads that tell their argument apart by kind."""
        name = self.fresh('ov')
        kinds = self.r.sample([INT, STR, BOOL, SHADE, ('box', INT), ('cell', STR), NUM,
                               ('arr', INT)], self.r.randint(2, 4))
        for p in kinds:
            self.decls.append('fn %s(x: %s) -> %s = %s' % (
                name, self.ts(p), self.ts(t), self.ex(t, 1, [('x', p, False)] + self.globals_env())))
        p = self.pick(kinds)
        return '%s(%s)' % (name, self.asc(p, self.ex(p, d - 1, env)) if p[0] in ('int',) else self.ex(p, d - 1, env, False))

    def union_dispatch(self, t, d, env):
        """A union-bound generic that hands its value to overloads, one per member."""
        name, gname = self.fresh('ov'), self.fresh('ud')
        mem = self.r.sample([INT, STR, F64, BOOL], 2)
        for p in mem:
            self.decls.append('fn %s(x: %s) -> int = %s' % (
                name, self.ts(p), self.ex(INT, 1, [('x', p, False)] + self.globals_env())))
        self.decls.append('fn %s<T: %s>(x: T) -> int = %s(x)' % (gname, ' | '.join(self.ts(p) for p in mem), name))
        p = self.pick(mem)
        return '%s<%s>(%s)' % (gname, self.ts(p), self.ex(p, d - 1, env))

    # ---- classes --------------------------------------------------------------------
    def make_class(self):
        k = self.fresh('K')
        fields = [self.rtype(2) for _ in range(self.r.randint(1, 4))]
        fn = ['f%d' % i for i in range(len(fields))]
        lines = ['type %s = class {' % k]
        for n, ft in zip(fn, fields):
            lines.append('    let %s: %s' % (n, self.ts(ft)))
        lines.append('    let tag: int = 7')
        lines.append('    let extra: string?')
        penv = [('a%d' % i, ft, False) for i, ft in enumerate(fields)] + self.globals_env()
        sig = ', '.join('a%d: %s' % (i, self.ts(ft)) for i, ft in enumerate(fields))
        body = []
        for i, n in enumerate(fn):
            if self.chance(0.4):
                body.append('note(%s)' % self.ex(INT, 1, penv))
            if self.oops(0.1):
                continue                               # field left unassigned
            if self.chance(0.25):
                body.append('if %s { this.%s = a%d } else { this.%s = a%d }' % (
                    self.ex(BOOL, 1, penv), n, i, n, i))
            else:
                body.append('this.%s = a%d' % (n, i))
        if self.chance(0.4):
            body.append('this.extra = %s' % self.ex(STR, 1, penv))
        lines.append('    fn init(%s) {' % sig)
        lines += ['        ' + b for b in body]
        lines.append('    }')
        # The class is known only after its inits: an init that builds its own class never ends.
        self.classes[k] = fields
        if self.chance(0.5):
            # A second init by arity, with every field's value given.
            lines.append('    fn init() {')
            for i, (n, ft) in enumerate(zip(fn, fields)):
                lines.append('        this.%s = %s' % (n, self.ex(ft, 1, self.globals_env(), False)))
            lines.append('    }')
            self.classes[k] = fields + ['two-inits']
        for i, (n, ft) in enumerate(zip(fn, fields)):
            lines.append('    fn get%d() -> %s = this.%s' % (i, self.ret_ts(ft), n))
        lines.append('}')
        self.decls.append('\n'.join(lines))
        return ('cls', k)

    def cls_fields(self, k):
        return [f for f in self.classes[k] if f != 'two-inits']

    def new_cls(self, t, d, env):
        k = t[1]
        if 'two-inits' in self.classes[k] and self.chance(0.4):
            return 'new %s()' % k
        return 'new %s(%s)' % (k, self.args_for(self.cls_fields(k), d, env))

    # ---- deep shapes ------------------------------------------------------------
    def deep(self, env):
        """A value nested many levels deep, and the chain that takes it apart."""
        depth = self.r.randint(2, min(50, 4 + self.size * 4))
        base = self.pick([INT, STR, UINT, BOOL])
        t = base
        layers = []
        for _ in range(depth):
            k = self.pick(['box', 'box', 'cell', 'opt', 'pair', 'arr', 'var'])
            if k == 'opt' and t[0] == 'opt':
                k = 'box'
            layers.append(k)
            t = ('pair', t, INT) if k == 'pair' else (opt(t) if k == 'opt' else (k, t))
        n = self.fresh('d')
        stmts = ['let %s: %s = %s' % (n, self.ts(t), self.ex(t, 1, env))]
        # take it apart, layer by layer
        e = n
        cur = t
        while cur != base:
            k = cur[0]
            if k == 'box':
                e = '%s.v' % e
                cur = cur[1]
            elif k == 'cell':
                e = '%s.get()' % e
                cur = cur[1]
            elif k == 'pair':
                e = '%s.a' % e
                cur = cur[1]
            elif k == 'arr':
                e = '%s[0u]' % e
                cur = cur[1]
            elif k == 'var':
                e = 'orElse%s(%s, %s)' % (self.targs(cur[1]), e, self.ex(cur[1], 1, env))
                cur = cur[1]
            elif k == 'opt':
                inner = cur[1]
                if inner[0] == 'box' and self.chance(0.6):
                    e = '%s?.v' % e
                    cur = opt(inner[1])
                else:
                    e = '(%s ?? %s)' % (e, self.ex(inner, 1, env, False))
                    cur = inner
            if len(e) > 6000:
                break
        m = self.fresh('d')
        stmts.append('let %s: %s = %s' % (m, self.ts(cur), e))
        return stmts, [(n, t, True), (m, cur, True)]

    def deep_generic_type(self):
        """A generic type nested `depth` levels, declared by alias and by inference."""
        depth = self.r.randint(10, 50)
        n = self.fresh('w')
        e = '1'
        for _ in range(depth):
            e = 'mkBox(%s)' % e
        chain = n + '.v' * depth
        return ['let %s = %s' % (n, e), 'let %s: int = %s' % (self.fresh('d'), chain)]

    # ---- statements ----------------------------------------------------------------
    def stmt(self, env):
        r = self.r
        f = r.randint(0, 12)
        d = self.depth
        if f <= 4:
            t = self.rtype(3)
            n = self.fresh('v')
            return ['let %s: %s = %s' % (n, self.tsb(t), self.ex(t, d, env))], [(n, t, True)]
        if f == 5:
            return self.deep(env)
        if f == 6 and self.size >= 6:
            return self.deep_generic_type(), []
        if f == 7:
            # tuple return, destructured
            a, b = self.rtype(2), self.rtype(2)
            name = self.fresh('tu')
            self.decls.append('fn %s() -> (%s, %s) = (%s, %s)' % (
                name, self.ts(a), self.ts(b), self.ex(a, 2, self.globals_env()), self.ex(b, 2, self.globals_env())))
            x, y = self.fresh('v'), self.fresh('v')
            return ['let (%s, %s) = %s()' % (x, y, name)], [(x, a, True), (y, b, True)]
        if f == 8:
            # statement match on a variant, writing a counter
            a = self.rtype(1)
            c, w = self.fresh('c'), self.fresh('w')
            return ['let %s = 0' % c,
                    'match %s {' % self.ex(('var', a), d - 1, env, False),
                    '    Opt.Some(%s) { %s = %s + 1 }' % (w, c, c),
                    '    Opt.None() { %s = %s + 2 }' % (c, c),
                    '}'], [(c, INT, True)]
        if f == 9:
            # loops
            c, i = self.fresh('c'), self.fresh('i')
            t = self.rtype(1)
            arr_e = self.ex(('arr', t), d - 1, env, False)
            return ['let %s = 0' % c,
                    'foreach %s in %s { %s = %s + 1 }' % (i, arr_e, c, c),
                    'while %s < 5 { %s = %s + 1 }' % (c, c, c)], [(c, INT, True)]
        if f == 10:
            # if statement with an early return-free body
            t = self.rtype(2)
            n = self.fresh('v')
            return ['let %s: %s = %s' % (n, self.ts(t), self.ex(t, d, env)),
                    'if %s {' % self.ex(BOOL, d - 1, env),
                    '    %s = %s' % (n, self.ex(t, d - 1, env, False)),
                    '} else if %s {' % self.ex(BOOL, d - 1, env),
                    '    %s = %s' % (n, self.ex(t, d - 1, env, False)),
                    '}'], [(n, t, True)]
        if f == 11:
            # nested function declared in main, called and passed as a value
            p, res = self.pick(SCALARS), self.rtype(2)
            h = self.fresh('h')
            x = self.fresh('x')
            v = self.fresh('v')
            return ['fn %s(%s: %s) -> %s = %s' % (h, x, self.ts(p), self.ret_ts(res),
                                                 self.ex(res, d - 1, env + [(x, p, False)])),
                    'let %s: %s = apply<%s, %s>(%s, %s)' % (v, self.ts(res), self.ts(p), self.ts(res), h,
                                                          self.ex(p, d - 1, env))], [(v, res, True)]
        # a class value
        if not self.classes or self.chance(0.5):
            ct = self.make_class()
        else:
            ct = ('cls', self.pick(sorted(self.classes)))
        n = self.fresh('v')
        fields = self.cls_fields(ct[1])
        out = ['let %s: %s = %s' % (n, ct[1], self.new_cls(ct, d, env))]
        i = r.randrange(len(fields))
        m = self.fresh('v')
        out.append('let %s: %s = %s.get%d()' % (m, self.ts(fields[i]), n, i))
        return out, [(n, ct, True), (m, fields[i], True)]

    # ---- second round: expressions -------------------------------------------------
    def special2(self, t, d, env, ctx):
        """Strings, `#`, string unions and the operators of Vec and its interfaces."""
        k = t[0]
        e = lambda tt, c=True: self.ex(tt, d - 1, env, c)
        r = self.r
        if k == 'vec':
            f = r.randint(0, 5)
            if f == 0:
                return '(%s + %s)' % (e(VEC), e(VEC))
            if f == 1:
                return '(%s - %s)' % (e(VEC), e(VEC))
            if f == 2:
                return '(-%s)' % self.rv(e(VEC))
            if f == 3:
                return '(%s * %s)' % (e(VEC), e(INT))
            if f == 4:
                sh = self.fresh('sh')
                return 'do { let %s: Shown = %s  return %s + %s }' % (sh, e(VEC), sh, e(VEC))
            return self.build(t, d - 1, env, ctx)
        if k == 'string':
            f = r.randint(0, 13)
            s = self.rv(e(STR, False))
            if f == 0:
                return '(%s + "ab")[%s]' % (s, self.pick(['0u', '1', '0']))
            if f == 1:
                return '(%s + "ab")[-%s]' % (s, self.pick(['1u', '2', '1']))
            if f == 2:
                return '"hello"[%d, %du]' % (r.randint(0, 2), r.randint(2, 5))
            if f == 3:
                n = self.fresh('t')
                return 'do { let %s: string = %s  return %s[0u, %s.length()] }' % (n, e(STR), n, n)
            if f == 4:
                n = self.fresh('t')
                return 'do { let %s: string = %s + "x"  return %s[-(%s.length())] }' % (n, e(STR), n, n)
            if f == 5:
                return '%s.%s()' % (s, self.pick(['toUpperCase', 'toLowerCase', 'trim', 'reverse',
                                                  'capitalize']))
            if f == 6:
                return '%s.repeat(%du)' % (s, r.randint(0, 3))
            if f == 7:
                return '%s.replaceAll("s", %s)' % (s, e(STR))
            if f == 8:
                return '%s.charAt(%du)' % (s, r.randint(0, 6))
            if f == 9:
                return '",".join([%s, %s])' % (e(STR), e(STR))
            if f == 10:
                return '(#%s)' % self.rv(e(self.pick([INT, UINT, F64, BOOL, SHADE, COLOR, STR, VEC]), False))
            if f == 11:
                return '("c" + %s)' % e(COLOR, False)
            if f == 12:
                sh = self.fresh('sh')
                return 'do { let %s: Shown = %s  return #%s }' % (sh, e(VEC), sh)
            c, ch = self.fresh('c'), self.fresh('ch')
            return 'do { let %s = 0  foreach %s in %s { %s = %s + 1 }  return "n" + %s }' % (
                c, ch, e(STR), c, c, c)
        if k == 'int':
            f = r.randint(0, 5)
            if f == 0:
                return '%s.compareTo(%s)' % (self.rv(e(STR, False)), e(STR))
            if f == 1:
                return '%s[%s]' % (self.rv(e(VEC)), self.pick(['0u', '1u', '0', '1']))
            if f == 2:
                return '%s[-%s]' % (self.rv(e(VEC)), self.pick(['1u', '2u', '1']))
            if f == 3:
                return '%s(%s)' % (self.paren(e(VEC)), e(INT))
            if f == 4:
                return 'useIx<%s>(%s)' % (self.pick(['Vec', 'IxCall']), e(VEC))
            ix = self.fresh('ix')
            return 'do { let %s: IxCall = %s  return %s[0u] + %s(%s) }' % (ix, e(VEC), ix, ix, e(INT))
        if k == 'uint':
            f = r.randint(0, 2)
            s = self.rv(e(STR, False))
            if f == 0:
                return '%s.indexOf(%s)' % (s, e(STR))
            if f == 1:
                return '%s.bytesLength()' % s
            return '%s.split(",").length' % s
        if k == 'bool':
            f = r.randint(0, 4)
            s = self.rv(e(STR, False))
            if f == 0:
                return '%s.%s(%s)' % (s, self.pick(['contains', 'startsWith', 'endsWith']), e(STR))
            if f == 1:
                return '%s.isEmpty()' % s
            if f == 2:
                return '(%s < %s)' % (e(VEC), e(VEC))
            if f == 3:
                return '(%s == "%s")' % (e(COLOR, False), self.pick(['red', 'green', 'blue']))
            return '(%s != %s)' % (e(VEC), e(VEC))
        return None

    def paren(self, e):
        """A callee: anything but a plain name gets parentheses."""
        return e if e.replace('_', '').isalnum() else '(%s)' % e

    # ---- second round: statements -----------------------------------------------------
    def light_env(self, env):
        return [v for v in env if is_light(v[1])]

    def scalar_env(self, env):
        return [v for v in env if is_scalar(v[1])]

    def guard(self, st, status, val, t, env, d):
        """A value read only where its status says Ok (spec 3.10.3)."""
        if self.oops(0.08):
            return val                                  # unchecked result: TCE34019
        return 'if %s == %s.Ok => %s else %s' % (st, status, val, self.ex(t, d, env))

    def worker(self, res, d):
        """A function to spawn. `res` None: a void one."""
        name = self.fresh('wk')
        params = [self.rtype(2) for _ in range(self.r.randint(0, 3))]
        pnames = [self.fresh('p') for _ in params]
        fenv = [(n, p, False) for n, p in zip(pnames, params)] + self.globals_env()
        mut = 'mut ' if self.oops(0.1) else ''           # mut parameter in a spawned fn: TCE34001
        sig = ', '.join('%s%s: %s' % (mut if i == 0 else '', n, self.ts(p))
                        for i, (n, p) in enumerate(zip(pnames, params)))
        lines = []
        if self.chance(0.3):
            me = self.fresh('me')
            lines.append('let %s: uint = process.pid()' % me)
            fenv = fenv + [(me, UINT, True)]
            if res is not None:
                lines.append('if %s == 0u { return %s }' % (me, self.ex(res, d - 1, fenv)))
        if self.chance(0.2):
            lines.append('process.yield()')
        if res is None:
            lines.append('let %s = %s' % (self.fresh('l'), self.ex(self.rtype(1), d - 1, fenv)))
            body = '{\n    %s\n}' % '\n    '.join(lines)
            self.decls.append('fn %s(%s) -> void %s' % (name, sig, body))
        else:
            lines.append(self.block(res, d - 1, fenv, self.r.randint(0, 2)).replace('  ', '\n    '))
            self.decls.append('fn %s(%s) -> %s {\n    %s\n}' % (name, sig, self.ret_ts(res), '\n    '.join(lines)))
        return name, params

    def s_proc(self, env):
        d = self.depth - 1
        out, nv = [], []
        void = self.chance(0.12)
        res = None if void else self.rtype(2)
        if not void and self.chance(0.2):
            call = '(fn() -> %s = %s)()' % (self.ret_ts(res), self.ex(res, d, env))
        else:
            name, params = self.worker(res, d)
            call = '%s(%s)' % (name, ', '.join(self.ex(p, d - 1, env) for p in params))
            if self.oops(0.1):
                call = name                                  # spawn without a call: TCE12006
        if self.chance(0.15):
            # fire and forget; a slow child may still run when main returns
            out.append('spawn %s' % call)
            if self.chance(0.5):
                sl = self.fresh('slow')
                self.decls.append('fn %s(n: int) -> int {\n    let i = 0\n    while i < n { i = i + 1 }\n    return i\n}' % sl)
                out.append('spawn %s(%d)' % (sl, self.r.randint(1000, 300000)))
            return out, nv
        h = self.fresh('h')
        out.append('let %s = spawn %s' % (h, call))
        if self.chance(0.3):
            n = self.fresh('id')
            out.append('let %s: uint = %s.pid()' % (n, h))
            nv.append((n, UINT, True))
        if self.chance(0.2):
            out.append('process.yield()')
        if not void and self.chance(0.3):
            r, s, v = self.fresh('r'), self.fresh('s'), self.fresh('v')
            out.append('let (%s, %s) = %s.tryAwait()' % (r, s, h))
            out.append('let %s: %s = %s' % (v, self.ts(res), self.guard(s, 'ProcessStatus', r, res, env, d)))
            nv.append((v, res, True))
        if self.chance(0.2):
            out.append('%s.kill(%du)' % (h, self.r.randint(0, 300)))
        ns = None
        if self.chance(0.25):
            x, ns = self.fresh('x'), self.fresh('ns')
            out.append('let %s = channel<uint>(%du)' % (x, self.r.randint(0, 2)))
            out.append('let %s: uint = %s.notify(%s)' % (ns, h, x))
        if self.chance(0.15):
            # handles are values: kept in an array, awaited in a loop
            hs, q, c = self.fresh('hs'), self.fresh('q'), self.fresh('c')
            ht = 'process<%s>' % ('void' if void else self.ts(res))
            out.append('let %s: %s[] = [%s]' % (hs, ht, h))
            out.append('let %s = 0' % c)
            out.append('foreach %s in %s {' % (q, hs))
            out.append('    let (_, %s) = %s.await()' % (self.fresh('s'), q))
            out.append('    %s = %s + 1' % (c, c))
            out.append('}')
            nv.append((c, INT, True))
        if self.chance(0.15):
            # another process awaits the handle
            wn, aw, ar, ast = self.fresh('wa'), self.fresh('aw'), self.fresh('r'), self.fresh('s')
            ht = 'process<%s>' % ('void' if void else self.ts(res))
            self.decls.append('fn %s(p: %s) -> int {\n    let (_, s) = p.await()\n    return if s == ProcessStatus.Ok => 1 else 0\n}' % (wn, ht))
            out.append('let %s = spawn %s(%s)' % (aw, wn, h))
            out.append('let (%s, %s) = %s.await()' % (ar, ast, aw))
            v = self.fresh('v')
            out.append('let %s: int = %s' % (v, self.guard(ast, 'ProcessStatus', ar, INT, env, d)))
            nv.append((v, INT, True))
        if self.chance(0.85) or ns:
            r, s = self.fresh('r'), self.fresh('s')
            if void:
                out.append('let (_, %s) = %s.await()' % (s, h))
                v = self.fresh('v')
                out.append('let %s: bool = %s == ProcessStatus.Ok' % (v, s))
                nv.append((v, BOOL, True))
            else:
                out.append('let (%s, %s) = %s.await()' % (r, s, h))
                v = self.fresh('v')
                out.append('let %s: %s = %s' % (v, self.ts(res), self.guard(s, 'ProcessStatus', r, res, env, d)))
                nv.append((v, res, True))
            if self.chance(0.3):
                out.append('let (%s, %s) = %s.await()' % (self.fresh('r'), self.fresh('s'), h))
        if ns:
            en, q, qs = self.fresh('en'), self.fresh('q'), self.fresh('qs')
            out.append('let %s = 0u' % en)
            out.append('if %s == 0u {' % ns)
            out.append('    let (%s, %s) = %s.recv()' % (q, qs, x))
            out.append('    if %s == ChannelStatus.Ok { %s = exitOf(%s).code }' % (qs, en, q))
            out.append('}')
            nv.append((en, UINT, True))
        if self.chance(0.3):
            e, m, em = self.fresh('e'), self.fresh('m'), self.fresh('em')
            out.append('let (%s, %s) = %s.getError()' % (e, m, h))
            out.append('let %s: string = %s ?? "none"' % (em, m))
            nv += [(e, UINT, True), (em, STR, True)]
        return out, nv

    def s_chan(self, env):
        """A channel used in one process, with a count of what waits in it, so nothing blocks."""
        d = self.depth - 1
        t = self.pick(LIGHT)
        cap = self.r.randint(0, 4)
        c = self.fresh('ch')
        out, nv = [], []
        if cap == 0 and self.chance(0.5):
            out.append('let %s = channel<%s>()' % (c, self.ts(t)))
        else:
            out.append('let %s: channel<%s> = channel<%s>(%s)' % (c, self.ts(t), self.ts(t),
                                                                 self.pick(['%du', '%d']) % cap))
        pending, closed = 0, False
        for _ in range(self.r.randint(1, 6)):
            op = self.pick(['send', 'send', 'try', 'recv', 'recv', 'tryrecv', 'selx', 'sels',
                            'selsend', 'view', 'close'])
            v = lambda: self.ex(t, d, env)
            if op == 'send' and (closed or pending < cap):
                if self.chance(0.5):
                    out.append('let %s = %s.send(%s)' % (self.fresh('s'), c, v()))
                else:
                    out.append('%s.send(%s)' % (c, v()))
                if not closed:
                    pending += 1
            elif op in ('send', 'try'):
                out.append('let %s: ChannelStatus = %s.trySend(%s)' % (self.fresh('s'), c, v()))
                if not closed and pending < cap:
                    pending += 1
            elif op == 'recv' and (pending > 0 or closed):
                m, st, x = self.fresh('m'), self.fresh('st'), self.fresh('v')
                out.append('let (%s, %s) = %s.recv()' % (m, st, c))
                out.append('let %s: %s = %s' % (x, self.ts(t), self.guard(st, 'ChannelStatus', m, t, env, d)))
                nv.append((x, t, True))
                pending = max(0, pending - 1)
            elif op in ('recv', 'tryrecv'):
                m, st, x = self.fresh('m'), self.fresh('st'), self.fresh('v')
                out.append('let (%s, %s) = %s.tryRecv()' % (m, st, c))
                out.append('let %s: %s = %s' % (x, self.ts(t), self.guard(st, 'ChannelStatus', m, t, env, d)))
                nv.append((x, t, True))
                pending = max(0, pending - 1)
            elif op == 'selx':
                m, x = self.fresh('m'), self.fresh('v')
                dflt = '' if self.oops(0.1) else ', _ => %s' % v()     # no default: TCE09057
                out.append('let %s: %s = select { %s << %s => %s%s }' % (x, self.ts(t), m, c, m, dflt))
                nv.append((x, t, True))
                pending = max(0, pending - 1)
            elif op == 'sels':
                m, x = self.fresh('m'), self.fresh('v')
                out.append('let %s: %s = %s' % (x, self.ts(t), v()))
                out.append('select {')
                out.append('    %s << %s { %s = %s }' % (m, c, x, m))
                if not (pending > 0 or closed) or self.chance(0.5):
                    out.append('    _ { %s = %s }' % (x, v()))
                out.append('}')
                nv.append((x, t, True))
                pending = max(0, pending - 1)
            elif op == 'selsend':
                x = self.fresh('c')
                out.append('let %s = 0' % x)
                out.append('select {')
                out.append('    %s >> %s { %s = 1 }' % (c, v(), x))
                out.append('    _ { %s = 2 }' % x)
                out.append('}')
                nv.append((x, INT, True))
                if not closed and pending < cap:
                    pending += 1
            elif op == 'view':
                if self.chance(0.5):
                    tx = self.fresh('tx')
                    out.append('let %s: sender<%s> = %s' % (tx, self.ts(t), c))
                    out.append('let %s = %s.trySend(%s)' % (self.fresh('s'), tx, v()))
                    if not closed and pending < cap:
                        pending += 1
                else:
                    rx, m, st, x = self.fresh('rx'), self.fresh('m'), self.fresh('st'), self.fresh('v')
                    out.append('let %s = %s.getReceiver()' % (rx, c))
                    out.append('let (%s, %s) = %s.tryRecv()' % (m, st, rx))
                    out.append('let %s: %s = %s' % (x, self.ts(t), self.guard(st, 'ChannelStatus', m, t, env, d)))
                    nv.append((x, t, True))
                    pending = max(0, pending - 1)
            else:
                out.append('%s.close()' % c)
                closed = True
        return out, nv

    def s_pipe(self, env):
        """A channel between main and one spawned process; the producer closes it."""
        d = self.depth - 1
        heavy = self.chance(0.3)
        t = self.pick(HEAVY if heavy else LIGHT)
        n = self.r.randint(0, 5)
        cap = self.r.randint(0, 3)
        c, h = self.fresh('ch'), self.fresh('h')
        f = self.fresh('pr')
        out, nv = [], []
        ienv = [('i', INT, False)] + self.globals_env()
        if heavy:
            msg = 'with ch.send => %s' % self.ex(t, d - 1, ienv)
        else:
            msg = 'ch.send(%s)' % self.ex(t, d - 1, ienv)
        if self.chance(0.5):
            # the child produces, main receives until the close
            pt = self.pick(['channel', 'sender'])
            self.decls.append('fn %s(ch: %s<%s>, n: int) -> void {\n    foreach i in 0, n {\n        let s = %s\n    }\n    ch.close()\n}' % (
                f, pt, self.ts(t), msg))
            cnt, go, m, st = self.fresh('c'), self.fresh('go'), self.fresh('m'), self.fresh('st')
            out.append('let %s = channel<%s>(%du)' % (c, self.ts(t), cap))
            out.append('let %s = spawn %s(%s, %d)' % (h, f, c, n))
            out.append('let %s = 0' % cnt)
            out.append('let %s = true' % go)
            out.append('while %s {' % go)
            out.append('    let (%s, %s) = %s.recv()' % (m, st, c))
            out.append('    if %s == ChannelStatus.Ok { %s = %s + 1 } else { %s = false }' % (st, cnt, cnt, go))
            out.append('}')
            out.append('let (_, %s) = %s.await()' % (self.fresh('s'), h))
            nv.append((cnt, INT, True))
        else:
            # main produces, the child counts until the close
            pt = self.pick(['channel', 'receiver'])
            self.decls.append('fn %s(ch: %s<%s>) -> int {\n    let c = 0\n    let go = true\n    while go {\n        let (m, st) = ch.recv()\n        if st == ChannelStatus.Ok { c = c + 1 } else { go = false }\n    }\n    return c\n}' % (
                f, pt, self.ts(t)))
            out.append('let %s = channel<%s>(%du)' % (c, self.ts(t), cap))
            out.append('let %s = spawn %s(%s)' % (h, f, c))
            lenv = self.light_env(env)
            for _ in range(n):
                if heavy:
                    out.append('with %s.send => %s' % (c, self.ex(t, d - 1, lenv)))
                else:
                    out.append('let %s = %s.send(%s)' % (self.fresh('s'), c, self.ex(t, d - 1, env)))
            out.append('%s.close()' % c)
            r, s, v = self.fresh('r'), self.fresh('s'), self.fresh('v')
            out.append('let (%s, %s) = %s.await()' % (r, s, h))
            out.append('let %s: int = %s' % (v, self.guard(s, 'ProcessStatus', r, INT, env, d)))
            nv.append((v, INT, True))
        return out, nv

    def s_inbox(self, env):
        d = self.depth - 1
        t = self.pick(LIGHT)
        n = self.r.randint(0, 4)
        cap = self.r.randint(max(n, 1), 5)
        f = self.fresh('ib')
        tx, rx, h = self.fresh('tx'), self.fresh('rx'), self.fresh('h')
        out, nv = [], []
        kind = self.r.randint(0, 2)
        tt = self.ts(t)
        if kind == 0:
            body = ('    let c = 0\n    let i = 0\n    while i < n {\n        let (m, st) = rx.recv()\n'
                    '        if st == ChannelStatus.Ok { c = c + 1 }\n        i = i + 1\n    }\n    return c')
        elif kind == 1:
            body = ('    let c = 0\n    let go = true\n    while go {\n        let (m, st) = rx.recv()\n'
                    '        if st == ChannelStatus.Ok { c = c + 1 } else { go = false }\n    }\n    return c')
        else:
            body = ('    let c = 0\n    foreach i in 0, n {\n        select {\n            m << rx { c = c + 1 }\n'
                    '            _ { c = c + 0 }\n        }\n    }\n    return c')
        self.decls.append('fn %s(rx: inbox<%s>, n: int) -> int {\n%s\n}' % (f, tt, body))
        if self.chance(0.2):
            out.append('let (%s, %s) = inbox<%s>()' % (tx, rx, tt))
            cap = 1
            n = min(n, 1)
        else:
            out.append('let (%s, %s) = inbox<%s>(%du)' % (tx, rx, tt, cap))
        if self.chance(0.2):
            rx2 = self.fresh('rx')
            out.append('let %s = %s' % (rx2, rx))           # the receive end moves
            rx = rx2
        before = self.r.randint(0, n)
        for _ in range(before):
            out.append('let %s = %s.send(%s)' % (self.fresh('s'), tx, self.ex(t, d, env)))
        out.append('let %s = spawn %s(%s, %d)' % (h, f, rx, n))
        if self.oops(0.15):
            out.append('let (%s, %s) = %s.tryRecv()' % (self.fresh('m'), self.fresh('st'), rx))  # TCE inbox
        for _ in range(n - before):
            out.append('let %s = %s.send(%s)' % (self.fresh('s'), tx, self.ex(t, d, env)))
        if kind == 1 or self.chance(0.3):
            out.append('%s.close()' % tx)
        r, s, v = self.fresh('r'), self.fresh('s'), self.fresh('v')
        out.append('let (%s, %s) = %s.await()' % (r, s, h))
        out.append('let %s: int = %s' % (v, self.guard(s, 'ProcessStatus', r, INT, env, d)))
        nv.append((v, INT, True))
        return out, nv

    def s_builder(self, env):
        """`with ch.send` builds a message from lightweight captures; main takes it back."""
        d = self.depth - 1
        t = self.pick(HEAVY + LIGHT[:4])
        c = self.fresh('ch')
        out, nv = [], []
        out.append('let %s = channel<%s>(%du)' % (c, self.ts(t), self.r.randint(1, 3)))
        lenv = self.light_env(env)
        if self.oops(0.15):
            hv = [n for (n, vt, _) in env if not is_light(vt)]
            if hv:
                lenv = env                                   # a heavy capture: TCE34023
        if self.chance(0.5):
            e = 'with %s.send => %s' % (c, self.ex(t, d, lenv))
        else:
            e = 'with %s.send { %s }' % (c, self.block(t, d, lenv, self.r.randint(0, 2)))
        if self.chance(0.5):
            out.append('let %s: ChannelStatus = %s' % (self.fresh('s'), e))
        else:
            out.append(e)
        m, st, v = self.fresh('m'), self.fresh('st'), self.fresh('v')
        out.append('let (%s, %s) = %s.recv()' % (m, st, c))
        out.append('let %s: %s = %s' % (v, self.ts(t), self.guard(st, 'ChannelStatus', m, t, env, d)))
        nv.append((v, t, True))
        return out, nv

    def s_shared(self, env):
        """`shared spawn` and `when`, with scalar captures; `close` before awaiting the owner."""
        d = 2
        senv = self.scalar_env(env)
        kind = self.pick(['arr', 'cell', 'box'])
        mk, s = self.fresh('mk'), self.fresh('sh')
        g = self.globals_env()
        if kind == 'arr':
            self.decls.append('fn %s() -> int[] = [%s]' % (mk, ', '.join(self.ex(INT, 1, g) for _ in range(self.r.randint(1, 3)))))
        elif kind == 'cell':
            self.decls.append('fn %s() -> Cell<int> = new Cell<int>(%s)' % (mk, self.ex(INT, 1, g)))
        else:
            self.decls.append('fn %s() -> Box<int> = {v: %s}' % (mk, self.ex(INT, 1, g)))
        out, nv = ['let %s = shared spawn %s()' % (s, mk)], []
        for _ in range(self.r.randint(1, 4)):
            x = self.fresh('x')
            cap = self.ex(INT, d, senv)
            if self.oops(0.1):
                hv = [n for (n, vt, _) in env if vt[0] == 'arr']
                if hv:
                    cap = '(%s.length as int)' % hv[0]           # an array captured: shared.invalid-capture
            if self.chance(0.55):
                if kind == 'arr':
                    body = self.pick(['%s.push(%s)', '%s[0] = %s']) % (x, cap)
                elif kind == 'cell':
                    body = '%s.put(%s)' % (x, cap)
                else:
                    body = '%s.v = %s' % (x, cap)
                out.append('when %s as %s { %s }' % (s, x, body))
            else:
                v = self.fresh('v')
                if kind == 'arr':
                    f = self.r.randint(0, 2)
                    if f == 0:
                        out.append('let %s: int = when %s as %s => %s[0] + %s' % (v, s, x, x, cap))
                        nv.append((v, INT, True))
                    elif f == 1:
                        out.append('let %s: uint = when %s as %s => %s.length' % (v, s, x, x))
                        nv.append((v, UINT, True))
                    else:
                        out.append('let %s: int[] = when %s as %s => [...%s]' % (v, s, x, x))
                        out.append('%s.push(%s)' % (v, cap))
                        nv.append((v, ('arr', INT), True))
                    if self.oops(0.1):
                        out.append('let %s = when %s as %s => %s' % (self.fresh('v'), s, x, x))  # payload escapes
                elif kind == 'cell':
                    out.append('let %s: int = when %s as %s => %s.get() + %s' % (v, s, x, x, cap))
                    nv.append((v, INT, True))
                else:
                    if self.chance(0.5):
                        out.append('let %s: int = when %s as %s => %s.v' % (v, s, x, x))
                        nv.append((v, INT, True))
                    else:
                        out.append('let %s: Box<int> = when %s as %s => ({v: %s.v})' % (v, s, x, x))
                        out.append('%s.v = %s' % (v, cap))
                        nv.append((v, ('box', INT), True))
        if self.chance(0.65):
            out.append('%s.close()' % s)
            if self.chance(0.6):
                r, st, v = self.fresh('r'), self.fresh('st'), self.fresh('v')
                out.append('let (%s, %s) = %s.p.await()' % (r, st, s))
                read = {'arr': '%s.length as int', 'cell': '%s.get()', 'box': '%s.v'}[kind] % r
                out.append('let %s: int = if %s == ProcessStatus.Ok => %s else 0' % (v, st, read))
                nv.append((v, INT, True))
        return out, nv

    def s_coro(self, env):
        d = self.depth - 1
        out, nv = [], []
        void = self.chance(0.08)
        y = None if void else self.rtype(2)
        nparams = self.r.randint(0, 2)
        params = [self.pick(SCALARS + [('box', INT)]) for _ in range(nparams)]
        pnames = [self.fresh('p') for _ in params]
        sig = ', '.join('%s: %s' % (n, self.ts(p)) for n, p in zip(pnames, params))
        benv = [(n, p, False) for n, p in zip(pnames, params)] + self.globals_env()
        infinite = (not void) and self.chance(0.15)
        lines = []
        nyield = self.r.randint(1, 4)
        if void:
            for _ in range(nyield):
                lines.append('yield')
            lines.append('return')
        elif infinite:
            lines.append('while true {')
            lines.append('    yield %s' % self.ex(y, d - 1, benv))
            lines.append('}')
        else:
            for _ in range(nyield):
                if self.chance(0.3):
                    vt = self.rtype(1)
                    l = self.fresh('l')
                    lines.append('let %s: %s = %s' % (l, self.ts(vt), self.ex(vt, d - 1, benv)))
                    benv = benv + [(l, vt, True)]
                ye = self.ex(y, d - 1, benv)
                if nparams == 1 and self.chance(0.4):
                    cur = self.fresh('cur')
                    lines.append('let %s: %s = yield %s' % (cur, self.ts(params[0]), ye))
                    benv = benv + [(cur, params[0], True)]
                elif nparams == 2 and self.chance(0.4):
                    a, b = self.fresh('cur'), self.fresh('cur')
                    lines.append('let (%s, %s) = yield %s' % (a, b, ye))
                    benv = benv + [(a, params[0], True), (b, params[1], True)]
                else:
                    lines.append('yield %s' % ye)
            lines.append('return %s' % self.ex(y, d - 1, benv))
        rt = 'void' if void else self.ret_ts(y)
        name = self.fresh('co')
        inst = self.fresh('i')
        lam = self.chance(0.2)
        if lam:
            out.append('let %s = coro cfn(%s) -> %s {' % (inst, sig, rt))
            out += ['    ' + l for l in lines]
            out.append('}')
        else:
            self.decls.append('cfn %s(%s) -> %s {\n    %s\n}' % (name, sig, rt, '\n    '.join(lines)))
            if self.chance(0.3):
                ct = 'coro(%s) -> %s' % (sig, rt)
                out.append('let %s: %s = coro %s' % (inst, ct, name))
            else:
                out.append('let %s = coro %s' % (inst, name))
        args = lambda: ', '.join(self.ex(p, d - 1, env) for p in params)
        total = 10 ** 6 if infinite else nyield + 1
        calls = self.r.randint(0, min(total, 4))
        for i in range(calls):
            if void:
                out.append('%s(%s)' % (inst, args()))
            else:
                v = self.fresh('v')
                out.append('let %s: %s = %s(%s)' % (v, self.ts(y), inst, args()))
                if i == calls - 1:
                    nv.append((v, y, True))
        if self.oops(0.1) and not lam:
            out.append('let %s = %s(%s)' % (self.fresh('v'), name, args()))     # direct call: TCE05011
        a = self.fresh('al')
        out.append('let %s: bool = %s.alive' % (a, inst))
        nv.append((a, BOOL, True))
        if not infinite and self.chance(0.4):
            out.append('while %s.alive { %s(%s) }' % (inst, inst, args()))
            out.append('let %s: bool = %s.alive' % (self.fresh('al'), inst))
        if not infinite and not lam and not void and self.chance(0.4):
            j, c, w = self.fresh('i'), self.fresh('c'), self.fresh('w')
            out.append('let %s = coro %s' % (j, name))
            out.append('let %s = 0' % c)
            out.append('foreach %s in %s(%s) { %s = %s + 1 }' % (w, j, args(), c, c))
            nv.append((c, INT, True))
        if not lam and self.chance(0.15):
            # a generic coroutine function, instantiated
            gname = self.fresh('gc')
            gt = y if y is not None else INT
            self.decls.append('cfn %s<T>(x: T) -> T {\n    yield x\n    return x\n}' % gname)
            gi, gv = self.fresh('i'), self.fresh('v')
            out.append('let %s = coro %s<%s>' % (gi, gname, self.ts(gt)))
            out.append('let %s: %s = %s(%s)' % (gv, self.ts(gt), gi, self.ex(gt, d - 1, env)))
            nv.append((gv, gt, True))
        return out, nv

    def s_perm(self, env):
        """const, mut parameters, const views, struct copies, arrays of references, escapes."""
        d = self.depth - 1
        out, nv = [], []
        f = self.r.randint(0, 7)
        if f == 0:
            # mostly copied values: a const reference handed to `new` or a mut slot is refused
            t = self.rtype(2) if self.chance(0.3) else self.pick(SCALARS + [COLOR, SHADE])
            v = self.fresh('k')
            out.append('let const %s: %s = %s' % (v, self.ts(t), self.ex(t, d, env)))
            nv.append((v, t, True))
            if self.oops(0.3) and t[0] == 'box':
                out.append('%s.v = %s' % (v, self.ex(t[1], d, env)))     # write through let const
        elif f == 1:
            b, r, r2 = self.fresh('b'), self.fresh('r'), self.fresh('r')
            out.append('let %s: Box<int> = %s' % (b, self.ex(('box', INT), d, env)))
            out.append('let %s: int = bump(%s, %s)' % (r, b, self.ex(INT, d, env)))
            out.append('let %s: int = %s.v' % (r2, b))
            nv += [(b, ('box', INT), True), (r, INT, True), (r2, INT, True)]
        elif f == 2:
            t = self.rtype(1)
            mf, a, n = self.fresh('mu'), self.fresh('a'), self.fresh('n')
            self.decls.append('fn %s(mut xs: %s[], x: %s) -> uint {\n    xs.push(x)\n    return xs.length\n}' % (
                mf, self.ts(t), self.ts(t)))
            out.append('let %s: %s[] = [%s]' % (a, self.ts(t), self.ex(t, d, env)))
            out.append('let %s: uint = %s(%s, %s)' % (n, mf, a, self.ex(t, d, env)))
            nv += [(a, ('arr', t), True), (n, UINT, True)]
        elif f == 3:
            w, w2, p = self.fresh('w'), self.fresh('w'), self.fresh('p')
            out.append('let %s: const Box<int> = %s' % (w, self.ex(('box', INT), d, env)))
            out.append('let %s: int = peek(%s)' % (p, w))
            out.append('let %s = %s' % (w2, w))
            out.append('let %s: int = %s.v + peek(%s as const Box<int>)' % (self.fresh('p'), w2, self.ex(('box', INT), d, env)))
            if self.oops(0.3):
                out.append('%s.v = 1' % w2)                         # write through a const view
            ca = self.fresh('ca')
            out.append('let %s: const Box<int>[] = [%s]' % (ca, w))
            out.append('%s.push(%s)' % (ca, self.ex(('box', INT), d, env)))
            out.append('let %s: int = %s[0].v' % (self.fresh('p'), ca))
            nv.append((p, INT, True))
        elif f == 4:
            t = self.rtype(2)
            c = self.fresh('cp')
            out.append('let %s: Box<%s> = {...%s}' % (c, self.ts(t), self.rv(self.ex(('box', t), d, env, False))))
            out.append('%s.v = %s' % (c, self.ex(t, d, env)))
            nv.append((c, ('box', t), True))
            a, b = self.rtype(1), self.rtype(1)
            p = self.fresh('cp')
            out.append('let %s: %s = {...%s, a: %s}' % (p, self.ts(('pair', a, b)),
                                                        self.rv(self.ex(('pair', a, b), d, env, False)), self.ex(a, d, env)))
            nv.append((p, ('pair', a, b), True))
        elif f == 5:
            b, a, r = self.fresh('b'), self.fresh('a'), self.fresh('r')
            out.append('let %s: Box<int> = %s' % (b, self.ex(('box', INT), d, env)))
            out.append('let %s: Box<int>[] = [%s, mkBox<int>(%s)]' % (a, b, self.ex(INT, d, env)))
            out.append('%s[0].v = %s' % (a, self.ex(INT, d, env)))
            out.append('%s[-1].v = %s' % (a, self.ex(INT, d, env)))
            out.append('%s.push(%s)' % (a, b))
            out.append('let %s: int = %s.v' % (r, b))
            nv += [(a, ('arr', ('box', INT)), True), (r, INT, True)]
        elif f == 6:
            b, h, r = self.fresh('b'), self.fresh('hd'), self.fresh('r')
            out.append('let %s: Box<int> = %s' % (b, self.ex(('box', INT), d, env)))
            out.append('let %s = new Hold<Box<int>>(%s)' % (h, b))
            out.append('%s.get().v = %s' % (h, self.ex(INT, d, env)))
            out.append('let %s: int = %s.v' % (r, b))
            nv.append((r, INT, True))
        else:
            # a parameter written without `mut`
            t = self.rtype(1)
            pf = self.fresh('pf')
            if self.oops(0.5):
                self.decls.append('fn %s(b: Box<%s>, x: %s) -> void { b.v = x }' % (pf, self.ts(t), self.ts(t)))
            else:
                self.decls.append('fn %s(mut b: Box<%s>, x: %s) -> void { b.v = x }' % (pf, self.ts(t), self.ts(t)))
            b = self.fresh('b')
            out.append('let %s: Box<%s> = %s' % (b, self.ts(t), self.ex(('box', t), d, env)))
            out.append('%s(%s, %s)' % (pf, b, self.ex(t, d, env)))
            nv.append((b, ('box', t), True))
        return out, nv

    def s_ops(self, env):
        """Operators on a class, through interfaces and a bounded generic; struct joins."""
        d = self.depth - 1
        v, w = self.fresh('vc'), self.fresh('vc')
        out = ['let %s: Vec = %s' % (v, self.build(VEC, d, env, True))]
        nv = [(v, VEC, True)]
        for _ in range(self.r.randint(1, 5)):
            f = self.r.randint(0, 11)
            if f == 0:
                out.append('%s[%s] = %s' % (v, self.pick(['0u', '1u', '0']), self.ex(INT, d, env)))
            elif f == 1:
                n = self.fresh('n')
                out.append('let %s: int = %s[-%s] + %s[%s]' % (n, v, self.pick(['1u', '2u', '1']), v, self.pick(['0u', '1'])))
                nv.append((n, INT, True))
            elif f == 2:
                n = self.fresh('n')
                out.append('let %s: int = %s(%s)' % (n, v, self.ex(INT, d, env)))
                nv.append((n, INT, True))
            elif f == 3:
                out.append(self.pick(['%s++', '++%s', '%s--' if self.oops(0.3) else '%s++']) % v)
            elif f == 4:
                n = self.fresh('vc')
                out.append('let %s: Vec = %s' % (n, self.pick(['%s++', '++%s']) % v))
                nv.append((n, VEC, True))
            elif f == 5:
                n = self.fresh('s')
                out.append('let %s: string = #%s' % (n, v))
                nv.append((n, STR, True))
            elif f == 6:
                n = self.fresh('vc')
                out.append('let %s: Vec = %s + %s * %s - (-%s)' % (n, v, self.paren(self.ex(VEC, d, env)), self.ex(INT, 1, env), v))
                nv.append((n, VEC, True))
            elif f == 7:
                ix, n = self.fresh('ix'), self.fresh('n')
                out.append('let %s: IxCall = %s' % (ix, v))
                out.append('let %s: int = %s[0u] + %s(%s) + useIx<IxCall>(%s)' % (n, ix, ix, self.ex(INT, d, env), ix))
                nv.append((n, INT, True))
            elif f == 8:
                sh, n, q = self.fresh('sh'), self.fresh('s'), self.fresh('vc')
                out.append('let %s: Shown = %s' % (sh, v))
                out.append('let %s: string = #%s' % (n, sh))
                out.append('let %s: Vec = %s + %s' % (q, sh, v))
                nv += [(n, STR, True), (q, VEC, True)]
            elif f == 9:
                # B.4: `++` at the start of a line begins a statement
                t = self.fresh('vc')
                out.append('let %s = %s' % (t, v))
                out.append('++%s' % v)
                nv.append((t, VEC, True))
            elif f == 10:
                j, jb, jw = self.fresh('j'), self.fresh('b'), self.fresh('s')
                bw = 'BoxW'
                if self.chance(0.1):
                    # a generic struct instance as a join member
                    bw = self.fresh('GBoxW')
                    self.decls.append('type %s = Box<int> & { w: string }' % bw)
                out.append('let %s: %s = {v: %s, w: %s}' % (j, bw, self.ex(INT, d, env), self.ex(STR, d, env)))
                out.append('let %s: Box<int> = %s' % (jb, j))
                out.append('let %s: string = %s.w' % (jw, j))
                nv += [(jb, ('box', INT), True), (jw, STR, True)]
            else:
                rk, kk = self.fresh('rk'), self.fresh('k')
                out.append('let %s: RedKN = {k: "red", n: %s, z: %s}' % (rk, self.ex(INT, d, env), self.ex(INT, d, env)))
                out.append('let %s: Color = %s.k' % (kk, rk))
                if self.oops(0.3):
                    out.append('let %s: KN = %s' % (self.fresh('k'), rk))   # the override changed k's type
                nv.append((kk, COLOR, True))
        return out, nv

    def s_destr(self, env):
        """Destructuring with rests, struct literals with spreads."""
        d = self.depth - 1
        out, nv = [], []
        f = self.r.randint(0, 4)
        if f == 0:
            t = self.rtype(2)
            n = self.r.randint(2, 4)
            a, r = self.fresh('a'), self.fresh('rs')
            ann = ': %s[]' % self.ts(t) if (not self.infer_safe(t) or self.chance(0.5)) else ''
            items = ', '.join(self.ex(t, d, env) for _ in range(n))
            names = [a, '_'] + ([self.fresh('a')] if n > 2 and self.chance(0.5) else [])
            out.append('let [%s, ...%s]%s = [%s]' % (', '.join(names), r, ann, items))
            nv.append((a, t, True))
            if n > len(names):
                nv.append((r, ('arr', t), True))     # indexed later: only when not empty
            if len(names) == 3:
                nv.append((names[2], t, True))
        elif f == 1:
            t = self.rtype(2)
            a, b = self.fresh('a'), self.fresh('a')
            out.append('let [%s, %s] = two<%s>(%s, %s)' % (a, b, self.ts(t), self.ex(t, d, env), self.ex(t, d, env)))
            nv += [(a, t, True), (b, t, True)]
        elif f == 2:
            a, b = self.rtype(1), self.rtype(1)
            x, r, y = self.fresh('x'), self.fresh('rs'), self.fresh('y')
            pe = self.ex(('pair', a, b), d, env, False)
            if self.chance(0.5):
                out.append('let {a: %s, ...%s} = %s' % (x, r, pe))
                out.append('let %s: %s = %s.b' % (y, self.ts(b), r))
            else:
                out.append('let {b: %s, a: %s} = %s' % (y, x, pe))
            nv += [(x, a, True), (y, b, True)]
        elif f == 3:
            t = self.rtype(2)
            x = self.fresh('x')
            out.append('let {v: %s} = %s' % (x, self.ex(('box', t), d, env, False)))
            nv.append((x, t, True))
        else:
            t = self.rtype(1)
            x, e = self.fresh('sp'), self.fresh('e')
            out.append('let %s = {...%s, extra: %s}' % (x, self.rv(self.ex(('box', t), d, env, False)), self.ex(INT, d, env)))
            out.append('let %s: int = %s.extra' % (e, x))
            if self.oops(0.2):
                out.append('let %s = {...%s, extra: "s"}' % (self.fresh('sp'), x))   # override changes type
            nv.append((e, INT, True))
        return out, nv

    def stmt2(self, env):
        fs = [self.s_proc] * 3 + [self.s_chan] * 3 + [self.s_pipe] * 2 + [self.s_inbox] * 2 + \
             [self.s_builder] * 2 + [self.s_shared] * 2 + [self.s_coro] * 3 + [self.s_perm] * 3 + \
             [self.s_ops] * 2 + [self.s_destr] * 2
        return self.pick(fs)(env)

    def split_lines(self, body):
        """B.4: continue some statements on the next line, after `=` or a binary operator,
        or before a `.`; a line starting with `(` begins a new statement."""
        out = []
        for line in body:
            stripped = line.lstrip(' ')
            ind = line[:len(line) - len(stripped)]
            if not stripped.startswith('let ') or self.r2.random() > 0.2:
                out.append(line)
                continue
            f = self.r2.randint(0, 3)
            if f == 0 and ' = ' in stripped:
                i = stripped.index(' = ')
                out.append(ind + stripped[:i + 2])
                out.append(ind + '    ' + stripped[i + 3:])
            elif f == 1:
                cuts = [i for i in range(len(stripped)) for op in (' + ', ' * ', ' && ', ' || ', ' ?? ')
                        if stripped.startswith(op, i)]
                if cuts:
                    i = self.r2.choice(cuts)
                    j = stripped.index(' ', i + 1)
                    out.append(ind + stripped[:j])
                    out.append(ind + '        ' + stripped[j + 1:])
                else:
                    out.append(line)
            elif f == 2:
                m = re.search(r'[\w)]\.(get\d*\(\)|v|a|b|n|extra)$', stripped)
                if m and ' = ' in stripped[:m.start()]:
                    out.append(ind + stripped[:m.start() + 1])
                    out.append(ind + '    ' + stripped[m.start() + 1:])
                else:
                    out.append(line)
            else:
                out.append(line)
                out.append(ind + '(fn(x: int) -> int = x + 1)(%d)' % self.r2.randint(0, 9))
        return out

    def program(self):
        self.globals = []
        gl = []
        for _ in range(self.r.randint(0, 2)):
            t = self.pick([INT, STR, UINT, BOOL, F64])
            n = self.fresh('G')
            vis = 'local ' if self.maybe2(0.3) else ''
            gl.append('let %sconst %s: %s = %s' % (vis, n, self.ts(t), self.ex(t, 1, [])))
            self.globals.append((n, t))
        env = self.globals_env()
        body = []
        for _ in range(self.size):
            if self.maybe2(0.45):
                stmts, newvars = self.in_r2(self.stmt2, env)
                body += stmts
                env = env + newvars
            stmts, newvars = self.stmt(env)
            body += stmts
            env = env + newvars
        if self.oops(0.5):
            # write a variable a lambda captured
            body.append('let %s = 1' % 'cz')
            body.append('let %s = fn(x: int) -> int { cz = x  return x }' % self.fresh('v'))
        if self.new:
            body = self.split_lines(body)
        body.append('return 0')
        out = ['// compiler-fuzz program (gen.py); broken mode: %s' % ('on' if self.bad else 'off')]
        if self.new:
            out.append(IMPORTS2)
        out.append(PRELUDE.rstrip('\n'))
        if self.new:
            out.append(PRELUDE2.rstrip('\n'))
        out += gl
        out += ['type %s = %s' % (n, sp) for sp, n in self.aliases.items()]   # FnT2<T> = …T…
        out += self.decls
        out.append('fn main() -> int {')
        for line in body:
            out.append('    ' + line)
        out.append('}')
        return '\n'.join(out) + '\n'


def main():
    if len(sys.argv) < 2:
        sys.stderr.write('usage: gen.py SEED [SIZE]\n')
        return 64
    seed = int(sys.argv[1])
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    sys.setrecursionlimit(20000)
    sys.stdout.write(Gen(seed, size).program())
    return 0


if __name__ == '__main__':
    sys.exit(main())
