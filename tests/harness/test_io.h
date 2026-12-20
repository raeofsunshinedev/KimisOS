#pragma once
#include <stdint.h>
#include <stdarg.h>

#define COM1 0x3f8
#define DEBUG_EXIT_PORT 0xf4

static inline void t_outb(uint16_t port, uint8_t val) {
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t t_inb(uint16_t port) {
    uint8_t val;
    asm volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline uint32_t t_read_eflags(void) {
    uint32_t f;
    asm volatile("pushfl; popl %0" : "=r"(f));
    return f;
}

static inline uint32_t t_read_cr3(void) {
    uint32_t v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void t_write_cr3(uint32_t v) {
    asm volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

static inline void t_serial_init(void) {
    t_outb(COM1 + 1, 0x00);
    t_outb(COM1 + 3, 0x80);
    t_outb(COM1 + 0, 0x03);
    t_outb(COM1 + 1, 0x00);
    t_outb(COM1 + 3, 0x03);
    t_outb(COM1 + 2, 0xC7);
    t_outb(COM1 + 4, 0x0B);
}

static inline void t_putc(char c) {
    while ((t_inb(COM1 + 5) & 0x20) == 0) {}
    t_outb(COM1, (uint8_t)c);
}

static inline void t_puts(const char *s) {
    while (*s) {
        t_putc(*s++);
    }
}

static inline void t_puthex(uint32_t val) {
    static const char hex[] = "0123456789abcdef";
    t_puts("0x");
    for (int i = 28; i >= 0; i -= 4) {
        t_putc(hex[(val >> i) & 0xf]);
    }
}

static inline void t_putdec(uint32_t val) {
    char buf[16];
    int i = 0;
    if (val == 0) {
        t_putc('0');
        return;
    }
    while (val > 0) {
        buf[i++] = (char)('0' + (val % 10));
        val /= 10;
    }
    while (i > 0) {
        t_putc(buf[--i]);
    }
}

static inline void t_vprintf(const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            t_putc(*p);
            continue;
        }
        p++;
        if (!*p) break;
        switch (*p) {
            case 's': {
                const char *s = va_arg(ap, const char *);
                t_puts(s ? s : "(null)");
                break;
            }
            case 'x':
            case 'p':
                t_puthex(va_arg(ap, uint32_t));
                break;
            case 'd':
            case 'u':
                t_putdec(va_arg(ap, uint32_t));
                break;
            case 'c':
                t_putc((char)va_arg(ap, int));
                break;
            case '%':
                t_putc('%');
                break;
            default:
                t_putc('%');
                t_putc(*p);
                break;
        }
    }
}

static inline void t_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    t_vprintf(fmt, ap);
    va_end(ap);
}

static inline void __attribute__((noreturn)) t_exit(int pass) {
    uint32_t code = pass ? 0x10u : 0x11u;
    asm volatile("outl %0, %1" : : "a"(code), "Nd"((uint16_t)DEBUG_EXIT_PORT));
    for (;;) {
        asm volatile("cli; hlt");
    }
}

static inline void t_fail(const char *msg) {
    t_puts("FAIL: ");
    t_puts(msg);
    t_puts("\nTEST_RESULT=FAIL\n");
    t_exit(0);
}

static inline void t_pass(const char *msg) {
    t_puts("PASS: ");
    t_puts(msg);
    t_puts("\nTEST_RESULT=PASS\n");
    t_exit(1);
}

#define T_ASSERT(cond, msg) do { \
    if (!(cond)) { \
        t_puts("ASSERTION FAILED: "); \
        t_puts(msg); \
        t_puts("\n"); \
        t_fail(msg); \
    } \
} while (0)
