#ifndef COPPER_BUNDLE_H
#define COPPER_BUNDLE_H

#include <stdbool.h>
#include <stddef.h>
#include "object.h"

typedef struct {
    char* data;
    size_t length;
} BundleData;

/* Returns the payload embedded in the given executable, or NULL. */
BundleData* bundle_load(const char* exePath);
int bundle_run(BundleData* bundle);
void bundle_free(BundleData* bundle);

/* named binary blob carried by the running bundle (e.g. "gui"), if any */
bool bundle_findBlob(const char* name, const char** data, size_t* length);

/* `copper build ...` */
int build_command(int argc, char** argv, const char* exePath);

/* Serialization of compiled functions (also used by the native backend). */
void serializeFunction(void* sb, ObjFunction* f);
ObjFunction* deserializeFunction(const char* data, size_t length, size_t* pos, ObjModule* module);
void setFunctionModule(ObjFunction* f, ObjModule* module);

#endif
