#ifndef COPPER_TABLE_H
#define COPPER_TABLE_H

#include "common.h"
#include "value.h"

/* Insertion-ordered hash map keyed by hashable Values. */

typedef struct {
    Value key;
    Value value;
    uint32_t hash;
    bool live;
} Entry;

typedef struct {
    int count;          /* live entries */
    int entryCount;     /* used slots in entries (incl. deleted) */
    int entryCapacity;
    Entry* entries;
    int32_t* index;     /* -1 empty, -2 tombstone, else entry idx */
    int indexCapacity;  /* power of two */
    uint32_t version;   /* changes whenever a key is added or removed */
} Table;

void initTable(Table* table);
void freeTable(Table* table);
bool tableGet(Table* table, Value key, Value* value);
bool tableSet(Table* table, Value key, Value value);   /* true if new key */
bool tableDelete(Table* table, Value key);
void tableAddAll(Table* from, Table* to);
void tableClear(Table* table);
ObjString* tableFindString(Table* table, const char* chars, int length, uint32_t hash);
void tableRemoveWhite(Table* table);
void markTable(Table* table);

/* Iterate live entries: for (int i = 0; i < t.entryCount; i++) if (t.entries[i].live) ... */

/* convenience for string keys */
bool tableGetStr(Table* table, ObjString* key, Value* value);
/* index in table->entries of a string key, or -1 */
int tableFindStr(Table* table, ObjString* key);
bool tableSetStr(Table* table, ObjString* key, Value value);

#endif
