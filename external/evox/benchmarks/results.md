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

Measured 2026-12-20 with self-hosted `evoxc`, pinned to P-core 0. Times are the minimum of 5 runs.

## Results

| Benchmark | Workload | Result | evoxc (VM) | evoxc (JIT) | lua 5.4 | node --jitless | node | C /O2 |
|---|---|---|---:|---:|---:|---:|---:|---:|
| recursion | fib(30) | 832040 | 24.19 ms | 2.73 ms | 36 ms | 46.70 ms | 6.41 ms | 2.73 ms |
| mandel | 256x256, 255 iters | 1694719 | 50.76 ms | 4.21 ms | 103 ms | 140.01 ms | 7.37 ms | 3.92 ms |
| fannkuch | n=9 | 30 | 190.87 ms | 17.89 ms | 199 ms | 276.64 ms | 20.18 ms | 18.84 ms |
| nbodies | 500k steps | -0.169097 | 497.71 ms | 25.02 ms | 1111 ms | 1329.30 ms | 35.77 ms | 20.90 ms |

Relative to evoxc (JIT) (higher = faster than evoxc JIT):

| Benchmark | evoxc (VM) | lua 5.4 | node --jitless | node | C /O2 |
|---|---:|---:|---:|---:|---:|
| recursion | 0.11x | 0.08x | 0.06x | 0.43x | 1.00x |
| mandel | 0.08x | 0.04x | 0.03x | 0.57x | 1.07x |
| fannkuch | 0.09x | 0.09x | 0.06x | 0.89x | 0.95x |
| nbodies | 0.05x | 0.02x | 0.02x | 0.70x | 1.20x |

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
    bar [24.2, 2.7, 36, 46.7, 6.4, 2.7]
```

```mermaid
xychart-beta
    title "mandel"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 160
    bar [50.8, 4.2, 103, 140.0, 7.4, 3.9]
```

```mermaid
xychart-beta
    title "fannkuch"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 300
    bar [190.9, 17.9, 199, 276.6, 20.2, 18.8]
```

```mermaid
xychart-beta
    title "nbodies"
    x-axis [vm, jit, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 1400
    bar [497.7, 25.0, 1111, 1329.3, 35.8, 20.9]
```

## Reproducing

```
run.bat            evoxc (builds release evoxc.exe first)
run_lua.bat        lua (../build/lua/lua54.exe, falls back to PATH)
run_js.bat         node
run_js.bat --jitless node --jitless
run_c.bat          C (compiles with cl /O2 into ../build/bench_c)
```
