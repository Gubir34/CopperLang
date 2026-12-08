#include <stdlib.h>

#include "chunk.h"
#include "memory.h"
#include "vm.h"

void initChunk(Chunk* chunk) {
    chunk->count = 0;
    chunk->capacity = 0;
    chunk->code = NULL;
    chunk->lines = NULL;
    initValueArray(&chunk->constants);
}

void freeChunk(Chunk* chunk) {
    FREE_ARRAY(uint8_t, chunk->code, chunk->capacity);
    FREE_ARRAY(int, chunk->lines, chunk->capacity);
    freeValueArray(&chunk->constants);
    initChunk(chunk);
}

void writeChunk(Chunk* chunk, uint8_t byte, int line) {
    if (chunk->capacity < chunk->count + 1) {
        int old = chunk->capacity;
        chunk->capacity = GROW_CAPACITY(old);
        chunk->code = GROW_ARRAY(uint8_t, chunk->code, old, chunk->capacity);
        chunk->lines = GROW_ARRAY(int, chunk->lines, old, chunk->capacity);
    }
    chunk->code[chunk->count] = byte;
    chunk->lines[chunk->count] = line;
    chunk->count++;
}

int addConstant(Chunk* chunk, Value value) {
    /* reuse identical simple constants */
    for (int i = 0; i < chunk->constants.count; i++) {
        Value c = chunk->constants.values[i];
        if (c.type == value.type && !IS_OBJ(c) && valuesIdentical(c, value)) return i;
        if (IS_OBJ(c) && IS_OBJ(value) && AS_OBJ(c) == AS_OBJ(value)) return i;
    }
    vm_pushRoot(value);
    writeValueArray(&chunk->constants, value);
    vm_popRoot();
    return chunk->constants.count - 1;
}
