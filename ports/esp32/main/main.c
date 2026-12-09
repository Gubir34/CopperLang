/* CopperLang on the ESP32: the full virtual machine, a program at boot (if one was built in)
   and a REPL on the serial console. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
#include "driver/uart_vfs.h"
#else
#include "esp_vfs_dev.h"
#endif

#include "console.h"
#include "modules/modules.h"
#include "vm.h"

void registerBoard(void);   /* board.c: machine and board */
extern const char* const copper_main_script;
extern const char* const copper_main_name;

size_t copper_gc_min_heap = 64 * 1024;

#ifndef COPPER_TASK_STACK
#define COPPER_TASK_STACK (32 * 1024)
#endif

static void consoleInit(void) {
    /* the console is read through the UART driver (console.h) */
    setvbuf(stdin, NULL, _IONBF, 0);
    uart_driver_install((uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM, 1024, 0, 0, NULL, 0);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#else
    esp_vfs_dev_uart_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
}

#define CONSOLE ((uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM)

/* bytes read early (while looking for Ctrl-C) wait here for their reader */
static uint8_t pending[256];
static unsigned pendingHead, pendingTail;
static volatile int interrupts;

static void pendingPush(uint8_t c) {
    unsigned next = (pendingHead + 1) % sizeof pending;
    if (next != pendingTail) {
        pending[pendingHead] = c;
        pendingHead = next;
    }
}

int console_getc(int timeoutMs) {
    if (pendingHead != pendingTail) {
        uint8_t c = pending[pendingTail];
        pendingTail = (pendingTail + 1) % sizeof pending;
        return c;
    }
    uint8_t c;
    TickType_t wait = timeoutMs < 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeoutMs);
    return uart_read_bytes(CONSOLE, &c, 1, wait) == 1 ? c : -1;
}

int console_available(void) {
    size_t n = 0;
    uart_get_buffered_data_len(CONSOLE, &n);
    return (int)((pendingHead + sizeof pending - pendingTail) % sizeof pending + n);
}

bool console_poll_interrupt(void) {
    size_t n = 0;
    uart_get_buffered_data_len(CONSOLE, &n);
    while (n-- > 0) {
        uint8_t c;
        if (uart_read_bytes(CONSOLE, &c, 1, 0) != 1) break;
        if (c == 3) interrupts++;
        else pendingPush(c);
    }
    if (interrupts > 0) {
        interrupts--;
        return true;
    }
    return false;
}

/* one line with echo, backspace and Ctrl-C (cancel); -1 at Ctrl-D on an empty line */
static int readLine(char* buf, int cap, const char* prompt) {
    fputs(prompt, stdout);
    fflush(stdout);
    int n = 0;
    for (;;) {
        int c = console_getc(-1);
        if (c < 0) continue;
        if (c == '\r' || c == '\n') {
            fputs("\n", stdout);
            buf[n] = '\0';
            return n;
        }
        if (c == 3) {   /* Ctrl-C */
            fputs("^C\n", stdout);
            return -2;
        }
        if (c == 4) {   /* Ctrl-D */
            if (n == 0) return -1;
            continue;
        }
        if (c == 8 || c == 127) {
            if (n > 0) {
                do { n--; } while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80);   /* a whole character */
                fputs("\b \b", stdout);
                fflush(stdout);
            }
            continue;
        }
        if (c == 27) {   /* arrow keys and other escape sequences: ignored */
            int c2 = console_getc(50);
            if (c2 == '[' || c2 == 'O') {
                int c3;
                do { c3 = console_getc(50); } while (c3 >= 0 && !(c3 >= '@' && c3 <= '~'));
            }
            continue;
        }
        if ((c >= 32 || c == '\t') && n < cap - 1) {
            buf[n++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }
}

char* console_read_line(const char* prompt) {
    char buf[256];
    int n = readLine(buf, sizeof buf, prompt);
    if (n == -1) return NULL;
    if (n < 0) n = 0;
    char* r = (char*)malloc((size_t)n + 1);
    if (r) {
        memcpy(r, buf, (size_t)n);
        r[n] = '\0';
    }
    return r;
}

static int bracketBalance(const char* s) {
    int depth = 0;
    char quote = 0;
    for (; *s; s++) {
        char c = *s;
        if (quote) {
            if (c == '\\' && s[1]) s++;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '#') {
            while (*s && *s != '\n') s++;
            if (!*s) break;
        } else if (c == '(' || c == '[' || c == '{') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            depth--;
        }
    }
    return depth;
}

static bool endsWithColon(const char* line) {
    int n = (int)strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
    return n > 0 && line[n - 1] == ':';
}

static void repl(void) {
    vm.replMode = true;
    static char line[512];
    char* buffer = NULL;
    size_t len = 0;
    bool continuing = false;
    for (;;) {
        int n = readLine(line, sizeof line, continuing ? "... " : ">>> ");
        if (n == -1) {   /* Ctrl-D: start again with a fresh machine */
            printf("soft reboot\n");
            fflush(stdout);
            esp_restart();
        }
        if (n == -2) {
            free(buffer);
            buffer = NULL;
            len = 0;
            continuing = false;
            continue;
        }
        buffer = (char*)realloc(buffer, len + (size_t)n + 2);
        memcpy(buffer + len, line, (size_t)n);
        len += (size_t)n;
        buffer[len++] = '\n';
        buffer[len] = '\0';
        bool blank = strspn(line, " \t") == (size_t)n;
        if (!continuing) {
            if (endsWithColon(line) || bracketBalance(buffer) > 0) {
                continuing = true;
                continue;
            }
        } else if (bracketBalance(buffer) > 0 || !blank) {
            continue;
        }
        continuing = false;
        interpret(buffer, "<repl>");
        fflush(stdout);
        free(buffer);
        buffer = NULL;
        len = 0;
    }
}

/* the "storage" partition as a FAT file system at /fs (formatted on first use) */
static bool mountFs(void) {
    esp_vfs_fat_mount_config_t cfg = {.format_if_mount_failed = true, .max_files = 4, .allocation_unit_size = 4096};
    static wl_handle_t wl = WL_INVALID_HANDLE;
    return esp_vfs_fat_spiflash_mount_rw_wl("/fs", "storage", &cfg, &wl) == ESP_OK;
}

static void runFile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)size + 1);
    if (src) {
        size_t n = fread(src, 1, (size_t)size, f);
        src[n] = '\0';
        fclose(f);
        interpret(src, path);
        free(src);
        fflush(stdout);
    } else {
        fclose(f);
    }
}

static void copperTask(void* arg) {
    (void)arg;
    bool fs = mountFs();
    if (fs) setenv("COPPER_PATH", "/fs", 1);   /* import finds modules saved there */
    size_t psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (psram > 1024 * 1024) copper_gc_min_heap = 512 * 1024;   /* collect less often */
    initVM(0, NULL);
    vm.pollInterrupt = console_poll_interrupt;   /* Ctrl-C stops a running program */
    vm.readLine = console_read_line;             /* input() with echo */
    registerStdlib();
    registerBoard();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    printf("\nCopperLang %s on an %s (%d cores), %u KB free%s, files in %s - Ctrl-D reboots\n", COPPER_VERSION,
           CONFIG_IDF_TARGET, chip.cores, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
           psram ? " (with PSRAM)" : "", fs ? "/fs" : "(no file system)");
    if (copper_main_script) {
        interpret(copper_main_script, copper_main_name);   /* the program built into the firmware */
        fflush(stdout);
    } else if (fs) {
        runFile("/fs/main.cppr");   /* or the one saved on the board */
    }
    repl();
    vTaskDelete(NULL);
}

void app_main(void) {
    consoleInit();
    xTaskCreatePinnedToCore(copperTask, "copper", COPPER_TASK_STACK, NULL, 5, NULL, portNUM_PROCESSORS - 1);
}
