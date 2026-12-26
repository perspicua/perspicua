/*
 * uaccess.S - User-memory copies through ldtr/sttr, each access covered by the fault-fixup table.
 */

#include "uapi/errno.h"

.section ".text"

/*
 * Both copies align the destination, move 64 bytes at a time, then 16, and finish byte by byte.
 * x0-x2 always describe what is left, so a fault in one loop carries on in the next smaller one,
 * and the byte loop stops at the exact byte. Each returns the bytes not copied.
 */

// A user access that goes on at \fixup if it faults.
.macro user fixup, insn:vararg
.Luser\@:
    \insn
    .pushsection "__ex_table", "a"
    .quad .Luser\@, \fixup
    .popsection
.endm

// uaccess_copy_from(dest = x0, src = x1, n = x2)
.global uaccess_copy_from
uaccess_copy_from:
    cmp x2, #32
    b.lo .Lfrom_bytes
.Lfrom_align:
    tst x0, #15
    b.eq .Lfrom_aligned
.Lfrom_head:
    ldtrb w3, [x1]
    add x1, x1, #1
    strb w3, [x0], #1
    sub x2, x2, #1
    b .Lfrom_align
.Lfrom_aligned:
    subs x4, x2, #64
    b.lo .Lfrom_pairs
.Lfrom_block:
    user .Lfrom_pairs, ldtr x5, [x1]
    user .Lfrom_pairs, ldtr x6, [x1, #8]
    user .Lfrom_pairs, ldtr x7, [x1, #16]
    user .Lfrom_pairs, ldtr x8, [x1, #24]
    user .Lfrom_pairs, ldtr x9, [x1, #32]
    user .Lfrom_pairs, ldtr x10, [x1, #40]
    user .Lfrom_pairs, ldtr x11, [x1, #48]
    user .Lfrom_pairs, ldtr x12, [x1, #56]
    add x1, x1, #64
    stp x5, x6, [x0]
    stp x7, x8, [x0, #16]
    stp x9, x10, [x0, #32]
    stp x11, x12, [x0, #48]
    add x0, x0, #64
    mov x2, x4
    subs x4, x4, #64
    b.hs .Lfrom_block
.Lfrom_pairs:
    subs x4, x2, #16
    b.lo .Lfrom_bytes
.Lfrom_pair:
.Lfrom_lo:
    ldtr x5, [x1]
.Lfrom_hi:
    ldtr x6, [x1, #8]
    add x1, x1, #16
    stp x5, x6, [x0], #16
    mov x2, x4
    subs x4, x4, #16
    b.hs .Lfrom_pair
.Lfrom_bytes:
    cbz x2, .Lfrom_out
.Lfrom_tail:
    ldtrb w3, [x1]
    add x1, x1, #1
    strb w3, [x0], #1
    subs x2, x2, #1
    b.ne .Lfrom_tail
.Lfrom_out:
    mov x0, x2
    ret

// uaccess_copy_to(dest = x0, src = x1, n = x2)
.global uaccess_copy_to
uaccess_copy_to:
    cmp x2, #32
    b.lo .Lto_bytes
.Lto_align:
    tst x0, #15
    b.eq .Lto_aligned
    ldrb w3, [x1]
.Lto_head:
    sttrb w3, [x0]
    add x0, x0, #1
    add x1, x1, #1
    sub x2, x2, #1
    b .Lto_align
.Lto_aligned:
    subs x4, x2, #64
    b.lo .Lto_pairs
.Lto_block:
    ldp x5, x6, [x1]
    ldp x7, x8, [x1, #16]
    ldp x9, x10, [x1, #32]
    ldp x11, x12, [x1, #48]
    user .Lto_pairs, sttr x5, [x0]
    user .Lto_pairs, sttr x6, [x0, #8]
    user .Lto_pairs, sttr x7, [x0, #16]
    user .Lto_pairs, sttr x8, [x0, #24]
    user .Lto_pairs, sttr x9, [x0, #32]
    user .Lto_pairs, sttr x10, [x0, #40]
    user .Lto_pairs, sttr x11, [x0, #48]
    user .Lto_pairs, sttr x12, [x0, #56]
    add x0, x0, #64
    add x1, x1, #64
    mov x2, x4
    subs x4, x4, #64
    b.hs .Lto_block
.Lto_pairs:
    subs x4, x2, #16
    b.lo .Lto_bytes
.Lto_pair:
    ldp x5, x6, [x1]
.Lto_lo:
    sttr x5, [x0]
.Lto_hi:
    sttr x6, [x0, #8]
    add x0, x0, #16
    add x1, x1, #16
    mov x2, x4
    subs x4, x4, #16
    b.hs .Lto_pair
.Lto_bytes:
    cbz x2, .Lto_out
.Lto_loop:
    ldrb w3, [x1], #1
.Lto_tail:
    sttrb w3, [x0]
    add x0, x0, #1
    subs x2, x2, #1
    b.ne .Lto_loop
.Lto_out:
    mov x0, x2
    ret

// uaccess_strncpy_from(dest = x0, src = x1, count = x2)
.global uaccess_strncpy_from
uaccess_strncpy_from:
    cmp x2, #1
    b.lt .Lstr_toolong  // No room even for a terminator
    mov x4, x0          // Start of dest, for the length and the fault path
    mov x5, x2          // Bytes of dest still available
.Lloop_str:
.Lload_str:
    ldtrb w3, [x1]
    add x1, x1, #1
    strb w3, [x0], #1
    cbz w3, .Lstr_done
    subs x5, x5, #1
    b.ne .Lloop_str

    // dest is full and the source had not ended: terminate over the last byte
    sub x0, x0, #1
    strb wzr, [x0]
    b .Lstr_toolong

.Lstr_done:
    sub x0, x0, x4
    sub x0, x0, #1      // Exclude the terminator
    ret

.Lfault_str:
    strb wzr, [x4]      // Leave an empty string rather than a partial one
    mov x0, #-EFAULT
    ret

.Lstr_toolong:
    mov x0, #-ENAMETOOLONG
    ret

.section "__ex_table", "a"
.align 3
    .quad .Lfrom_head
    .quad .Lfrom_out
    .quad .Lfrom_lo
    .quad .Lfrom_bytes
    .quad .Lfrom_hi
    .quad .Lfrom_bytes
    .quad .Lfrom_tail
    .quad .Lfrom_out
    .quad .Lto_head
    .quad .Lto_out
    .quad .Lto_lo
    .quad .Lto_bytes
    .quad .Lto_hi
    .quad .Lto_bytes
    .quad .Lto_tail
    .quad .Lto_out
    .quad .Lload_str
    .quad .Lfault_str
