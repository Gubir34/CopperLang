/* The serial console of the ESP32 port: every reader (the REPL, input(), board.serial_read)
   goes through here, so a Ctrl-C typed while a program runs can stop it (KeyboardInterrupt)
   without other bytes getting lost. */
#ifndef COPPER_CONSOLE_H
#define COPPER_CONSOLE_H
#include <stdbool.h>

int console_getc(int timeoutMs);     /* a byte, or -1 after timeoutMs (-1: wait for one) */
int console_available(void);         /* bytes ready to read */
bool console_poll_interrupt(void);   /* true once for each Ctrl-C that came in */
char* console_read_line(const char* prompt);   /* for input(): echo and editing; NULL at Ctrl-D */
#endif
