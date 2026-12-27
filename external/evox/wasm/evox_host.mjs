// The host side of a module built with `evoxc build --kind wasm`, for Node and browsers.
//
//   node evox_host.mjs program.wasm [args...]
//
//   import { instantiate } from "./evox_host.mjs";
//   const program = await instantiate(bytes, { imports: { env: { ... } } });
//   program.run();                 // main, if the script has one
//   program.exports.my_function(); // any `export fn`

export class EvoxAbort extends Error {
	constructor() { super("evox program aborted"); }
}

// C printf("%.*g"), what std:mem format_f64 does in executables
function formatG(value, digits) {
	if (Number.isNaN(value)) return "nan";
	if (!Number.isFinite(value)) return value < 0 ? "-inf" : "inf";
	const precision = Math.min(Math.max(digits, 1), 100);
	const sign = value < 0 || Object.is(value, -0) ? "-" : "";
	const magnitude = Math.abs(value);
	const scientific = magnitude.toExponential(precision - 1);
	const exponent = Number(scientific.slice(scientific.indexOf("e") + 1));
	const trim = (text) => text.includes(".") ? text.replace(/\.?0+$/, "") : text;
	if (exponent >= -4 && exponent < precision) {
		return sign + trim(magnitude.toFixed(Math.min(precision - 1 - exponent, 100)));
	}
	const mantissa = trim(scientific.slice(0, scientific.indexOf("e")));
	const power = String(Math.abs(exponent)).padStart(2, "0");
	return sign + mantissa + "e" + (exponent < 0 ? "-" : "+") + power;
}

const math = {
	sin: Math.sin, cos: Math.cos, tan: Math.tan,
	asin: Math.asin, acos: Math.acos, atan: Math.atan, atan2: Math.atan2,
	exp: Math.exp, log: Math.log, hypot: Math.hypot,
	// JavaScript gives NaN for 1 ** Infinity, C gives 1
	pow: (x, y) => x === 1 || (x === -1 && Math.abs(y) === Infinity) ? 1 : x ** y,
	fmod: (x, y) => x % y,
};
// the f32 variants have an `f` suffix; returning into an f32 rounds
for (const [name, fn] of Object.entries(math)) math[name + "f"] = fn;

async function nodeWriter() {
	const fs = await import("node:fs");
	return (file, bytes) => {
		let written = 0;
		while (written < bytes.length) {
			try { written += fs.writeSync(file, bytes, written); }
			catch (error) {
				if (error.code === "EPIPE") return; // the reader is gone, as in `... | head`
				if (error.code !== "EAGAIN") throw error;
			}
		}
	};
}

// the console only takes whole lines
function consoleWriter() {
	const pending = ["", "", ""];
	const decoder = new TextDecoder();
	return (file, bytes) => {
		const lines = (pending[file] + decoder.decode(bytes)).split("\n");
		pending[file] = lines.pop();
		for (const line of lines) (file === 2 ? console.error : console.log)(line);
	};
}

/**
 * @param {BufferSource} bytes the .wasm file
 * @param {object} [options]
 * @param {object} [options.imports] functions of the script's `extern fn`, by library ("env" if
 *        none is named). Pointers are passed as numbers, i64 as BigInt. An extern without a
 *        function here throws when it is called.
 * @param {(file: 1 | 2, bytes: Uint8Array) => void} [options.write] standard output and error
 */
export async function instantiate(bytes, options = {}) {
	const isNode = typeof process !== "undefined" && !!process.versions?.node;
	const write = options.write ?? (isNode ? await nodeWriter() : consoleWriter());
	let memory;
	const view = (pointer, length) => new Uint8Array(memory.buffer, pointer >>> 0, length);

	const imports = {
		evox: {
			write: (file, pointer, length) => write(file, view(pointer, length).slice()),
			abort: () => { throw new EvoxAbort(); },
			format_f64: (value, pointer, length, digits) => {
				if (pointer === 0 || length <= 0) return;
				const text = new TextEncoder().encode(formatG(value, digits)).subarray(0, length - 1);
				view(pointer, length).set(text);
				view(pointer, length)[text.length] = 0;
			},
			// std:os ticks
			ticks_ns: () => BigInt(Math.round(performance.now() * 1e6)),
			seed: () => crypto.getRandomValues(new Uint32Array(1))[0] | 0,
		},
		math,
	};
	for (const [library, functions] of Object.entries(options.imports ?? {})) {
		imports[library] = { ...imports[library], ...functions };
	}

	const module = await WebAssembly.compile(bytes);
	for (const { module: library, name, kind } of WebAssembly.Module.imports(module)) {
		imports[library] ??= {};
		if (kind === "function" && !(name in imports[library])) {
			imports[library][name] = () => { throw new Error(`no host function for extern fn ${library}:${name}`); };
		}
	}

	const { exports } = await WebAssembly.instantiate(module, imports);
	memory = exports.memory;

	// the arguments of main(argc : i32, argv : cptr): an array of 8 byte pointers to strings
	const passArguments = (args) => {
		const argv = exports.__alloc((args.length + 1) * 8);
		args.forEach((arg, i) => {
			const text = new TextEncoder().encode(arg);
			const pointer = exports.__alloc(text.length + 1);
			view(pointer, text.length).set(text);
			new DataView(memory.buffer).setBigUint64(argv + i * 8, BigInt(pointer), true);
		});
		return [args.length, argv];
	};

	return {
		exports,
		// Runs global initializers and main, returns its result (0 if void). Without main, only
		// initializes the globals.
		run(args = []) {
			if (!exports._start) {
				exports._initialize?.();
				return 0;
			}
			return exports._start(...(exports._start.length === 2 ? passArguments(args) : []));
		},
	};
}

async function main() {
	const [path, ...args] = process.argv.slice(2);
	if (!path) {
		console.error("Usage: node evox_host.mjs <program.wasm> [args...]");
		return 1;
	}
	const fs = await import("node:fs/promises");
	const program = await instantiate(await fs.readFile(path));
	try {
		return program.run([path, ...args]);
	} catch (error) {
		if (error instanceof EvoxAbort) return 3; // the message is already written
		if (error instanceof WebAssembly.RuntimeError || error instanceof RangeError) {
			console.error(`evox trap: ${error.message}`);
			return 3;
		}
		throw error;
	}
}

if (typeof process !== "undefined" && process.versions?.node) {
	const { pathToFileURL } = await import("node:url");
	if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
		process.exitCode = await main();
	}
}
