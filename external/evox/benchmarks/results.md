# Benchmark results

Single-run wall-clock times of the Evox bytecode interpreter against
reference ports of the same benchmarks in Node.js and native C. All ports are
structurally equivalent (same fixed-size data, same loop shapes, same single
workload per run) and every runtime produces bit-identical results.

Ports of the [bolt benchmarks](https://github.com/Beariish/bolt/tree/main/benchmarks).

## Environment

- CPU: Intel Core i5-13600KF
- OS: Windows 11 Home
- evoxc: release build (`build.bat release`, MSVC 19.51, `/O2`)
- Node.js: v24.13.0 (V8 JIT; jitless = `node --jitless`, Ignition interpreter only)
- Lua: 5.4.2 (interpreter, built from lua.org source with `cl /O2` into `../build/lua`)
- C: MSVC 19.51, `cl /O2`

Measured 2026-08-24 (evoxc updated 2026-12-04). Times are the minimum of 5 runs.

## Results

| Benchmark | Workload | Result | evoxc | lua 5.4 | node --jitless | node | C /O2 |
|---|---|---|---:|---:|---:|---:|---:|
| recursion | fib(30) | 832040 | 16.68 ms | 31 ms | 43.40 ms | 5.06 ms | 2.63 ms |
| mandel | 256x256, 255 iters | 1694719 | 25.21 ms | 96 ms | 129.08 ms | 6.24 ms | 3.82 ms |
| fannkuch | n=9 | 30 | 95.08 ms | 179 ms | 257.76 ms | 17.41 ms | 17.48 ms |
| nbodies | 500k steps | -0.169097 | 269.31 ms | 916 ms | 1237.79 ms | 33.02 ms | 19.58 ms |

Relative to evoxc (higher = faster than evoxc):

| Benchmark | lua 5.4 | node --jitless | node | C /O2 |
|---|---:|---:|---:|---:|
| recursion | 0.5x | 0.4x | 3.3x | 6.3x |
| mandel | 0.3x | 0.2x | 4.0x | 6.6x |
| fannkuch | 0.5x | 0.4x | 5.5x | 5.4x |
| nbodies | 0.3x | 0.2x | 8.2x | 13.8x |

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

Each chart uses the same engine order: evoxc, Lua 5.4, Node.js jitless,
Node.js JIT, and C `/O2`.

```mermaid
xychart-beta
    title "recursion: fib(30)"
    x-axis [evoxc, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 50
    bar [17, 31, 43, 5.1, 2.6]
```

```mermaid
xychart-beta
    title "mandel"
    x-axis [evoxc, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 160
    bar [25, 96, 129, 6.2, 3.8]
```

```mermaid
xychart-beta
    title "fannkuch"
    x-axis [evoxc, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 300
    bar [95, 179, 258, 17.4, 17.5]
```

```mermaid
xychart-beta
    title "nbodies"
    x-axis [evoxc, lua, jitless, node, C]
    y-axis "milliseconds" 0 --> 1300
    bar [269, 916, 1238, 33.0, 19.6]
```

## Reproducing

```
run.bat            evoxc (builds release evoxc.exe first)
run_lua.bat        lua (../build/lua/lua54.exe, falls back to PATH)
run_js.bat         node
run_js_jitless.bat node --jitless
run_c.bat          C (compiles with cl /O2 into ../build/bench_c)
```
