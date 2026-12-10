/* The board and machine modules of the ESP32 port: the hardware behind the same board API that
   the PC simulates (src/stdlib/board.cppr) and that compiled sketches use. The CopperLang
   parts (run, stop, clamp, Pin, ADC, PWM...) are in src/stdlib/_board.cppr and _machine.cppr. */
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/uart.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

#include "builtins.h"
#include "console.h"
#include "memory.h"
#include "object.h"
#include "vm.h"


static bool pinArg(Value v, const char* fname, int* out) {
    int64_t p;
    if (!argInt(v, fname, 1, &p)) return false;
    if (p < 0 || p >= GPIO_NUM_MAX || !GPIO_IS_VALID_GPIO((gpio_num_t)p))
        return vm_raise(vm.valueError, "%s(): GPIO %lld does not exist on this chip", fname, (long long)p);
#if CONFIG_IDF_TARGET_ESP32
    if (p >= 6 && p <= 11)   /* touching them stops the flash, and the program with it */
        return vm_raise(vm.valueError, "%s(): GPIO %lld is wired to the flash chip on ESP32 modules: pick another pin",
                        fname, (long long)p);
#endif
    *out = (int)p;
    return true;
}

/* a pin that drives something: not one of the input-only pins (34-39 on an ESP32) */
static bool outPinArg(Value v, const char* fname, int* out) {
    if (!pinArg(v, fname, out)) return false;
    if (!GPIO_IS_VALID_OUTPUT_GPIO((gpio_num_t)*out))
        return vm_raise(vm.valueError, "%s(): GPIO %d is input only", fname, *out);
    return true;
}

/* ---------------- PWM (LEDC) ---------------- */

static int8_t pwmPins[LEDC_CHANNEL_MAX];
static bool pwmReady;

static void pwmInit(void) {
    if (pwmReady) return;
    for (int i = 0; i < LEDC_CHANNEL_MAX; i++) pwmPins[i] = -1;
    pwmReady = true;
}

static void pwmOff(int pin) {
    if (!pwmReady) return;
    for (int i = 0; i < LEDC_CHANNEL_MAX; i++)
        if (pwmPins[i] == pin) {
            ledc_stop(LEDC_LOW_SPEED_MODE, (ledc_channel_t)i, 0);
            pwmPins[i] = -1;
            gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT_OUTPUT);
        }
}

/* the channel of pin (set up with freq Hz and 10-bit duty), or -1 when all are taken */
static int pwmChannel(int pin, uint32_t freq, ledc_timer_bit_t bits, ledc_timer_t timer) {
    pwmInit();
    for (int i = 0; i < LEDC_CHANNEL_MAX; i++)
        if (pwmPins[i] == pin) return i;
    for (int i = 0; i < LEDC_CHANNEL_MAX; i++) {
        if (pwmPins[i] >= 0) continue;
        ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = bits, .timer_num = timer,
                                 .freq_hz = freq, .clk_cfg = LEDC_AUTO_CLK};
        if (ledc_timer_config(&t) != ESP_OK) return -1;
        ledc_channel_config_t c = {.gpio_num = pin, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = (ledc_channel_t)i,
                                   .timer_sel = timer, .duty = 0, .hpoint = 0};
        if (ledc_channel_config(&c) != ESP_OK) return -1;
        pwmPins[i] = (int8_t)pin;
        return i;
    }
    return -1;
}

/* ---------------- board ---------------- */

NATIVE(b_pin_mode) {
    UNUSED;
    int pin;
    int64_t mode;
    if (!pinArg(args[0], "pin_mode", &pin) || !argInt(args[1], "pin_mode", 2, &mode)) return false;
    if (mode < 0 || mode > 3) return vm_raise(vm.valueError, "pin_mode takes INPUT, OUTPUT, INPUT_PULLUP or INPUT_PULLDOWN");
    if (mode == 1 && !GPIO_IS_VALID_OUTPUT_GPIO((gpio_num_t)pin))
        return vm_raise(vm.valueError, "pin_mode(): GPIO %d is input only", pin);
    if (mode > 1 && !GPIO_IS_VALID_OUTPUT_GPIO((gpio_num_t)pin))
        return vm_raise(vm.valueError, "pin_mode(): GPIO %d has no pull resistors: add one and use INPUT", pin);
    pwmOff(pin);
    gpio_reset_pin((gpio_num_t)pin);
    gpio_set_direction((gpio_num_t)pin, mode == 1 ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_INPUT);
    gpio_set_pull_mode((gpio_num_t)pin, mode == 2 ? GPIO_PULLUP_ONLY : mode == 3 ? GPIO_PULLDOWN_ONLY : GPIO_FLOATING);
    RETURN(NIL_VAL);
}

NATIVE(b_digital_write) {
    UNUSED;
    int pin;
    if (!outPinArg(args[0], "digital_write", &pin)) return false;
    pwmOff(pin);
    bool on = IS_BOOL(args[1]) ? AS_BOOL(args[1]) : !(IS_INT(args[1]) && AS_INT(args[1]) == 0);
    gpio_set_level((gpio_num_t)pin, on ? 1 : 0);
    RETURN(NIL_VAL);
}

NATIVE(b_digital_read) {
    UNUSED;
    int pin;
    if (!pinArg(args[0], "digital_read", &pin)) return false;
    RETURN(INT_VAL(gpio_get_level((gpio_num_t)pin)));
}

static adc_oneshot_unit_handle_t adcUnits[2];

NATIVE(b_analog_read) {
    UNUSED;
    int pin;
    if (!pinArg(args[0], "analog_read", &pin)) return false;
    adc_unit_t unit;
    adc_channel_t ch;
    if (adc_oneshot_io_to_channel(pin, &unit, &ch) != ESP_OK)
        return vm_raise(vm.valueError, "analog_read(): GPIO %d has no analog input", pin);
    int u = unit == ADC_UNIT_1 ? 0 : 1;
    if (!adcUnits[u]) {
        adc_oneshot_unit_init_cfg_t cfg = {.unit_id = unit};
        if (adc_oneshot_new_unit(&cfg, &adcUnits[u]) != ESP_OK) return vm_raise(vm.ioError, "analog_read(): no ADC");
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
    adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
#else
    adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_11, .bitwidth = ADC_BITWIDTH_12};
#endif
    adc_oneshot_config_channel(adcUnits[u], ch, &cc);
    int v = 0;
    if (adc_oneshot_read(adcUnits[u], ch, &v) != ESP_OK)
        return vm_raise(vm.ioError, "analog_read(): GPIO %d could not be read (Wi-Fi uses ADC2)", pin);
    RETURN(INT_VAL(v));
}

NATIVE(b_analog_write) {
    UNUSED;
    int pin;
    int64_t v;
    if (!outPinArg(args[0], "analog_write", &pin) || !argInt(args[1], "analog_write", 2, &v)) return false;
    int ch = pwmChannel(pin, 5000, LEDC_TIMER_8_BIT, LEDC_TIMER_0);
    if (ch < 0) return vm_raise(vm.valueError, "analog_write(): no PWM channel left");
    uint32_t d = v < 0 ? 0 : v > 255 ? 255 : (uint32_t)v;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, d);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
    RETURN(NIL_VAL);
}

/* Waits at least ms milliseconds, like Arduino's delay(): whole ticks while more than two are
 * left (vTaskDelay(n) can return up to a tick early), then the rest exactly. With interruptible,
 * it sleeps at most 20 ms at a time so that Ctrl-C can stop a long delay. */
static bool waitMs(int64_t ms, bool interruptible) {
    if (ms <= 0) return true;
    int64_t end = esp_timer_get_time() + ms * 1000;
    const int64_t tick = (int64_t)portTICK_PERIOD_MS * 1000;
    int64_t left;
    while ((left = end - esp_timer_get_time()) > 0) {
        if (left > 2 * tick) {
            int64_t step = left - tick;
            if (interruptible && step > 20000) step = 20000;
            vTaskDelay((TickType_t)(step / tick));
        } else {
            esp_rom_delay_us((uint32_t)left);
        }
        if (interruptible && console_poll_interrupt()) return vm_raise(vm.keyboardInterrupt, "");
    }
    return true;
}

static void delayMs(int64_t ms) { waitMs(ms, false); }

static bool sleepMs(int64_t ms) { return waitMs(ms, true); }

NATIVE(b_delay) {
    UNUSED;
    double ms;
    if (!argNumber(args[0], "delay", 1, &ms)) return false;
    if (!sleepMs((int64_t)ms)) return false;
    RETURN(NIL_VAL);
}

NATIVE(b_delay_us) {
    UNUSED;
    int64_t us;
    if (!argInt(args[0], "delay_us", 1, &us)) return false;
    if (us >= 10000) {
        delayMs(us / 1000);
        us %= 1000;
    }
    if (us > 0) esp_rom_delay_us((uint32_t)us);
    RETURN(NIL_VAL);
}

NATIVE(b_millis) {
    UNUSED;
    RETURN(INT_VAL(esp_timer_get_time() / 1000));
}

NATIVE(b_micros) {
    UNUSED;
    RETURN(INT_VAL(esp_timer_get_time()));
}

NATIVE(b_serial_begin) {
    UNUSED;
    RETURN(NIL_VAL);   /* the console runs at the configured speed (115200 by default) */
}

NATIVE(b_serial_available) {
    UNUSED;
    RETURN(INT_VAL(console_available()));
}

NATIVE(b_serial_read) {
    UNUSED;
    RETURN(INT_VAL(console_getc(0)));
}

NATIVE(b_tone) {
    int pin;
    int64_t freq, ms = 0;
    if (!outPinArg(args[0], "tone", &pin) || !argInt(args[1], "tone", 2, &freq)) return false;
    if (argc > 2 && !argInt(args[2], "tone", 3, &ms)) return false;
    if (freq <= 0) RETURN(NIL_VAL);
    pwmOff(pin);
    int ch = pwmChannel(pin, (uint32_t)freq, LEDC_TIMER_10_BIT, LEDC_TIMER_1);
    if (ch < 0) return vm_raise(vm.valueError, "tone(): no PWM channel left");
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_1, (uint32_t)freq);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, 512);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
    if (ms > 0) {
        bool ok = sleepMs(ms);
        pwmOff(pin);
        if (!ok) return false;
    }
    RETURN(NIL_VAL);
}

NATIVE(b_no_tone) {
    UNUSED;
    int pin;
    if (!pinArg(args[0], "no_tone", &pin)) return false;
    pwmOff(pin);
    RETURN(NIL_VAL);
}

/* ---------------- machine ---------------- */

NATIVE(m_reset) {
    UNUSED;
    fflush(stdout);
    esp_restart();
    RETURN(NIL_VAL);
}

NATIVE(m_freq) {
    UNUSED;
    RETURN(INT_VAL((int64_t)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000));
}

NATIVE(m_unique_id) {
    UNUSED;
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 0; i < 6; i++) writeValueArray(&l->items, INT_VAL(mac[i]));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(m_mem_free) {
    UNUSED;
    RETURN(INT_VAL((int64_t)heap_caps_get_free_size(MALLOC_CAP_8BIT)));
}

NATIVE(m_mem_used) {
    UNUSED;
    RETURN(INT_VAL((int64_t)vm.bytesAllocated));   /* by CopperLang objects */
}

NATIVE(m_stack_free) {
    UNUSED;   /* the least free stack this task has had (the high-water mark), in bytes */
    RETURN(INT_VAL((int64_t)uxTaskGetStackHighWaterMark(NULL) * (int64_t)sizeof(StackType_t)));
}

NATIVE(m_deepsleep) {
    int64_t ms = 0;
    if (argc > 0 && !argInt(args[0], "deepsleep", 1, &ms)) return false;
    fflush(stdout);
    if (ms > 0) esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000u);
    esp_deep_sleep_start();
    RETURN(NIL_VAL);
}

NATIVE(m_reset_cause) {
    UNUSED;
    RETURN(INT_VAL((int64_t)esp_reset_reason()));
}

/* _pwm(pin, freq, duty): 10-bit PWM at any frequency (machine.PWM), on its own timer */
NATIVE(m_pwm) {
    UNUSED;
    int pin;
    int64_t freq, duty;
    if (!outPinArg(args[0], "PWM", &pin) || !argInt(args[1], "PWM", 2, &freq) || !argInt(args[2], "PWM", 3, &duty))
        return false;
    if (freq <= 0 || freq > 40000000) return vm_raise(vm.valueError, "PWM frequency out of range");
    int ch = pwmChannel(pin, (uint32_t)freq, LEDC_TIMER_10_BIT, LEDC_TIMER_2);
    if (ch < 0) return vm_raise(vm.valueError, "PWM: no channel left");
    if (ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_2, (uint32_t)freq) != ESP_OK)
        return vm_raise(vm.valueError, "PWM: frequency %lld is not possible", (long long)freq);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, duty < 0 ? 0 : duty > 1023 ? 1023 : (uint32_t)duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
    RETURN(NIL_VAL);
}

NATIVE(m_pwm_stop) {
    UNUSED;
    int pin;
    if (!pinArg(args[0], "PWM", &pin)) return false;
    pwmOff(pin);
    RETURN(NIL_VAL);
}

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static ObjModule* initBoard(void) {
    ObjModule* m = makeModule("board");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    static const struct { const char* name; NativeFn fn; int min, max; } fns[] = {
        {"pin_mode", b_pin_mode, 2, 2}, {"digital_write", b_digital_write, 2, 2}, {"digital_read", b_digital_read, 1, 1},
        {"analog_read", b_analog_read, 1, 1}, {"analog_write", b_analog_write, 2, 2}, {"delay", b_delay, 1, 1},
        {"delay_us", b_delay_us, 1, 1}, {"millis", b_millis, 0, 0}, {"micros", b_micros, 0, 0},
        {"serial_begin", b_serial_begin, 1, 1}, {"serial_available", b_serial_available, 0, 0},
        {"serial_read", b_serial_read, 0, 0}, {"tone", b_tone, 2, 3}, {"no_tone", b_no_tone, 1, 1}, {NULL, NULL, 0, 0}};
    for (int i = 0; fns[i].name; i++) defineNative(g, fns[i].name, fns[i].fn, fns[i].min, fns[i].max);
    static const struct { const char* name; int value; } consts[] = {
        {"HIGH", 1}, {"LOW", 0}, {"INPUT", 0}, {"OUTPUT", 1}, {"INPUT_PULLUP", 2}, {"INPUT_PULLDOWN", 3},
        {"LED_BUILTIN", 2}, {"A0", 36}, {"A3", 39}, {"A4", 32}, {"A5", 33}, {"A6", 34}, {"A7", 35}, {NULL, 0}};
    for (int i = 0; consts[i].name; i++) defineValue(g, consts[i].name, INT_VAL(consts[i].value));
    vm_pop();
    return m;
}

static ObjModule* initMachine(void) {
    ObjModule* m = makeModule("machine");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    defineNative(g, "reset", m_reset, 0, 0);
    defineNative(g, "freq", m_freq, 0, 1);
    defineNative(g, "unique_id", m_unique_id, 0, 0);
    defineNative(g, "mem_free", m_mem_free, 0, 0);
    defineNative(g, "mem_used", m_mem_used, 0, 0);
    defineNative(g, "deepsleep", m_deepsleep, 0, 1);
    defineNative(g, "stack_free", m_stack_free, 0, 0);
    defineNative(g, "reset_cause", m_reset_cause, 0, 0);
    defineNative(g, "_pwm", m_pwm, 3, 3);
    defineNative(g, "_pwm_stop", m_pwm_stop, 1, 1);
    vm_pop();
    return m;
}

void registerBoard(void) {
    registerNativeModule("board", initBoard);
    registerNativeModule("machine", initMachine);
}
