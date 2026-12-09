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

#define SLOT_RETRY (-3)   /* findSlot: a __eq__ hook changed the table, or failed (vm.hookError) */

/* keys whose equality must go through __eq__: instances of a class with __hash__, and tuples holding them */
static bool hookedKey(Value v) {
    if (!IS_OBJ(v)) return false;
    if (IS_INSTANCE(v)) return AS_INSTANCE(v)->klass->hasHash;
    if (IS_TUPLE(v)) {
        ObjTuple* t = AS_TUPLE(v);
        for (int i = 0; i < t->items.count; i++)
            if (hookedKey(t->items.values[i])) return true;
    }
    return false;
}

/* returns index slot position; *found tells whether key exists */
static int findSlot(Table* table, Value key, uint32_t hash, bool* found) {
    uint32_t mask = (uint32_t)table->indexCapacity - 1;
    uint32_t i = hash & mask;
    int tombstone = -1;
    *found = false;
    for (;;) {
        int32_t idx = table->index[i];
        if (idx == SLOT_EMPTY) return tombstone != -1 ? tombstone : (int)i;
        if (idx == SLOT_TOMBSTONE) {
            if (tombstone == -1) tombstone = (int)i;
        } else if (table->entries[idx].hash == hash) {
            Value other = table->entries[idx].key;
            bool eq;
            if (IS_OBJ(key) && IS_OBJ(other) && AS_OBJ(key) == AS_OBJ(other)) {
                eq = true;
            } else if (hookedKey(key) || hookedKey(other)) {
                /* user code runs here: it may raise, or change this very table. Like CPython,
                   start over only if the arrays moved or this entry no longer holds the key */
                Entry* entries = table->entries;
                int32_t* index = table->index;
                int capacity = table->indexCapacity;
                eq = vm_hookEquals(key, other);
                if (vm.hookError) return SLOT_RETRY;
                if (table->entries != entries || table->index != index || table->indexCapacity != capacity ||
                    !table->entries[idx].live || !IS_OBJ(table->entries[idx].key) || AS_OBJ(table->entries[idx].key) != AS_OBJ(other))
                    return SLOT_RETRY;
            } else {
                eq = valuesEqual(key, other);
            }
            if (eq) {
                *found = true;
                return (int)i;
            }
        }
        i = (i + 1) & mask;
    }
}

/* findSlot again until no hook changed the table; SLOT_RETRY means give up (vm.hookError is set) */
static int lookupSlot(Table* table, Value key, uint32_t hash, bool* found) {
    for (int attempt = 0; attempt < 32; attempt++) {
        if (table->indexCapacity == 0) {
            *found = false;
            return SLOT_EMPTY;
        }
        int slot = findSlot(table, key, hash, found);
        if (slot != SLOT_RETRY) return slot;
        if (vm.hookError) return SLOT_RETRY;
    }
    vm_tableChangedError();
    *found = false;
    return SLOT_RETRY;
}

static void rebuild(Table* table, int newIndexCap) {
    /* allocate before compacting: a collection here deletes the unmarked keys of the interned
       strings table (tableRemoveWhite), which must go through the old, still consistent index */
    int32_t* index = ALLOCATE(int32_t, newIndexCap);
    for (int i = 0; i < newIndexCap; i++) index[i] = SLOT_EMPTY;

    /* compact entries */
    int j = 0;
    for (int i = 0; i < table->entryCount; i++) {
        if (table->entries[i].live) table->entries[j++] = table->entries[i];
    }
    table->entryCount = j;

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
    /* a key with __hash__ is hashed even for an empty table, so its errors show (as in Python) */
    if (table->count == 0 && !hookedKey(key)) return false;
    uint32_t hash = hashValue(key);
    if (vm.hookError || table->count == 0) return false;
    bool found;
    int slot = lookupSlot(table, key, hash, &found);
    if (!found) return false;
    *value = table->entries[table->index[slot]].value;
    return true;
}

bool tableSet(Table* table, Value key, Value value) {
    /* key/value may be fresh objects not yet reachable: root them across allocations */
    vm_pushRoot(key);
    vm_pushRoot(value);
    uint32_t hash = hashValue(key);
    bool found = false;
    int slot = SLOT_RETRY;
    for (int attempt = 0; attempt < 32 && !vm.hookError; attempt++) {
        if (table->indexCapacity == 0 || (table->entryCount + 1) * 4 > table->indexCapacity * 3) {
            int cap = table->indexCapacity == 0 ? 8 : table->indexCapacity;
            while ((table->count + 1) * 2 > cap) cap *= 2;
            rebuild(table, cap);
        }
        slot = findSlot(table, key, hash, &found);
        if (slot != SLOT_RETRY) break;
    }
    if (slot == SLOT_RETRY) {
        if (!vm.hookError) vm_tableChangedError();
        vm_popRoot();
        vm_popRoot();
        return false;
    }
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
    if (table->count == 0 && !hookedKey(key)) return false;
    uint32_t hash = hashValue(key);
    if (vm.hookError || table->count == 0) return false;
    bool found;
    int slot = lookupSlot(table, key, hash, &found);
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
