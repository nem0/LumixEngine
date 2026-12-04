#include "ssa_ir.h"

ex_bytecode* ex_bytecode_compile(ex_module* module, ex_host* host, ex_bytecode_compile_options* options) {
	return ssaCompileToBytecode(module, host, options);
}
