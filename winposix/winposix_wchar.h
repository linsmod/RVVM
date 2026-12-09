/*
 * winposix_wchar.h - UTF-8 <-> UTF-16 conversion, for the Win32 wide-char
 * entry points (CreateProcessW, MultiByteToWideChar callers, ...).
 *
 * Self-contained on purpose: the layer does not pull in a general string
 * utility header. Both functions return a malloc'd NUL-terminated buffer the
 * caller frees, or NULL on invalid input / allocation failure.
 */

#ifndef WINPOSIX_WCHAR_H
#define WINPOSIX_WCHAR_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Decode one UTF-8 code point. Returns the bytes consumed (0 when invalid),
 * and writes the code point to *cp. */
static inline size_t wp_utf8_decode(const char* str, size_t size, uint32_t* cp)
{
    const unsigned char* s = (const unsigned char*)str;
    uint32_t             c = 0;
    size_t               n = 0;
    if (!size) {
        return 0;
    }
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    } else if ((s[0] & 0xE0) == 0xC0) {
        c = s[0] & 0x1F;
        n = 2;
    } else if ((s[0] & 0xF0) == 0xE0) {
        c = s[0] & 0x0F;
        n = 3;
    } else if ((s[0] & 0xF8) == 0xF0) {
        c = s[0] & 0x07;
        n = 4;
    } else {
        return 0;
    }
    if (size < n) {
        return 0;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
        c = (c << 6) | (s[i] & 0x3F);
    }
    /* Reject overlong / out-of-range sequences. */
    if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) || (n == 4 && c < 0x10000) || c > 0x10FFFF) {
        return 0;
    }
    *cp = c;
    return n;
}

/* Encode one code point as UTF-16 into @out (capacity @cap in units).
 * Returns the units written (0 when it does not fit / is invalid). */
static inline size_t wp_utf16_encode(uint16_t* out, size_t cap, uint32_t cp)
{
    if (cp < 0x10000) {
        if (cp >= 0xD800 && cp <= 0xDFFF) {
            return 0; /* surrogate: not a scalar value */
        }
        if (cap < 1) {
            return 0;
        }
        out[0] = (uint16_t)cp;
        return 1;
    }
    if (cp > 0x10FFFF) {
        return 0;
    }
    if (cap < 2) {
        return 0;
    }
    cp -= 0x10000;
    out[0] = (uint16_t)(0xD800 | (cp >> 10));
    out[1] = (uint16_t)(0xDC00 | (cp & 0x3FF));
    return 2;
}

/* Decode one UTF-16 unit pair into a code point. Returns units consumed. */
static inline size_t wp_utf16_decode(const uint16_t* str, size_t size, uint32_t* cp)
{
    if (!size) {
        return 0;
    }
    if (str[0] < 0xD800 || str[0] > 0xDFFF) {
        *cp = str[0];
        return 1;
    }
    if (str[0] > 0xDBFF || size < 2 || str[1] < 0xDC00 || str[1] > 0xDFFF) {
        return 0;
    }
    *cp = 0x10000 + (((uint32_t)(str[0] - 0xD800) << 10) | (str[1] - 0xDC00));
    return 2;
}

static inline uint16_t* wp_utf8_to_utf16(const char* str_u8)
{
    size_t    size_u16 = 16;
    size_t    pos_u16  = 0;
    size_t    size_u8  = 0;
    size_t    pos_u8   = 0;
    uint16_t* str_u16  = (uint16_t*)malloc((size_u16 + 1) * sizeof(uint16_t));
    if (!str_u16) {
        return NULL;
    }
    while (str_u8 && str_u8[size_u8]) {
        size_u8++;
    }
    while (pos_u8 < size_u8) {
        uint32_t code = 0;
        size_t   b_u8 = wp_utf8_decode(str_u8 + pos_u8, size_u8 - pos_u8, &code);
        if (!b_u8) {
            free(str_u16);
            return NULL;
        }
        size_t b_u16 = wp_utf16_encode(str_u16 + pos_u16, size_u16 - pos_u16, code);
        if (b_u16) {
            pos_u16 += b_u16;
            pos_u8  += b_u8;
        } else if (size_u16 - pos_u16 < 2) {
            size_u16 += size_u16 >> 2;
            uint16_t* grown = (uint16_t*)realloc(str_u16, (size_u16 + 1) * sizeof(uint16_t));
            if (!grown) {
                free(str_u16);
                return NULL;
            }
            str_u16 = grown;
        } else {
            free(str_u16);
            return NULL;
        }
    }
    str_u16[pos_u16] = 0;
    return str_u16;
}

static inline char* wp_utf16_to_utf8(const uint16_t* str_u16)
{
    size_t size_u8  = 16;
    size_t pos_u8   = 0;
    size_t size_u16 = 0;
    size_t pos_u16  = 0;
    char*  str_u8   = (char*)malloc(size_u8 + 1);
    if (!str_u8) {
        return NULL;
    }
    while (str_u16 && str_u16[size_u16]) {
        size_u16++;
    }
    while (pos_u16 < size_u16) {
        uint32_t code  = 0;
        size_t   b_u16 = wp_utf16_decode(str_u16 + pos_u16, size_u16 - pos_u16, &code);
        if (!b_u16) {
            free(str_u8);
            return NULL;
        }
        /* Encode into the remaining space. */
        size_t need = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (size_u8 - pos_u8 < need) {
            size_u8 += size_u8 >> 2;
            char* grown = (char*)realloc(str_u8, size_u8 + 1);
            if (!grown) {
                free(str_u8);
                return NULL;
            }
            str_u8 = grown;
            continue;
        }
        if (need == 1) {
            str_u8[pos_u8++] = (char)code;
        } else if (need == 2) {
            str_u8[pos_u8++] = (char)(0xC0 | (code >> 6));
            str_u8[pos_u8++] = (char)(0x80 | (code & 0x3F));
        } else if (need == 3) {
            str_u8[pos_u8++] = (char)(0xE0 | (code >> 12));
            str_u8[pos_u8++] = (char)(0x80 | ((code >> 6) & 0x3F));
            str_u8[pos_u8++] = (char)(0x80 | (code & 0x3F));
        } else {
            str_u8[pos_u8++] = (char)(0xF0 | (code >> 18));
            str_u8[pos_u8++] = (char)(0x80 | ((code >> 12) & 0x3F));
            str_u8[pos_u8++] = (char)(0x80 | ((code >> 6) & 0x3F));
            str_u8[pos_u8++] = (char)(0x80 | (code & 0x3F));
        }
        pos_u16 += b_u16;
    }
    str_u8[pos_u8] = 0;
    return str_u8;
}

#endif /* WINPOSIX_WCHAR_H */
