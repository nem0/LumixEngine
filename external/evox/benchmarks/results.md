# Benchmark results

Single-run wall-clock times of the Evox bytecode interpreter and selective x64
baseline JIT against reference ports of the same benchmarks in Node.js and
native C. All ports are structurally equivalent (same fixed-size data, same loop
shapes, same single workload per run) and every runtime produces bit-identical
results.

Ports of the [bolt benchmarks](https://github.com/Beariish/bolt/tree/main/benchmarks).

## Environment

- CPU: Intel Core i5-13600KF
- OS: Windows 11 Home
- evoxc: release build (`build.bat release`, MSVC 19.51, `/O2`; VM = `evoxc --no-jit`, JIT = selective x64 baseline JIT)
- Node.js: v24.13.0 (V8 JIT; jitless = `node --jitless`, Ignition interpreter only)
- Lua: 5.4.2 (interpreter, built from lua.org source with `cl /O2` into `../build/lua`)
- C: MSVC 19.51, `cl /O2`

Measured 2026-08-24 (evoxc VM, evoxc JIT, and C `/O2` updated 2026-12-08). Times are the minimum of 5 runs.

## Results

| Benchmark | Workload | Result | evoxc (VM) | evoxc (JIT) | lua 5.4 | node --jitless | node | C /O2 |
|---|---|---|---:|---:|---:|---:|---:|---:|
| recursion | fib(30) | 832040 | 15.22 ms | 1.88 ms | 31 ms | 43.40 ms | 5.06 ms | 2.07 ms |
| mandel | 256x256, 255 iters | 1694719 | 33.81 ms | 3.45 ms | 96 ms | 129.08 ms | 6.24 ms | 3.30 ms |
| fannkuch | n=9 | 30 | 121.20 ms | 18.42 ms | 179 ms | 257.76 ms | 17.41 ms | 15.77 ms |
| nbodies | 500k steps | -0.169097 | 287.48 ms | 21.24 ms | 916 ms | 1237.79 ms | 33.02 ms | 16.56 ms |

Relative to evoxc (JIT) (higher = faster than evoxc JIT):

| Benchmark | evoxc (VM) | lua 5.4 | node --jitless | node | C /O2 |
|---|---:|---:|---:|---:|---:|
| recursion | 0.12x | 0.06x | 0.04x | 0.37x | 0.91x |
| mandel | 0.10x | 0.04x | 0.03x | 0.55x | 1.05x |
| fannkuch | 0.15x | 0.10x | 0.07x | 1.06x | 1.17x |
| nbodies | 0.07x | 0.02x | 0.02x | 0.64x | 1.28x |

## Bytecode instruction counts

Counts from disassembly of the benchmark programs:

| Benchmark | Evox | Lua 5.4 | Node.js V8 |
|---|---:|---:|---:|
| recursion | 13 | 44 | 73 |
| mandel | 75 | 124 | 165 |
| fannkuch | 75 | 147 | 207 |
| nbodies | 372 | 471 | 628 |

Evox counts are executable instructions from `evoxc --dump-bytecode`; Lua
counts are instructions from `luac -l`. Node.js counts include the benchmark's
top-level script and user-defined functions, excluding Node.js internal code.

## Graphs

### Runtime (lower is better)

Each chart uses the same engine order: evoxc VM, evoxc JIT, Lua 5.4, Node.js
jitless, Node.js JIT, and C `/O2`.

```mermaid
xychart-beta
    title "recursion: fib(30)"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 50
    bar [15.2, 1.9, 31, 43, 5.1, 2.1]
```

```mermaid
xychart-beta
    title "mandel"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 160
    bar [33.8, 3.4, 96, 129, 6.2, 3.3]
```

```mermaid
xychart-beta
    title "fannkuch"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 300
    bar [121.2, 18.4, 179, 258, 17.4, 15.8]
```

```mermaid
xychart-beta
    title "nbodies"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 1300
    bar [287.5, 21.2, 916, 1238, 33.0, 16.6]
```

## Reproducing

```
run.bat            evoxc (builds release evoxc.exe first)
run_lua.bat        lua (../build/lua/lua54.exe, falls back to PATH)
run_js.bat         node
run_js_jitless.bat node --jitless
run_c.bat          C (compiles with cl /O2 into ../build/bench_c)
```
