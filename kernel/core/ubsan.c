/*
 * ubsan.c - Handlers for -fsanitize=undefined, which panic where the undefined behaviour is.
 */

#include <stdint.h>

#include "panic.h"

// Layouts and names below are GCC's: it emits the data and the calls.
struct ubsan_location {
    const char *file;
    uint32_t line;
    uint32_t column;
};

struct ubsan_type_mismatch {
    struct ubsan_location loc;
    const void *type;
    uint8_t log_alignment;
    uint8_t check_kind;
};

/*
 * A macro, so that the backtrace starts at the handler's caller. Once a panic is under way it
 * does nothing: undefined behaviour in the report must not cut the report short.
 */
#define UBSAN_PANIC(msg, loc)                                                 \
    do {                                                                      \
        if (!kernel_panicked) {                                               \
            panic_full((msg), (loc)->file, (int)(loc)->line,                  \
                       (unsigned long)__builtin_frame_address(0), (void *)0); \
        }                                                                     \
    } while (0)

/*
 * The data each check passes first starts with its location. The operands that follow in
 * registers are not reported, so these handlers do not declare them.
 */
#define UBSAN_HANDLER(check, msg)                                  \
    void __ubsan_handle_##check(const struct ubsan_location *loc); \
    void __ubsan_handle_##check(const struct ubsan_location *loc)  \
    {                                                              \
        UBSAN_PANIC("UBSan: " msg, loc);                           \
    }

UBSAN_HANDLER(add_overflow, "signed addition overflow")
UBSAN_HANDLER(sub_overflow, "signed subtraction overflow")
UBSAN_HANDLER(mul_overflow, "signed multiplication overflow")
UBSAN_HANDLER(negate_overflow, "signed negation overflow")
UBSAN_HANDLER(divrem_overflow, "division by zero or overflow")
UBSAN_HANDLER(shift_out_of_bounds, "shift out of range")
UBSAN_HANDLER(out_of_bounds, "array index out of bounds")
UBSAN_HANDLER(pointer_overflow, "pointer arithmetic overflow")
UBSAN_HANDLER(load_invalid_value, "load of a value its type cannot hold")
UBSAN_HANDLER(nonnull_arg, "NULL passed as a nonnull argument")
UBSAN_HANDLER(invalid_builtin, "invalid argument to a builtin")

void __ubsan_handle_type_mismatch_v1(const struct ubsan_type_mismatch *data, uintptr_t ptr);
void __ubsan_handle_type_mismatch_v1(const struct ubsan_type_mismatch *data, uintptr_t ptr)
{
    if (ptr == 0) {
        UBSAN_PANIC("UBSan: NULL pointer access", &data->loc);
    } else if (ptr & ((1UL << data->log_alignment) - 1)) {
        UBSAN_PANIC("UBSan: misaligned access", &data->loc);
    } else {
        UBSAN_PANIC("UBSan: access past the end of an object", &data->loc);
    }
}

// The data locates the attribute; the return statement's own location comes second.
void __ubsan_handle_nonnull_return_v1(const void *data, const struct ubsan_location *loc);
void __ubsan_handle_nonnull_return_v1(const void *data, const struct ubsan_location *loc)
{
    (void)data;
    UBSAN_PANIC("UBSan: NULL returned from a returns_nonnull function", loc);
}

// GCC emits nothing after this call, so unlike the others it may never return.
void __ubsan_handle_builtin_unreachable(const struct ubsan_location *loc) __attribute__((noreturn));
void __ubsan_handle_builtin_unreachable(const struct ubsan_location *loc)
{
    panic_full("UBSan: unreachable code reached", loc->file, (int)loc->line,
               (unsigned long)__builtin_frame_address(0), (void *)0);
}
