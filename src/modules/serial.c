/* serial: serial ports (USB-serial adapters of Arduino, ESP32 and friends), in the style
 * of pyserial. POSIX goes through termios, Windows through the COM port API. Data read
 * comes back as a list of byte ints; writes take a list of ints or a str (UTF-8). */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* posix_openpt, ptsname */
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>
#endif

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../platform.h"
#include "../vm.h"
#include "modules.h"

static ObjClass* serialClass;
static ObjClass* serialError;

typedef struct {
#ifdef _WIN32
    HANDLE h;
#else
    int fd;
#endif
    bool open;
    int64_t baud;
    int bytesize;
    char parity;      /* 'N', 'E', 'O' */
    int stopbits;
    double timeout;   /* seconds; < 0: block until all asked bytes arrive */
    double writeTimeout;
    bool xonxoff, rtscts;
} Port;

static void portClose(Port* p) {
    if (!p->open) return;
#ifdef _WIN32
    CloseHandle(p->h);
#else
    close(p->fd);
#endif
    p->open = false;
}

static void portFree(void* ptr) {
    Port* p = (Port*)ptr;
    portClose(p);
    free(p);
}

static bool raiseSerial(const char* what, const char* port) {
#ifdef _WIN32
    DWORD code = GetLastError();
    char msg[256] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, msg, sizeof msg, NULL);
    size_t n = strlen(msg);
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == '.')) msg[--n] = '\0';
    return vm_raise(serialError, "%s %s: %s (error %lu)", what, port ? port : "", msg, (unsigned long)code);
#else
    return vm_raise(serialError, "%s %s: [Errno %d] %s", what, port ? port : "", errno, strerror(errno));
#endif
}

static Port* getPort(Value self, bool mustBeOpen) {
    if (!IS_INSTANCE(self) || AS_INSTANCE(self)->klass != serialClass || !AS_INSTANCE(self)->foreign) {
        vm_raise(vm.typeError, "expected a serial port");
        return NULL;
    }
    Port* p = (Port*)AS_INSTANCE(self)->foreign;
    if (mustBeOpen && !p->open) {
        vm_raise(serialError, "the port is not open");
        return NULL;
    }
    return p;
}

#ifndef _WIN32
static speed_t speedFor(int64_t baud, bool* ok) {
    *ok = true;
    switch (baud) {
        case 50: return B50; case 75: return B75; case 110: return B110; case 134: return B134;
        case 150: return B150; case 200: return B200; case 300: return B300; case 600: return B600;
        case 1200: return B1200; case 1800: return B1800; case 2400: return B2400; case 4800: return B4800;
        case 9600: return B9600; case 19200: return B19200; case 38400: return B38400;
        case 57600: return B57600; case 115200: return B115200; case 230400: return B230400;
#ifdef B460800
        case 460800: return B460800;
#endif
#ifdef B500000
        case 500000: return B500000;
#endif
#ifdef B576000
        case 576000: return B576000;
#endif
#ifdef B921600
        case 921600: return B921600;
#endif
#ifdef B1000000
        case 1000000: return B1000000;
#endif
#ifdef B1500000
        case 1500000: return B1500000;
#endif
#ifdef B2000000
        case 2000000: return B2000000;
#endif
#ifdef B3000000
        case 3000000: return B3000000;
#endif
        default: *ok = false; return B9600;
    }
}
#endif

/* applies baud rate, framing and flow control */
static bool portConfigure(Port* p, const char* name) {
#ifdef _WIN32
    DCB dcb;
    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    if (!GetCommState(p->h, &dcb)) return raiseSerial("cannot configure", name);
    dcb.BaudRate = (DWORD)p->baud;
    dcb.ByteSize = (BYTE)p->bytesize;
    dcb.Parity = p->parity == 'E' ? EVENPARITY : p->parity == 'O' ? ODDPARITY : NOPARITY;
    dcb.StopBits = p->stopbits == 2 ? TWOSTOPBITS : ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = p->parity != 'N';
    dcb.fOutxCtsFlow = p->rtscts;
    dcb.fRtsControl = p->rtscts ? RTS_CONTROL_HANDSHAKE : RTS_CONTROL_ENABLE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fOutX = dcb.fInX = p->xonxoff;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fAbortOnError = FALSE;
    if (!SetCommState(p->h, &dcb)) return raiseSerial("cannot configure", name);
    COMMTIMEOUTS t;
    memset(&t, 0, sizeof t);
    /* reads poll: ReadFile returns at once, the waiting is done in the read loop */
    t.ReadIntervalTimeout = MAXDWORD;
    t.WriteTotalTimeoutConstant = p->writeTimeout >= 0 ? (DWORD)(p->writeTimeout * 1000) : 0;
    if (!SetCommTimeouts(p->h, &t)) return raiseSerial("cannot configure", name);
    return true;
#else
    struct termios tio;
    if (tcgetattr(p->fd, &tio) != 0) {
        if (errno == ENOTTY) return true;   /* not a terminal (a FIFO or file): nothing to set */
        return raiseSerial("cannot configure", name);
    }
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(tcflag_t)CSIZE;
    tio.c_cflag |= p->bytesize == 5 ? CS5 : p->bytesize == 6 ? CS6 : p->bytesize == 7 ? CS7 : CS8;
    if (p->stopbits == 2) tio.c_cflag |= CSTOPB;
    else tio.c_cflag &= ~(tcflag_t)CSTOPB;
    tio.c_cflag &= ~(tcflag_t)(PARENB | PARODD);
    if (p->parity == 'E') tio.c_cflag |= PARENB;
    if (p->parity == 'O') tio.c_cflag |= PARENB | PARODD;
#ifdef CRTSCTS
    if (p->rtscts) tio.c_cflag |= CRTSCTS;
    else tio.c_cflag &= ~(tcflag_t)CRTSCTS;
#endif
    if (p->xonxoff) tio.c_iflag |= IXON | IXOFF;
    else tio.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY);
    tio.c_cc[VMIN] = 0;   /* reads wait in poll(), not in the driver */
    tio.c_cc[VTIME] = 0;
    bool known;
    speed_t sp = speedFor(p->baud, &known);
    if (!known) return vm_raise(vm.valueError, "unsupported baud rate %lld", (long long)p->baud);
    cfsetispeed(&tio, sp);
    cfsetospeed(&tio, sp);
    if (tcsetattr(p->fd, TCSANOW, &tio) != 0) return raiseSerial("cannot configure", name);
    return true;
#endif
}

static double nowSeconds(void) { return platform_clock(); }

/* reads up to n bytes, waiting at most `timeout` seconds in all (forever when < 0);
   stops early after `stop` (>= 0) was read */
static bool portRead(Port* p, int64_t n, double timeout, int stop, ObjList* out) {
    double deadline = timeout >= 0 ? nowSeconds() + timeout : 0;
    unsigned char buf[512];
    while ((int64_t)out->items.count < n) {
        int64_t want = n - out->items.count;
        if (stop >= 0) want = 1;   /* byte by byte, so nothing past the delimiter is consumed */
        if (want > (int64_t)sizeof buf) want = (int64_t)sizeof buf;
        double left = timeout >= 0 ? deadline - nowSeconds() : -1;
        if (timeout >= 0 && left <= 0) break;
#ifdef _WIN32
        DWORD got = 0;
        if (!ReadFile(p->h, buf, (DWORD)want, &got, NULL)) return raiseSerial("read failed on", NULL);
        if (got == 0) {
            Sleep(1);
            continue;
        }
        int count = (int)got;
#else
        struct pollfd pfd = {p->fd, POLLIN, 0};
        int ms = left < 0 ? -1 : (int)(left * 1000) + 1;
        int r = poll(&pfd, 1, ms > 100 || ms < 0 ? 100 : ms);   /* wake up regularly */
        if (r < 0) {
            if (errno == EINTR) continue;
            return raiseSerial("read failed on", NULL);
        }
        if (r == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) return vm_raise(serialError, "the device reports an error (disconnected?)");
        ssize_t got = read(p->fd, buf, (size_t)want);
        if (got < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return raiseSerial("read failed on", NULL);
        }
        if (got == 0) {
            if (pfd.revents & POLLHUP) break;   /* the other end went away */
            continue;
        }
        int count = (int)got;
#endif
        for (int i = 0; i < count; i++) listAppend(out, INT_VAL(buf[i]));
        if (stop >= 0 && buf[count - 1] == (unsigned char)stop) break;
    }
    return true;
}

/* ---------------------------------------------------------------- natives */

static bool numberArg(Value v, double* out) {
    if (IS_INT(v)) *out = (double)AS_INT(v);
    else if (IS_FLOAT(v)) *out = AS_FLOAT(v);
    else return false;
    return true;
}

/* _open(port, baudrate, bytesize, parity, stopbits, timeout, write_timeout, xonxoff, rtscts) */
NATIVE(se_open) {
    UNUSED;
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "the port must be a str such as '/dev/ttyUSB0' or 'COM3'");
    const char* name = AS_CSTRING(args[0]);
    Port* p = (Port*)calloc(1, sizeof(Port));
    p->baud = IS_INT(args[1]) ? AS_INT(args[1]) : 9600;
    p->bytesize = IS_INT(args[2]) ? (int)AS_INT(args[2]) : 8;
    p->parity = IS_STRING(args[3]) && AS_STRING(args[3])->length > 0 ? AS_CSTRING(args[3])[0] : 'N';
    p->stopbits = IS_INT(args[4]) ? (int)AS_INT(args[4]) : 1;
    p->timeout = -1;
    if (!IS_NIL(args[5]) && !numberArg(args[5], &p->timeout)) { free(p); return vm_raise(vm.typeError, "timeout must be a number or nil"); }
    p->writeTimeout = -1;
    if (!IS_NIL(args[6]) && !numberArg(args[6], &p->writeTimeout)) { free(p); return vm_raise(vm.typeError, "write_timeout must be a number or nil"); }
    p->xonxoff = !isFalsey(args[7]);
    p->rtscts = !isFalsey(args[8]);
    if (p->bytesize < 5 || p->bytesize > 8) { free(p); return vm_raise(vm.valueError, "bytesize must be 5..8"); }
    if (p->parity != 'N' && p->parity != 'E' && p->parity != 'O') { free(p); return vm_raise(vm.valueError, "parity must be 'N', 'E' or 'O'"); }
    if (p->stopbits != 1 && p->stopbits != 2) { free(p); return vm_raise(vm.valueError, "stopbits must be 1 or 2"); }
#ifdef _WIN32
    char path[300];
    /* COM10 and up only open through the \\.\ prefix; it works for every port */
    if (strncmp(name, "\\\\.\\", 4) == 0) snprintf(path, sizeof path, "%s", name);
    else snprintf(path, sizeof path, "\\\\.\\%s", name);
    p->h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (p->h == INVALID_HANDLE_VALUE) {
        free(p);
        return raiseSerial("could not open port", name);
    }
#else
    p->fd = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (p->fd < 0) {
        free(p);
        return raiseSerial("could not open port", name);
    }
    int flags = fcntl(p->fd, F_GETFL);
    fcntl(p->fd, F_SETFL, flags & ~O_NONBLOCK);
#endif
    p->open = true;
    if (!portConfigure(p, name)) {
        portClose(p);
        free(p);
        return false;
    }
    ObjInstance* in = newInstance(serialClass);
    in->foreign = p;
    in->foreignFree = portFree;
    RETURN(OBJ_VAL(in));
}

/* read(size=1): up to size bytes before the timeout */
NATIVE(se_read) {
    Port* p = getPort(args[0], true);
    if (!p) return false;
    int64_t n = 1;
    if (argc > 1 && !IS_NIL(args[1])) {
        if (!IS_INT(args[1]) || AS_INT(args[1]) < 0) return vm_raise(vm.valueError, "read() size must be a non-negative int");
        n = AS_INT(args[1]);
    }
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    bool ok = portRead(p, n, p->timeout, -1, out);
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(out));
}

/* read_until(expected=10, size=nil): up to and including the byte expected */
NATIVE(se_read_until) {
    Port* p = getPort(args[0], true);
    if (!p) return false;
    int stop = 10;
    if (argc > 1 && !IS_NIL(args[1])) {
        if (IS_INT(args[1])) stop = (int)AS_INT(args[1]);
        else if (IS_STRING(args[1]) && AS_STRING(args[1])->length == 1) stop = (unsigned char)AS_CSTRING(args[1])[0];
        else if (IS_LIST(args[1]) && AS_LIST(args[1])->items.count == 1 && IS_INT(AS_LIST(args[1])->items.values[0]))
            stop = (int)AS_INT(AS_LIST(args[1])->items.values[0]);
        else return vm_raise(vm.valueError, "read_until() expects a single byte");
    }
    int64_t n = INT64_MAX;
    if (argc > 2 && IS_INT(args[2])) n = AS_INT(args[2]);
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    bool ok = portRead(p, n, p->timeout, stop, out);
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(out));
}

/* write(data) -> bytes written */
NATIVE(se_write) {
    UNUSED;
    Port* p = getPort(args[0], true);
    if (!p) return false;
    unsigned char* data;
    int len;
    if (!toByteBuffer(args[1], "write()", &data, &len)) return false;
    int done = 0;
    while (done < len) {
#ifdef _WIN32
        DWORD w = 0;
        if (!WriteFile(p->h, data + done, (DWORD)(len - done), &w, NULL)) {
            free(data);
            return raiseSerial("write failed on", NULL);
        }
        if (w == 0) {
            free(data);
            return vm_raise(serialError, "write timeout");
        }
        done += (int)w;
#else
        ssize_t w = write(p->fd, data + done, (size_t)(len - done));
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                struct pollfd pfd = {p->fd, POLLOUT, 0};
                int ms = p->writeTimeout >= 0 ? (int)(p->writeTimeout * 1000) : -1;
                if (poll(&pfd, 1, ms) == 0) {
                    free(data);
                    return vm_raise(serialError, "write timeout");
                }
                continue;
            }
            free(data);
            return raiseSerial("write failed on", NULL);
        }
        done += (int)w;
#endif
    }
    free(data);
    RETURN(INT_VAL(done));
}

NATIVE(se_in_waiting) {
    UNUSED;
    Port* p = getPort(args[0], true);
    if (!p) return false;
#ifdef _WIN32
    COMSTAT st;
    DWORD errors;
    if (!ClearCommError(p->h, &errors, &st)) return raiseSerial("cannot query", NULL);
    RETURN(INT_VAL((int64_t)st.cbInQue));
#else
    int n = 0;
    if (ioctl(p->fd, FIONREAD, &n) != 0) return raiseSerial("cannot query", NULL);
    RETURN(INT_VAL(n));
#endif
}

NATIVE(se_flush) {
    UNUSED;
    Port* p = getPort(args[0], true);
    if (!p) return false;
#ifdef _WIN32
    FlushFileBuffers(p->h);
#else
    tcdrain(p->fd);
#endif
    RETURN(NIL_VAL);
}

static bool purge(Value self, bool input) {
    Port* p = getPort(self, true);
    if (!p) return false;
#ifdef _WIN32
    PurgeComm(p->h, input ? (PURGE_RXCLEAR | PURGE_RXABORT) : (PURGE_TXCLEAR | PURGE_TXABORT));
#else
    tcflush(p->fd, input ? TCIFLUSH : TCOFLUSH);
#endif
    return true;
}
NATIVE(se_reset_input) { UNUSED; if (!purge(args[0], true)) return false; RETURN(NIL_VAL); }
NATIVE(se_reset_output) { UNUSED; if (!purge(args[0], false)) return false; RETURN(NIL_VAL); }

/* _set_line(name, on): drives DTR or RTS (DTR low-high resets most Arduinos) */
NATIVE(se_set_line) {
    UNUSED;
    Port* p = getPort(args[0], true);
    if (!p) return false;
    bool dtr = IS_STRING(args[1]) && strcmp(AS_CSTRING(args[1]), "dtr") == 0;
    bool on = !isFalsey(args[2]);
#ifdef _WIN32
    EscapeCommFunction(p->h, dtr ? (on ? SETDTR : CLRDTR) : (on ? SETRTS : CLRRTS));
#else
    int bit = dtr ? TIOCM_DTR : TIOCM_RTS;
    ioctl(p->fd, on ? TIOCMBIS : TIOCMBIC, &bit);
#endif
    RETURN(NIL_VAL);
}

/* _get_line(name): CTS, DSR, RI or CD */
NATIVE(se_get_line) {
    UNUSED;
    Port* p = getPort(args[0], true);
    if (!p) return false;
    const char* name = IS_STRING(args[1]) ? AS_CSTRING(args[1]) : "";
#ifdef _WIN32
    DWORD st = 0;
    GetCommModemStatus(p->h, &st);
    DWORD bit = !strcmp(name, "cts") ? MS_CTS_ON : !strcmp(name, "dsr") ? MS_DSR_ON : !strcmp(name, "ri") ? MS_RING_ON : MS_RLSD_ON;
    RETURN(BOOL_VAL((st & bit) != 0));
#else
    int st = 0;
    if (ioctl(p->fd, TIOCMGET, &st) != 0) RETURN(BOOL_VAL(false));
    int bit = !strcmp(name, "cts") ? TIOCM_CTS : !strcmp(name, "dsr") ? TIOCM_DSR : !strcmp(name, "ri") ? TIOCM_RI : TIOCM_CD;
    RETURN(BOOL_VAL((st & bit) != 0));
#endif
}

NATIVE(se_send_break) {
    Port* p = getPort(args[0], true);
    if (!p) return false;
    double d = 0.25;
    if (argc > 1) numberArg(args[1], &d);
#ifdef _WIN32
    SetCommBreak(p->h);
    Sleep((DWORD)(d * 1000));
    ClearCommBreak(p->h);
#else
    (void)d;
    tcsendbreak(p->fd, 0);
#endif
    RETURN(NIL_VAL);
}

/* _settings(baud, bytesize, parity, stopbits, timeout, write_timeout, xonxoff, rtscts): reconfigure */
NATIVE(se_settings) {
    UNUSED;
    Port* p = getPort(args[0], false);
    if (!p) return false;
    if (IS_INT(args[1])) p->baud = AS_INT(args[1]);
    if (IS_INT(args[2])) p->bytesize = (int)AS_INT(args[2]);
    if (IS_STRING(args[3]) && AS_STRING(args[3])->length) p->parity = AS_CSTRING(args[3])[0];
    if (IS_INT(args[4])) p->stopbits = (int)AS_INT(args[4]);
    double t;
    p->timeout = IS_NIL(args[5]) ? -1 : (numberArg(args[5], &t) ? t : p->timeout);
    p->writeTimeout = IS_NIL(args[6]) ? -1 : (numberArg(args[6], &t) ? t : p->writeTimeout);
    p->xonxoff = !isFalsey(args[7]);
    p->rtscts = !isFalsey(args[8]);
    if (p->open && !portConfigure(p, "")) return false;
    RETURN(NIL_VAL);
}

NATIVE(se_close) {
    UNUSED;
    Port* p = getPort(args[0], false);
    if (!p) return false;
    portClose(p);
    RETURN(NIL_VAL);
}

NATIVE(se_is_open) {
    UNUSED;
    Port* p = getPort(args[0], false);
    if (!p) return false;
    RETURN(BOOL_VAL(p->open));
}

/* _ports(): [(device, description, hwid, vid, pid, serial_number), ...] of likely serial ports */
#ifndef _WIN32
static bool readSmall(const char* path, char* out, size_t n) {
    FILE* f = fopen(path, "r");
    if (!f) return false;
    size_t got = fread(out, 1, n - 1, f);
    fclose(f);
    while (got > 0 && (out[got - 1] == '\n' || out[got - 1] == '\r')) got--;
    out[got] = '\0';
    return got > 0;
}
#endif

static void addPort(ObjList* l, const char* dev, const char* desc, const char* hwid, int vid, int pid, const char* serialNo) {
    Value items[6];
    items[0] = OBJ_VAL(cstr(dev));
    vm_pushRoot(items[0]);
    items[1] = OBJ_VAL(cstr(desc));
    vm_pushRoot(items[1]);
    items[2] = OBJ_VAL(cstr(hwid));
    vm_pushRoot(items[2]);
    items[3] = vid >= 0 ? INT_VAL(vid) : NIL_VAL;
    items[4] = pid >= 0 ? INT_VAL(pid) : NIL_VAL;
    items[5] = serialNo && *serialNo ? OBJ_VAL(cstr(serialNo)) : NIL_VAL;
    vm_pushRoot(items[5]);
    listAppend(l, OBJ_VAL(newTuple(6, items)));
    for (int i = 0; i < 4; i++) vm_popRoot();
}

NATIVE(se_ports) {
    UNUSED;
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
#ifdef _WIN32
    char target[512];
    for (int i = 1; i <= 256; i++) {
        char name[16];
        snprintf(name, sizeof name, "COM%d", i);
        if (QueryDosDeviceA(name, target, sizeof target)) addPort(l, name, target, target, -1, -1, NULL);
    }
#elif defined(__linux__)
    DIR* d = opendir("/sys/class/tty");
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char devlink[600], driver[600];
            snprintf(devlink, sizeof devlink, "/sys/class/tty/%s/device", e->d_name);
            snprintf(driver, sizeof driver, "/sys/class/tty/%s/device/driver", e->d_name);
            if (access(devlink, F_OK) != 0) continue;   /* virtual consoles and ptys have no device */
            bool usb = strncmp(e->d_name, "ttyUSB", 6) == 0 || strncmp(e->d_name, "ttyACM", 6) == 0;
            char path[600], value[256], product[256] = "", serialNo[256] = "";
            int vid = -1, pid = -1;
            /* USB adapters: walk up to the USB device that has idVendor */
            const char* ups[] = {"..", "../..", "../../.."};
            for (int k = 0; k < 3 && vid < 0; k++) {
                snprintf(path, sizeof path, "/sys/class/tty/%s/device/%s/idVendor", e->d_name, ups[k]);
                if (readSmall(path, value, sizeof value)) {
                    vid = (int)strtol(value, NULL, 16);
                    snprintf(path, sizeof path, "/sys/class/tty/%s/device/%s/idProduct", e->d_name, ups[k]);
                    if (readSmall(path, value, sizeof value)) pid = (int)strtol(value, NULL, 16);
                    snprintf(path, sizeof path, "/sys/class/tty/%s/device/%s/product", e->d_name, ups[k]);
                    readSmall(path, product, sizeof product);
                    snprintf(path, sizeof path, "/sys/class/tty/%s/device/%s/serial", e->d_name, ups[k]);
                    readSmall(path, serialNo, sizeof serialNo);
                }
            }
            if (!usb && vid < 0 && strncmp(e->d_name, "ttyS", 4) == 0) {
                /* legacy UARTs: listed only when the driver says the port exists */
                char ttype[64];
                snprintf(path, sizeof path, "/sys/class/tty/%s/type", e->d_name);
                if (!readSmall(path, ttype, sizeof ttype) || strcmp(ttype, "0") == 0) continue;
            }
            char dev[300], hwid[300];
            snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
            if (vid >= 0) snprintf(hwid, sizeof hwid, "USB VID:PID=%04X:%04X%s%s", vid, pid, serialNo[0] ? " SER=" : "", serialNo);
            else snprintf(hwid, sizeof hwid, "n/a");
            addPort(l, dev, product[0] ? product : e->d_name, hwid, vid, pid, serialNo);
        }
        closedir(d);
    }
#else
    DIR* d = opendir("/dev");
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            const char* n = e->d_name;
            if (strncmp(n, "cu.", 3) != 0 && strncmp(n, "ttyU", 4) != 0) continue;
            if (strstr(n, "Bluetooth") || strstr(n, "debug-console")) continue;
            char dev[300];
            snprintf(dev, sizeof dev, "/dev/%s", n);
            addPort(l, dev, n, "n/a", -1, -1, NULL);
        }
        closedir(d);
    }
#endif
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

/* _pty(): (master Serial, slave device path), a connected pair for tests (POSIX only) */
NATIVE(se_pty) {
    UNUSED;
#ifdef _WIN32
    return vm_raise(serialError, "pseudo-terminals are not available on Windows");
#else
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0 || grantpt(fd) != 0 || unlockpt(fd) != 0) return raiseSerial("cannot create a pseudo-terminal", NULL);
    const char* slave = ptsname(fd);
    if (!slave) {
        close(fd);
        return raiseSerial("cannot create a pseudo-terminal", NULL);
    }
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tcsetattr(fd, TCSANOW, &tio);
    }
    Port* p = (Port*)calloc(1, sizeof(Port));
    p->fd = fd;
    p->open = true;
    p->baud = 9600;
    p->bytesize = 8;
    p->parity = 'N';
    p->stopbits = 1;
    p->timeout = 1;
    p->writeTimeout = -1;
    ObjInstance* in = newInstance(serialClass);
    in->foreign = p;
    in->foreignFree = portFree;
    vm_pushRoot(OBJ_VAL(in));
    Value items[2] = {OBJ_VAL(in), OBJ_VAL(cstr(slave))};
    vm_pushRoot(items[1]);
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
#endif
}

static ObjModule* initSerial(void) {
    ObjString* name = cstr("serial");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    serialClass = defineNativeClass(g, "_Port", NULL);
    serialError = defineNativeClass(g, "SerialException", vm.ioError);
    vm_addObjRoot((Obj**)&serialClass);
    vm_addObjRoot((Obj**)&serialError);
    Table* pm = &serialClass->methods;
    defineNative(pm, "read", se_read, 1, 2);
    defineNative(pm, "read_until", se_read_until, 1, 3);
    defineNative(pm, "write", se_write, 2, 2);
    defineNative(pm, "in_waiting", se_in_waiting, 1, 1);
    defineNative(pm, "flush", se_flush, 1, 1);
    defineNative(pm, "reset_input_buffer", se_reset_input, 1, 1);
    defineNative(pm, "reset_output_buffer", se_reset_output, 1, 1);
    defineNative(pm, "set_line", se_set_line, 3, 3);
    defineNative(pm, "get_line", se_get_line, 2, 2);
    defineNative(pm, "send_break", se_send_break, 1, 2);
    defineNative(pm, "settings", se_settings, 9, 9);
    defineNative(pm, "close", se_close, 1, 1);
    defineNative(pm, "is_open", se_is_open, 1, 1);
    defineNative(g, "_open", se_open, 9, 9);
    defineNative(g, "_ports", se_ports, 0, 0);
    defineNative(g, "_pty", se_pty, 0, 0);
    vm_pop();
    vm_pop();
    return m;
}

void registerSerial(void) { registerNativeModule("serial", initSerial); }
