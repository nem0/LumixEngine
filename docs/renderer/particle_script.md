# Particle Scripts

Particle systems are scripted in [Evox](../evox.md) (see the [language reference](https://github.com/nem0/evox/blob/master/reference.md)). The asset compiler compiles each script to bytecode, and the engine runs it on the CPU. On supported targets (x64) the bytecode is JIT-compiled to native code, and elsewhere it is interpreted.

The API is in `engine/scripts/core/particles.evox`. The demo has more examples in `demo/maps/particles/*.ptx`.

## File Extension

Particle scripts use the `.ptx` extension. A script can import other Evox files, e.g. `import "core:particles"` or a shared file of your own.

## Basic Structure

A `.ptx` file declares each emitter as a global made with `emitter(Particle, Input, Output, descriptor)`:

```cpp
import "core:particles"
import "core:vec3"
import "core:vec4"

// per-particle data, only accessed by the script
struct Spark {
	pos : Vec3;
	t : f32;
}

var sparks = emitter(Spark, NoInput, BuiltinOut, {
	.draw = material("/maps/particles/spark.mat"),
	.spawn = rate(10.0),
	// called for each new particle
	.emit = fn(p : *Spark, input : NoInput, ctx : *Context) : void {
		p.t = 0.0;
		p.pos = ctx.sphere(1.0);
	},
	// called every frame, returning false kills the particle
	.update = fn(p : *Spark, ctx : *Context) : bool {
		p.t += ctx.time_delta;
		return p.t < 1.0;
	},
	// writes the data the material's shader reads
	.output = fn(p : *const Spark, o : *BuiltinOut, ctx : *Context) : void {
		o.position = p.pos;
		o.scale = 0.1 * (1.0 - p.t);
		o.color = { 1.0, 0.5, 0.0, 1.0 };
		o.rot = 0.0;
		o.frame = 0.0;
		o.emission = 10.0;
	},
});
```

One file can declare several emitters. The engine finds them by their type, in declaration order, and that order is the `emitter_index` used by `emitRibbons` and `killRibbon`.

The descriptor is a compile-time value, so the compiler calls the particle functions directly and can inline them into the emitter's loops. Use `def` (an alias of `comptime`) for constants:

```cpp
def G = 9.8;
```

## The Three Types

- **Particle** (`P`) is a struct holding per-particle data. Fields can be of any type.
- **Input** (`In`) is the data passed when another emitter emits into this one, see [Emitting From Another Emitter](#emitting-from-another-emitter). Use `NoInput` if nothing emits into it.
- **Output** (`O`) is written once per particle in `output`. It is the vertex data the emitter's material reads, so its fields must be `f32`, `Vec3` or `Vec4`.
  - `BuiltinOut` is read by the built-in sprite shader (`shaders/materials/particles.hlsl`): `position`, `scale`, `color`, `rot`, `frame` and `emission`.
  - `BuiltinRibbonOut` is read by the built-in ribbon shader (`shaders/materials/ribbon.hlsl`): `position`, `scale`, `color` and `emission`.
  - For a custom shader, or for meshes, declare your own struct. For example, mesh particles write `rot_lod : Vec4` and `pos_scale : Vec4` (see `demo/maps/particles/mesh_particle.ptx`).

## Emitter Descriptor

| Field | Type | Meaning |
|---|---|---|
| `draw` | `Draw` | what the emitter draws |
| `spawn` | `Spawn` | when the emitter emits particles on its own |
| `emit` | `fn(*P, In, *Context) : void` | initializes a new particle |
| `update` | `fn(*P, *Context) : bool` | updates a particle; `false` kills it |
| `output` | `fn(*const P, *O, *Context) : void` | writes the particle's output |

### Draw

- `material(path)`: sprites drawn with a material.
- `mesh(path)`: instances of a model drawn with the model's material.
- `ribbons(path, max_ribbons, max_length, init_ribbons)`: particles connected into flat strips.
- `tubes(path, segments, max_ribbons, max_length, init_ribbons)`: ribbons that the material's shader draws as tubes with `segments` sides.

Positions are in the entity's space by default. Materials with `define "WORLD_SPACE"` (e.g. `demo/maps/particles/world_space_particle.mat`) treat them as world-space positions, in which case use `ctx.entity_position` to emit particles at the entity.

### Spawn

- `burst(count)`: emits `count` particles when the particle system starts.
- `rate(per_second)`: emits continuously.
- `onMove(distance)`: emits one particle each time the entity moves `distance`.
- `noSpawn()`: never emits on its own, only when another emitter emits into it.

`Spawn` is a struct with the fields `init_emit_count`, `emit_per_second` and `emit_move_distance`, so you can also combine these, e.g. `{ 10, 5.0, 0.0 }`.

## Context

Every particle function gets `ctx : *Context`:

- `time_delta`: frame time in seconds
- `total_time`: time since the particle system started. In `emit`, particles emitted in the same frame are spread `emit_time_step` apart.
- `emit_index`: index of the particle among all particles the emitter has emitted (in a ribbon emitter, among the points of that ribbon). Valid in `emit`.
- `ribbon_index`: the ribbon the point belongs to, in ribbon emitters
- `entity_position`: world position of the particle system's entity

## Built-in Functions

These take the context as their first argument, so call them as methods: `ctx.random(0.0, 1.0)`.

- `random(ctx, from, to) : f32`: uniform random number.
- `sphere(ctx, r) : Vec3`: random point on a sphere of radius `r`.
- `global(ctx, Globals) : Globals`: the particle system's globals, see [Globals](#globals).
- `emit(ctx, target, input)`: emits into another emitter.
- `meshVertexCount(ctx)` and `meshVertex(ctx, index)`: vertices of the first mesh of the entity's model. Skinned models give the vertices in their current pose.
- `spline(ctx, t) : Vec3`: point of the entity's spline at `t` (0 is the start, 1 the end).

These are free functions:

- `noise(p : f32) : f32`: smooth 1D value noise, roughly in [-2.4, 2.4].
- `curve(keys, values, t) : f32`: piecewise linear interpolation between `(keys[i], values[i])` pairs. `keys` must ascend.
- `gradient(keys, values, t) : Vec4`: `curve` for colors.

You can also use anything else from Evox, e.g. `import "std:math" as math` for `math.sin` and `math.pi`, or your own functions.

## Emitting From Another Emitter

An emitter can emit particles into another emitter, passing an input value. The target emits `spawn.init_emit_count` particles, so its `spawn` is typically `burst(n)`.

```cpp
struct SparkInput { pos : Vec3; col : Vec3; }

var explosion = emitter(Spark, SparkInput, BuiltinOut, {
	.draw = material("/maps/particles/explosion.mat"),
	.spawn = burst(100),
	.emit = fn(p : *Spark, input : SparkInput, ctx : *Context) : void {
		p.pos = input.pos;
		p.col = input.col;
		p.vel = ctx.sphere(10.0);
	},
	// ...
});

var rockets = emitter(Rocket, NoInput, BuiltinOut, {
	// ...
	.update = fn(p : *Rocket, ctx : *Context) : bool {
		p.t += ctx.time_delta;
		if p.t > 1.5 {
			ctx.emit(explosion, SparkInput { p.pos, { 1.0, 0.0, 0.0 } });
			return false;
		}
		return true;
	},
});
```

Only ribbon emitters can emit into a ribbon emitter.

## Ribbons

A ribbon emitter (`.draw = ribbons(...)`) connects its particles into strips. Each ribbon holds at most `max_length` points. Once a ribbon is full, each new point replaces its oldest one.

- `spawn` emits into every ribbon, and `burst` gives each new ribbon its first points.
- `update` returning `false` expires a point only if all points older than it expire too, so a ribbon shortens from its tail.
- `init_ribbons` ribbons are created when the particle system starts. Scripts create and remove others with `ParticleEmitter.emitRibbons(emitter_index, count)` and `ParticleEmitter.killRibbon(emitter_index, ribbon_index)`.

See `demo/maps/particles/ribbons.ptx` and `lightning.ptx`.

## Globals

The optional `struct Globals` in a `.ptx` holds per-instance values that can be set from outside the particle system. Its fields must be `f32`, `Vec3` or `Vec4`.

```cpp
struct Globals { attractor : Vec3; }

// in a particle function
const attractor = ctx.global(Globals).attractor;
```

Set them from an Evox script with `import "core:renderer/particle_emitter"`:

```cpp
if const emitter = entity.particleEmitter() {
	const id = emitter.getGlobalID("attractor");
	emitter.setVec3Global(id, { 0.0, 1.0, 0.0 });
}
```

`setFloatGlobal` and `setVec4Global` set the other field types.

## Threading

Particle functions of one particle system may run on several threads at once. Keep all state in the particle, and use `ctx.random` instead of `core:random`, since `ctx.random` keeps its state in the context.

## Editor Features

The particle script editor provides:
- Syntax highlighting
- Autocomplete
- Real-time preview, reloaded when the script is saved
- Play/pause/step/reset controls
- A popup that edits the preview's globals
- Info about each emitter: particle count, particle size, output size and ribbons
