#ifndef COPPER_MODPATH_H
#define COPPER_MODPATH_H

#include <stdbool.h>
#include <stddef.h>

/* the standard library modules written in CopperLang (src/stdlib), embedded at build time */
typedef struct {
    const char* name;
    const char* source;   /* NUL-terminated */
    size_t size;
} EmbeddedModule;
extern const EmbeddedModule copper_stdlib[];   /* ends with a NULL name */

/* source of the embedded module `name`, or NULL */
const char* stdlib_source(const char* name);

/* The file of module `name` (a.b is a/b.cppr, a/b/__init__.cppr or a/b/b.cppr). Searched in:
   fromDir (the importing module's directory, may be NULL), the main script's directory, the
   current directory, each entry of COPPER_PATH, copper_modules in the main and the current
   directory, and the user package directory. malloc'd; NULL if none. */
char* modpath_find(const char* name, const char* fromDir, const char* mainDir);

/* where `copper install --global` puts packages: $COPPER_HOME/packages or ~/.copper/packages */
char* modpath_userPackages(void);

#endif
