#ifndef COPPER_COMPILER_H
#define COPPER_COMPILER_H

#include "object.h"
#include "vm.h"

/* Compiles a whole source file into a top-level function bound to module.
   Returns NULL on syntax error (already reported to stderr). */
ObjFunction* compile(const char* source, const char* path, ObjModule* module, bool repl);
void markCompilerRoots(void);
/* While quiet, a syntax error is not printed; compilerLastError() has it either way. */
void compilerSetQuiet(bool quiet);
const char* compilerLastError(void);

/* Collected `import` names of the last successful compile (for `copper build`). */
int compilerImportCount(void);
const char* compilerImportName(int i);

#endif
