/* The few C library functions the loader needs. memset/memcpy go byte by
 * byte: with the MMU off, Normal-memory attributes are absent and unaligned
 * word accesses fault, so no word tricks on unknown pointers. */
#include "sdboot.h"

void *memset(void *d, int c, unsigned n)
{
    uint8_t *p = d;

    while (n--)
        *p++ = (uint8_t)c;
    return d;
}

void *memcpy(void *d, const void *s, unsigned n)
{
    uint8_t *p = d;
    const uint8_t *q = s;

    while (n--)
        *p++ = *q++;
    return d;
}

/* printf subset: %s %c %d %u %x %X, with an optional 0 flag and width. */
int vformat(char *out, int size, const char *fmt, va_list ap)
{
    int n = 0;

#define PUT(ch) do { if (n < size - 1) out[n] = (ch); n++; } while (0)
    for (; *fmt; fmt++) {
        char digits[12];
        int width = 0, pad = ' ', len = 0, neg = 0;
        uint32_t v, base;
        const char *s;

        if (*fmt != '%') {
            PUT(*fmt);
            continue;
        }
        if (*++fmt == '0')
            pad = '0', fmt++;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + *fmt++ - '0';
        if (*fmt == 'l')                /* long is 32 bits: as without */
            fmt++;
        switch (*fmt) {
        case 's':
            for (s = va_arg(ap, const char *); *s; s++, width--)
                PUT(*s);
            while (width-- > 0)
                PUT(' ');
            continue;
        case 'c':
            PUT((char)va_arg(ap, int));
            continue;
        case 'd':
            v = va_arg(ap, int);
            if ((int32_t)v < 0)
                neg = 1, v = -v;
            base = 10;
            break;
        case 'u':
            v = va_arg(ap, uint32_t), base = 10;
            break;
        case 'x':
        case 'X':
            v = va_arg(ap, uint32_t), base = 16;
            break;
        default:
            PUT(*fmt ? *fmt : '%');
            if (!*fmt)
                fmt--;
            continue;
        }
        do
            digits[len++] = "0123456789abcdef"[v % base] - (*fmt == 'X' && v % base > 9 ? 32 : 0);
        while (v /= base);
        if (neg && pad == '0')
            PUT('-');
        for (width -= len + neg; width > 0; width--)
            PUT(pad);
        if (neg && pad != '0')
            PUT('-');
        while (len)
            PUT(digits[--len]);
    }
    out[n < size ? n : size - 1] = 0;
    return n;
#undef PUT
}
