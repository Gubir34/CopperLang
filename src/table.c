#include <stdlib.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "table.h"
#include "value.h"
#include "vm.h"

#define SLOT_EMPTY (-1)
#define SLOT_TOMBSTONE (-2)

/* versions are never reused, even by a table that is cleared */
static uint32_t versionCounter = 0;

void initTable(Table* table) {
    table->version = ++versionCounter;
    table->count = 0;
    table->entryCount = 0;
    table->entryCapacity = 0;
    table->entries = NULL;
    table->index = NULL;
    table->indexCapacity = 0;
}

void freeTable(Table* table) {
    FREE_ARRAY(Entry, table->entries, table->entryCapacity);
    FREE_ARRAY(int32_t, table->index, table->indexCapacity);
    initTable(table);
}

void tableClear(Table* table) {
    freeTable(table);
}

static bool keysEqual(Value a, uint32_t ha, Entry* e) {
    if (e->hash != ha) return false;
    if (IS_OBJ(a) && IS_OBJ(e->key) && AS_OBJ(a) == AS_OBJ(e->key)) return true;
    return valuesEqual(a, e->key);
}

/* returns index slot position; *found tells whether key exists */
static int findSlot(Table* table, Value key, uint32_t hash, bool* found) {
    uint32_t mask = (uint32_t)table->indexCapacity - 1;
    uint32_t i = hash & mask;
    int tombstone = -1;
    for (;;) {
        int32_t idx = table->index[i];
        if (idx == SLOT_EMPTY) {
            *found = false;
            return tombstone != -1 ? tombstone : (int)i;
        }
        if (idx == SLOT_TOMBSTONE) {
            if (tombstone == -1) tombstone = (int)i;
        } else if (keysEqual(key, hash, &table->entries[idx])) {
            *found = true;
            return (int)i;
        }
        i = (i + 1) & mask;
    }
}

static void rebuild(Table* table, int newIndexCap) {
    /* compact entries */
    int j = 0;
    for (int i = 0; i < table->entryCount; i++) {
        if (table->entries[i].live) table->entries[j++] = table->entries[i];
    }
    table->entryCount = j;

    int32_t* index = ALLOCATE(int32_t, newIndexCap);
    for (int i = 0; i < newIndexCap; i++) index[i] = SLOT_EMPTY;
    FREE_ARRAY(int32_t, table->index, table->indexCapacity);
    table->index = index;
    table->indexCapacity = newIndexCap;

    uint32_t mask = (uint32_t)newIndexCap - 1;
    for (int k = 0; k < table->entryCount; k++) {
        uint32_t i = table->entries[k].hash & mask;
        while (index[i] != SLOT_EMPTY) i = (i + 1) & mask;
        index[i] = k;
    }
}

bool tableGet(Table* table, Value key, Value* value) {
    if (table->count == 0) return false;
    bool found;
    int slot = findSlot(table, key, hashValue(key), &found);
    if (!found) return false;
    *value = table->entries[table->index[slot]].value;
    return true;
}

bool tableSet(Table* table, Value key, Value value) {
    /* key/value may be fresh objects not yet reachable: root them across allocations */
    vm_pushRoot(key);
    vm_pushRoot(value);
    if (table->indexCapacity == 0 || (table->entryCount + 1) * 4 > table->indexCapacity * 3) {
        int cap = table->indexCapacity == 0 ? 8 : table->indexCapacity;
        while ((table->count + 1) * 2 > cap) cap *= 2;
        rebuild(table, cap);
    }
    uint32_t hash = hashValue(key);
    bool found;
    int slot = findSlot(table, key, hash, &found);
    if (found) {
        table->entries[table->index[slot]].value = value;
        vm_popRoot();
        vm_popRoot();
        return false;
    }
    if (table->entryCount + 1 > table->entryCapacity) {
        int old = table->entryCapacity;
        table->entryCapacity = GROW_CAPACITY(old);
        table->entries = GROW_ARRAY(Entry, table->entries, old, table->entryCapacity);
    }
    vm_popRoot();
    vm_popRoot();
    Entry* e = &table->entries[table->entryCount];
    e->key = key;
    e->value = value;
    e->hash = hash;
    e->live = true;
    table->index[slot] = table->entryCount;
    table->entryCount++;
    table->count++;
    table->version = ++versionCounter;
    return true;
}

bool tableDelete(Table* table, Value key) {
    if (table->count == 0) return false;
    bool found;
    int slot = findSlot(table, key, hashValue(key), &found);
    if (!found) return false;
    Entry* e = &table->entries[table->index[slot]];
    e->live = false;
    e->key = NIL_VAL;
    e->value = NIL_VAL;
    table->index[slot] = SLOT_TOMBSTONE;
    table->count--;
    table->version = ++versionCounter;
    return true;
}

void tableAddAll(Table* from, Table* to) {
    for (int i = 0; i < from->entryCount; i++) {
        Entry* e = &from->entries[i];
        if (e->live) tableSet(to, e->key, e->value);
    }
}

ObjString* tableFindString(Table* table, const char* chars, int length, uint32_t hash) {
    if (table->count == 0) return NULL;
    uint32_t mask = (uint32_t)table->indexCapacity - 1;
    uint32_t i = hash & mask;
    for (;;) {
        int32_t idx = table->index[i];
        if (idx == SLOT_EMPTY) return NULL;
        if (idx >= 0) {
            Entry* e = &table->entries[idx];
            ObjString* s = AS_STRING(e->key);
            if (e->hash == hash && s->length == length && memcmp(s->chars, chars, length) == 0) return s;
        }
        i = (i + 1) & mask;
    }
}

void tableRemoveWhite(Table* table) {
    for (int i = 0; i < table->entryCount; i++) {
        Entry* e = &table->entries[i];
        if (e->live && IS_OBJ(e->key) && !AS_OBJ(e->key)->marked) {
            tableDelete(table, e->key);
        }
    }
}

void markTable(Table* table) {
    for (int i = 0; i < table->entryCount; i++) {
        Entry* e = &table->entries[i];
        if (!e->live) continue;
        markValue(e->key);
        markValue(e->value);
    }
}

/* same result as findSlot for OBJ_VAL(key), without the generic hashing and comparison:
   strings are interned, so the same text is almost always the same object */
int tableFindStr(Table* table, ObjString* key) {
    if (table->count == 0) return -1;
    uint32_t mask = (uint32_t)table->indexCapacity - 1;
    uint32_t hash = key->hash;
    for (uint32_t i = hash & mask;; i = (i + 1) & mask) {
        int32_t idx = table->index[i];
        if (idx == SLOT_EMPTY) return -1;
        if (idx < 0) continue;
        Entry* e = &table->entries[idx];
        if (e->hash != hash || !IS_OBJ(e->key)) continue;
        if (AS_OBJ(e->key) == (Obj*)key || valuesEqual(e->key, OBJ_VAL(key))) return idx;
    }
}

bool tableGetStr(Table* table, ObjString* key, Value* value) {
    int idx = tableFindStr(table, key);
    if (idx < 0) return false;
    *value = table->entries[idx].value;
    return true;
}

bool tableSetStr(Table* table, ObjString* key, Value value) {
    return tableSet(table, OBJ_VAL(key), value);
}
