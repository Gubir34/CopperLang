/* finding modules: embedded standard library sources and module files */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "modpath.h"
#include "platform.h"

const char* stdlib_source(const char* name) {
    for (int i = 0; copper_stdlib[i].name; i++)
        if (strcmp(copper_stdlib[i].name, name) == 0) return copper_stdlib[i].source;
    return NULL;
}

char* modpath_userPackages(void) {
    const char* home = getenv("COPPER_HOME");
    char buf[2048];
    if (home && *home) {
        snprintf(buf, sizeof buf, "%s%cpackages", home, PATH_SEP);
    } else {
#ifdef _WIN32
        const char* user = getenv("USERPROFILE");
#else
        const char* user = getenv("HOME");
#endif
        if (!user || !*user) return NULL;
        snprintf(buf, sizeof buf, "%s%c.copper%cpackages", user, PATH_SEP, PATH_SEP);
    }
    char* r = (char*)malloc(strlen(buf) + 1);
    strcpy(r, buf);
    return r;
}

/* the "main" entry of a package's copper.json (a path inside the package), if any */
static bool manifestMain(const char* manifest, char* out, size_t size) {
    char* text = platform_readFile(manifest, NULL);
    if (!text) return false;
    bool found = false;
    const char* p = strstr(text, "\"main\"");
    if (p) {
        p += 6;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == ':') {
            p++;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (*p == '"') {
                p++;
                size_t n = 0;
                while (*p && *p != '"' && n + 1 < size) {
                    if (*p == '\\' && p[1]) p++;
                    out[n++] = *p == '/' ? PATH_SEP : *p;
                    p++;
                }
                out[n] = '\0';
                found = *p == '"' && n > 0 && !strstr(out, "..");
            }
        }
    }
    free(text);
    return found;
}

/* tries dir/a/b.cppr, dir/a/b/__init__.cppr, dir/a/b/b.cppr and the "main" of
   dir/a/b/copper.json (an installed package) */
static char* tryDir(const char* dir, const char* rel, const char* last) {
    if (!dir || !*dir) return NULL;
    char full[4096];
    snprintf(full, sizeof full, "%s%c%s%s", dir, PATH_SEP, rel, COPPER_EXT);
    if (!platform_fileExists(full) || platform_isDir(full)) {
        snprintf(full, sizeof full, "%s%c%s%c__init__%s", dir, PATH_SEP, rel, PATH_SEP, COPPER_EXT);
        if (!platform_fileExists(full)) {
            snprintf(full, sizeof full, "%s%c%s%c%s%s", dir, PATH_SEP, rel, PATH_SEP, last, COPPER_EXT);
            if (!platform_fileExists(full)) {
                char manifest[4096], main[1024];
                snprintf(manifest, sizeof manifest, "%s%c%s%ccopper.json", dir, PATH_SEP, rel, PATH_SEP);
                if (!platform_fileExists(manifest) || !manifestMain(manifest, main, sizeof main)) return NULL;
                snprintf(full, sizeof full, "%s%c%s%c%s", dir, PATH_SEP, rel, PATH_SEP, main);
                if (!platform_fileExists(full) || platform_isDir(full)) return NULL;
            }
        }
    }
    char* r = (char*)malloc(strlen(full) + 1);
    strcpy(r, full);
    return r;
}

char* modpath_find(const char* name, const char* fromDir, const char* mainDir) {
    char rel[1024];
    int n = 0;
    for (const char* p = name; *p && n < 1000; p++) rel[n++] = *p == '.' ? PATH_SEP : *p;
    rel[n] = '\0';
    const char* last = strrchr(name, '.');
    last = last ? last + 1 : name;

    char* r = NULL;
    if ((r = tryDir(fromDir, rel, last)) != NULL) return r;
    if ((r = tryDir(mainDir, rel, last)) != NULL) return r;
    if ((r = tryDir(".", rel, last)) != NULL) return r;
    const char* env = getenv("COPPER_PATH");
    if (env && *env) {
#ifdef _WIN32
        const char sep = ';';
#else
        const char sep = ':';
#endif
        char dir[2048];
        for (const char* p = env; *p;) {
            const char* e = strchr(p, sep);
            size_t len = e ? (size_t)(e - p) : strlen(p);
            if (len > 0 && len < sizeof dir) {
                memcpy(dir, p, len);
                dir[len] = '\0';
                if ((r = tryDir(dir, rel, last)) != NULL) return r;
            }
            if (!e) break;
            p = e + 1;
        }
    }
    char dir[2048];
    if (mainDir) {
        snprintf(dir, sizeof dir, "%s%ccopper_modules", mainDir, PATH_SEP);
        if ((r = tryDir(dir, rel, last)) != NULL) return r;
    }
    if ((r = tryDir("copper_modules", rel, last)) != NULL) return r;
    char* user = modpath_userPackages();
    if (user) {
        r = tryDir(user, rel, last);
        free(user);
    }
    return r;
}
