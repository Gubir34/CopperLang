#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bundle.h"
#include "common.h"
#include "compiler.h"
#include "memory.h"
#include "modules/modules.h"
#include "platform.h"
#include "vm.h"

static void usage(void) {
    printf(
        "CopperLang %s\n"
        "\n"
        "Usage:\n"
        "  copper                         start the interactive REPL\n"
        "  copper <file.cppr> [args...]   run a program\n"
        "  copper run <file.cppr> [args]  run a program\n"
        "  copper build <file.cppr> [-o out] [--native | --llvm | --vm]\n"
        "                                 build a standalone executable (native code\n"
        "                                 when a C compiler is installed; see build --help)\n"
        "  copper build --target avr|esp32|host <sketch.cppr>\n"
        "                                 compile a sketch for a microcontroller\n"
        "                                 (see build --target avr --help)\n"
        "  copper board ls|put|get|rm|run|repl|reboot --port PORT\n"
        "                                 work with a board running the CopperLang firmware\n"
        "                                 (see board --help)\n"
        "  copper check <file.cppr>       compile only, report syntax errors\n"
        "  copper init                    start a project (copper.json)\n"
        "  copper install [package]       install packages into copper_modules/\n"
        "                                 (user/repo, git URL, .tar.gz, local path)\n"
        "  copper remove|list|update      manage installed packages\n"
        "  copper version                 print version\n"
        "  copper help                    show this help\n",
        COPPER_VERSION);
}

static bool hasOption(int argc, char** argv, const char* opt) {
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], opt) == 0) return true;
    return false;
}

static bool isPackageCommand(const char* c) {
    static const char* const commands[] = {"init", "install", "add", "remove", "uninstall", "list", "update", NULL};
    for (int i = 0; commands[i]; i++)
        if (strcmp(c, commands[i]) == 0) return true;
    return false;
}

static void setMainDir(const char* path) {
    free(vm.mainDir);
    vm.mainDir = platform_dirname(path);
}

static int runFile(const char* path) {
    char* source = platform_readFile(path, NULL);
    if (source == NULL) {
        fprintf(stderr, "copper: cannot open file '%s'\n", path);
        return 74;
    }
    setMainDir(path);
    InterpretResult r = interpret(source, path);
    free(source);
    fflush(stdout);
    if (r == INTERPRET_COMPILE_ERROR) return 65;
    if (r == INTERPRET_RUNTIME_ERROR) return 70;
    return 0;
}

static int checkFile(const char* path) {
    char* source = platform_readFile(path, NULL);
    if (source == NULL) {
        fprintf(stderr, "copper: cannot open file '%s'\n", path);
        return 74;
    }
    ObjModule* m = newMainModule(path);
    ObjFunction* f = compile(source, path, m, false);
    free(source);
    if (!f) return 65;
    printf("%s: OK\n", path);
    return 0;
}

/* ---------------- REPL ---------------- */

static int bracketBalance(const char* s) {
    int depth = 0;
    char quote = 0;
    for (const char* p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == quote) quote = 0;
            continue;
        }
        if (*p == '#') { while (*p && *p != '\n') p++; if (!*p) break; continue; }
        if (*p == '"' || *p == '\'') quote = *p;
        else if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') depth--;
    }
    return depth;
}

static bool endsWithColon(const char* line) {
    int n = (int)strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r' || line[n - 1] == '\n')) n--;
    return n > 0 && line[n - 1] == ':';
}

static void repl(void) {
    vm.replMode = true;
    free(vm.mainDir);
    vm.mainDir = NULL;
    printf("CopperLang %s (%s) - type exit() to quit\n", COPPER_VERSION, COPPER_OS);
    char line[4096];
    char* buffer = NULL;
    size_t bufLen = 0;
    bool continuing = false;
    for (;;) {
        printf(continuing ? "... " : ">>> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) {
            printf("\n");
            break;
        }
        size_t n = strlen(line);
        buffer = (char*)realloc(buffer, bufLen + n + 1);
        memcpy(buffer + bufLen, line, n + 1);
        bufLen += n;

        bool blank = strspn(line, " \t\r\n") == n;
        if (!continuing) {
            if (endsWithColon(line) || bracketBalance(buffer) > 0) {
                continuing = true;
                continue;
            }
        } else {
            if (bracketBalance(buffer) > 0) continue;
            if (!blank) continue;
        }
        continuing = false;
        interpret(buffer, "<repl>");
        bufLen = 0;
        buffer[0] = '\0';
    }
    free(buffer);
}

int main(int argc, char** argv) {
    platform_enableAnsi();

    /* A built executable carries its program as a payload appended to itself. */
    char* exe = platform_exePath();
    BundleData* bundle = exe ? bundle_load(exe) : NULL;

    if (bundle) {
        initVM(argc, argv);
        registerStdlib();
        registerTui();
        registerGui();
        int code = bundle_run(bundle);
        bundle_free(bundle);
        free(exe);
        freeVM();
        return code;
    }

    int code = 0;
    if (argc >= 2 && (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        usage();
    } else if (argc >= 2 && (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
        printf("CopperLang %s (%s)\n", COPPER_VERSION, COPPER_OS);
    } else if (argc >= 2 && strcmp(argv[1], "board") == 0) {
        /* talking to a board that runs the CopperLang firmware (boardctl) */
        initVM(argc - 1, argv + 1);
        registerStdlib();
        InterpretResult r = interpret("import boardctl\nboardctl.main()\n", "<copper>");
        code = r == INTERPRET_OK ? 0 : 70;
        freeVM();
    } else if (argc >= 2 && strcmp(argv[1], "build") == 0 && hasOption(argc, argv, "--target")) {
        /* microcontroller builds are CopperLang code in the standard library (mcu) */
        initVM(argc - 1, argv + 1);
        registerStdlib();
        InterpretResult r = interpret("import mcu\nmcu.main()\n", "<copper>");
        code = r == INTERPRET_OK ? 0 : 70;
        freeVM();
    } else if (argc >= 2 && strcmp(argv[1], "build") == 0) {
        initVM(0, NULL);
        registerStdlib();
        registerTui();
        registerGui();
        code = build_command(argc - 2, argv + 2, exe);
        freeVM();
    } else if (argc >= 2 && isPackageCommand(argv[1])) {
        /* the package manager is CopperLang code in the standard library (_packages) */
        initVM(argc - 1, argv + 1);
        registerStdlib();
        InterpretResult r = interpret("import _packages\n_packages.main()\n", "<copper>");
        code = r == INTERPRET_OK ? 0 : 70;
        freeVM();
    } else if (argc >= 3 && strcmp(argv[1], "check") == 0) {
        initVM(0, NULL);
        registerStdlib();
        code = checkFile(argv[2]);
        freeVM();
    } else {
        int first = 1;
        if (argc >= 2 && strcmp(argv[1], "run") == 0) first = 2;
        initVM(argc - first, argv + first);
        registerStdlib();
        registerTui();
        registerGui();
        if (argc > first) code = runFile(argv[first]);
        else repl();
        freeVM();
    }
    free(exe);
    return code;
}
