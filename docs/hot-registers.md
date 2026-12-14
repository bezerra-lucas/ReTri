# Hot register cache (`--hot-regs`)

The generated code keeps the guest's state in `Cpu *c` (`c->x[n]`, `c->sp`, `c->nzcv`, `c->v[]`) and reads and writes it
at every instruction. `--hot-regs FILE` (or `LARECOMP_HOT_REGS=FILE`, which the generator inside the app reads too)
keeps the `x` registers a hot function uses in local variables instead, and writes them back only where something
outside the function can see the context. It is off by default: without the switch the generator writes exactly the C
it did before (checked byte for byte by `tools/test_hot_regs.py check`).

`FILE` is a hot function list in the `runtime/gamebuild.c` format (`main <hex offset>` / `sdk <hex offset>`, the offset
from the module's base; a bare address is absolute), e.g. `tools/hot_functions_eow_v1_0_1.txt`. Only functions in the
list get the cache; the build already compiles those at `-O1` and the rest with `optnone` (see
[runtime/gamebuild.c](../runtime/gamebuild.c)).

```
make gen GEN=generated-hot GAME=eow LARECOMP_HOT_REGS=$PWD/tools/hot_functions_eow_v1_0_1.txt
make GEN=generated-hot GAME=eow            # build and validate
```

## What it does

For one function, with `c_x5` standing for `c->x[5]`:

```c
void f_7000000400(Cpu *c) {
    FN_ENTER(0x7000000400ull);
    uint64_t c_x5 = c->x[5];                     /* (a) loaded at the function's entry */
    uint64_t c_x6 = c->x[6];
L_7000000400:;
    c_x5 = (uint64_t)(c_x6 + 0x10ull);           /* the body works on the locals */
    ...;
    c->x[5] = c_x5;                              /* (b) written back before a call */
    c->x[6] = c_x6;
    c->x[30] = 0x7000000418ull; f_7000000500(c);
    c_x5 = c->x[5];                              /* (c) and reloaded after it: the callee may have changed them */
    c_x6 = c->x[6];
    ...;
    c->x[5] = c_x5;                              /* (d) written back before the return */
    c->x[6] = c_x6;
    return;
}
```

* (a) the entry load, (b) a store before every `bl` / `blr` / `rt_svc` (and every call out of the module through
  `rt_dispatch`) and before a return or a branch out of the function (a tail call), (c) a reload after every call,
  (d) a store before every return.
* `c->x[30]` (the link register) and `c->x[29]` (the frame pointer the runtime walks for a backtrace) are never
  cached. Every call writes x30, and the value it sets has to be in the context for the callee; x29 is what
  `runtime/kernel.c` walks guest frames with when it prints one, so it stays current too.
* A register is only kept when it pays for the sync: `refs > 2 * (1 + stores + calls)` (its entry load, a store at each
  sync point, a reload after each call), at least twice, and at most the 8 most-used registers of the function
  (`HOT_MIN_REFS`, `HOT_MAX_REGS` in `tools/gen.py`; the C++ generator in `runtime/gen/module.cpp` has the same
  numbers). Functions where no register gets over the bar are left exactly as they were.

## The subset it is safe with

A function gets the cache only when all of these hold:

* it is in the hot list and not `optnone` (`gen.OPTNONE`, the two functions too big to optimise);
* it has no inline asm (`asm_`): the asm text names `c->x[n]` itself;
* no hook site (`rt_hook`) and no hand-written patch: both are C that reads and writes `c->x` directly;
* no trap (`rt_udf`, `rt_brk`, an unsupported instruction) and no `br`: a `br` drops into the label dispatcher at the
  end of the function, which jumps back into the body, and a trap never writes the context back.

Within such a function the emitted body is the only writer of `c->x`, which is what makes the cache a pure local
rewrite: the context can only change where we store it, and every point that can run other code (a guest call, an HLE
call through `rt_dispatch`, a syscall, a return, a tail call) stores the locals first. The guest's only way into a
function is its entry (`rt_dispatch` looks the address up in the function table and calls `f_<address>`, the labels are
`goto` targets inside one function only), so no branch target needs a store of its own.

`c->sp`, `c->nzcv`, `c->pc` and the vector registers stay in the context: the flags are read and written by inline
helpers and macros that take `c` (`logic64`, `COND_EQ`, `MKFLAGS`, ...), `sp` is left for a later step, and the vector
registers are 128-bit values the SIMD helpers take by index.

## Cost

Measured on EoW 1.0.1 (main + sdk, `--simd c`, x86-64, clang 19, `-O1 -fno-strict-aliasing`, the build's flags):

* generation: main 17.6 s -> 18.3 s for the same 228,773 functions (the pass is a few lines per function); sdk 3.5 s ->
  3.6 s (fresh output trees; the time is mostly reading the NSO and writing 1.2 GB). The C itself grows 0.33% (main) /
  0.03% (sdk) in bytes: the declaration and the sync lines.
* 9,059 functions cache 12,906 registers (main: 8,841 / 12,426; sdk: 218 / 480), 3.9% of the functions.
* the generated C of the cached functions is 5.8% fewer x86-64 instructions in a 3,000-function sample (2,849 smaller,
  89 larger, 62 the same; the largest regressions are two giant SIMD-heavy functions where one live local changed the
  register allocator's outcome by 11-15%). A function that is not cached is byte-identical.
* compile time and code size outside the cached functions do not change; the extra work is the entry loads and the
  stores/reloads at calls.

Whether that shows up as a frame-time win has to be measured in the game (`LARECOMP_FNPROF` or the frame-time
overlay): the cache mainly removes reloads of `c->x` that the compiler cannot keep in a register across guest memory
stores (`-fno-strict-aliasing` makes every `ST64` a possible write to `*c`).

## Tests

* `tools/test_hot_regs.py check OLD NEW`: proves function by function that the new C is exactly the old C plus the
  cache (entry loads, stores before every call/return/tail, reloads after every call, `c->x[n]` -> `c_xN`), and that no
  transformed function has asm, a hook, a patch, a trap or a `br`. `run LASGEN GAME` generates both ways, checks them
  and compares the C++ generator with `tools/gen.py`.
* `tools/test_gen_cpp.py build/lasgen <extracted> --game eow --hot-regs tools/hot_functions_eow_v1_0_1.txt`: the
  Python reference and the C++ generator must write the same C with the cache on as without it.
