/* Integer to decimal text for the streaming encoders, without snprintf. No NUL
 * is written; the result is the new write position, or NULL if it did not fit. */
#ifndef INTFMT_H
#define INTFMT_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MAX_UINT32_STR_LEN 11  // Max digits for uint32_t (4294967295) + null

/**
 * @brief Converts uint32 to string without snprintf overhead.
 *
 * @param value  The value to convert
 * @param buf    Output buffer pointer
 * @param rem    Remaining space in buffer
 * @return Updated buffer pointer, or NULL if insufficient space
 */
static inline char* uint32_to_str(uint32_t value, char* buf, size_t rem) {
    if (rem == 0) {
        return NULL;  // No space - signal error
    }

    if (value == 0) {
        *buf++ = '0';
        return buf;
    }

    char temp[MAX_UINT32_STR_LEN];
    int len = 0;
    while (value > 0) {
        temp[len++] = '0' + (value % 10);
        value /= 10;
    }

    // Check if we have enough space
    if ((size_t)len > rem) {
        return NULL;  // Not enough space - signal error
    }

    while (len > 0) {
        *buf++ = temp[--len];
    }

    return buf;
}

/**
 * @brief Converts signed int to string, handles INT_MIN edge case.
 *
 * @param value  The value to convert
 * @param buf    Output buffer pointer
 * @param rem    Remaining space in buffer
 * @return Updated buffer pointer, or NULL if insufficient space
 */
static inline char* int_to_str(int value, char* buf, size_t rem) {
    // Handle INT_MIN special case (-2147483648 cannot be negated safely)
    if (value == INT_MIN) {
        const char* str = "-2147483648";
        size_t len = strlen(str);  // Calculate length programmatically
        if (len > rem) {
            return NULL;  // Not enough space - signal error
        }
        while (*str) {
            *buf++ = *str++;
        }
        return buf;
    }

    if (value < 0) {
        if (rem == 0) {
            return NULL;  // No space for minus sign - signal error
        }
        *buf++ = '-';
        rem--;
        value = -value;
    }
    return uint32_to_str((uint32_t)value, buf, rem);  // Can return NULL
}

#endif /* INTFMT_H */
