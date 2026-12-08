#include <stdio.h>
#include "native.h"

bool native_build(const char* src, const char* out, StrBuf* payload, const char* cc) {
    (void)src; (void)out; (void)payload; (void)cc;
    fprintf(stderr, "copper build --native: not available yet\n");
    return false;
}
