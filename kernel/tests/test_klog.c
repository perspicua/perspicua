/*
 * test_klog.c - The log ring: records, wrapping, seeking, moving its memory, and printk's copy.
 */

#include "test.h"

#include "string.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/klog.h"
#include "core/syscall.h"
#include "core/syscall_trace.h"
#include "core/timer.h"

// A private ring, so that filling it does not push the boot log out of the kernel's own.
static struct klog_ring ring;
static struct klog_ring moved;

#define FILL_RECORDS 3000

// Every length in turn, so that headers and payloads both straddle the end of the ring.
static size_t fill_length(uint32_t i)
{
    return sizeof(i) + i % 120;
}

static void fill(struct klog_ring *r)
{
    uint8_t payload[KLOG_PAYLOAD_MAX];
    for (uint32_t i = 0; i < FILL_RECORDS; i++) {
        memset(payload, (int)(i & 0xFF), sizeof(payload));
        memcpy(payload, &i, sizeof(i));
        klog_ring_write(r, KLOG_TEXT, payload, fill_length(i));
    }
}

// Reads r from its oldest record; returns how many are in order and whole, ending at the last.
static uint32_t check_fill(const struct klog_ring *r)
{
    struct klog_record rec;
    uint8_t payload[KLOG_PAYLOAD_MAX];
    uint64_t pos = klog_ring_seek(r, 0);
    uint64_t next;
    uint64_t ticks = 0;
    uint32_t expect = 0;
    uint32_t good = 0;

    while (klog_ring_read(r, &pos, &next, &rec, payload, sizeof(payload))) {
        uint32_t i;
        memcpy(&i, payload, sizeof(i));
        if (good == 0) {
            expect = i;
        }
        if (i != expect || rec.length != fill_length(i) || rec.ticks < ticks) {
            return 0;
        }
        for (size_t b = sizeof(i); b < rec.length; b++) {
            if (payload[b] != (i & 0xFF)) {
                return 0;
            }
        }
        ticks = rec.ticks;
        expect++;
        good++;
        pos = next;
    }
    return expect == FILL_RECORDS ? good : 0;
}

// How many of the kernel log's records from pos on are text equal to want.
static int count_text(uint64_t pos, const char *want)
{
    struct klog_record rec;
    char payload[KLOG_PAYLOAD_MAX + 1];
    uint64_t next;
    int found = 0;
    for (; klog_read(&pos, &next, &rec, payload, KLOG_PAYLOAD_MAX); pos = next) {
        payload[rec.length] = '\0';
        found += rec.type == KLOG_TEXT && strcmp(payload, want) == 0;
    }
    return found;
}

// The text of the first record of this type from pos on, after its stamp; empty if there is none.
static const char *first_line(uint64_t pos, uint16_t type)
{
    static char line[KLOG_LINE_MAX + 1];
    struct klog_record rec;
    char payload[KLOG_PAYLOAD_MAX];
    uint64_t next;
    for (; klog_read(&pos, &next, &rec, payload, sizeof(payload)); pos = next) {
        if (rec.type == type) {
            line[klog_format(&rec, payload, line)] = '\0';
            char *text = strstr(line, "] ");
            return text ? text + 2 : "";
        }
    }
    return "";
}

static void test_klog_levels(void)
{
    enum klog_level saved = klog_get_level();
    TEST_ASSERT_EQ("level: info at boot", saved, KLOG_INFO);

    uint64_t mark = klog_seek(~0UL);
    TEST_ASSERT_EQ("level: debug is off the console at info", pr_debug("klog: level a\n"), 0);
    TEST_ASSERT_EQ("level: debug is out of the log at info",
                   count_text(mark, "DEBUG: klog: level a\n"), 0);

    klog_set_level(KLOG_DEBUG);
    int shown = pr_debug("klog: level b\n");
    klog_set_level(KLOG_ERR);
    int info = pr_info("klog: level c\n");
    int warn = pr_warn("klog: level d\n");
    int err = pr_err("klog: level e\n");
    int plain = printk("klog: level f\n");
    klog_set_level(saved);

    TEST_ASSERT("level: debug shows at debug", shown > 0);
    TEST_ASSERT_EQ("level: debug is logged at debug", count_text(mark, "DEBUG: klog: level b\n"),
                   1);
    TEST_ASSERT("level: err hides info and warnings", info == 0 && warn == 0);
    TEST_ASSERT("level: err shows errors, and a plain printk", err > 0 && plain > 0);
    TEST_ASSERT("level: what the console hid is still logged",
                count_text(mark, "klog: level c\n") == 1
                    && count_text(mark, "WARNING: klog: level d\n") == 1);
}

static void test_klog_syscalls(void)
{
    uint64_t args[6] = {1, 0x7fff0000, (uint64_t)-5, 4, 5, 6};

    uint64_t mark = klog_seek(~0UL);
    syscall_trace_enter(12, SYS_WRITE, args);
    syscall_trace_exit(12, SYS_WRITE, 100);
    TEST_ASSERT(
        "trace: a call's own arguments, as numbers or addresses",
        strcmp(first_line(mark, KLOG_SYSCALL_ENTER), "syscall: pid 12 write(1, 0x7fff0000, -5)\n")
            == 0);
    TEST_ASSERT("trace: a result",
                strcmp(first_line(mark, KLOG_SYSCALL_EXIT), "syscall: pid 12 write = 100\n") == 0);

    mark = klog_seek(~0UL);
    syscall_trace_enter(12, 999, args);
    syscall_trace_exit(12, 999, -38);
    TEST_ASSERT("trace: a number no call has shows every register",
                strcmp(first_line(mark, KLOG_SYSCALL_ENTER),
                       "syscall: pid 12 syscall_999(1, 0x7fff0000, -5, 4, 5, 6)\n")
                    == 0);
    TEST_ASSERT("trace: an error by name",
                strcmp(first_line(mark, KLOG_SYSCALL_EXIT), "syscall: pid 12 syscall_999 = -38 "
                                                            "(Function not implemented)\n")
                    == 0);

    // A path pointer into the kernel, or to nothing, is shown and never followed
    args[0] = (uint64_t)"secret";
    args[1] = 0;
    mark = klog_seek(~0UL);
    syscall_trace_enter(12, SYS_RENAME, args);
    const char *line = first_line(mark, KLOG_SYSCALL_ENTER);
    TEST_ASSERT("trace: an unreadable path is an address",
                strncmp(line, "syscall: pid 12 rename(", 23) == 0 && !strchr(line, '"')
                    && strstr(line, ", 0)\n") != NULL);

    // The bytes of a path come from a program: none may start a new line or an escape sequence
    struct {
        struct syscall_enter_record enter;
        uint64_t args[2];
        char paths[2 * SYSCALL_TRACE_PATH_MAX];
    } p = {
        .enter = {.nr = SYS_RENAME,
                  .pid = 0xFFFFFFFF,
                  .nargs = 2,
                  .npaths = 2,
                  .path_len = {SYSCALL_TRACE_PATH_MAX, SYSCALL_TRACE_PATH_MAX}},
    };
    memset(p.paths, '\n', sizeof(p.paths));
    p.paths[1] = '\033';
    struct klog_record rec = {
        .ticks = ~0UL, .cpu = 0xFFFF, .type = KLOG_SYSCALL_ENTER, .length = sizeof(p)};
    char out[KLOG_LINE_MAX + 1];
    memset(out, 0x7F, sizeof(out));
    size_t len = klog_format(&rec, &p, out);
    TEST_ASSERT("trace: the longest call fits a line",
                len <= KLOG_LINE_MAX && out[KLOG_LINE_MAX] == 0x7F
                    && memcmp(out + len - 3, "\")\n", 3) == 0);
    out[len] = '\0';
    TEST_ASSERT("trace: control characters in a path are masked",
                strchr(out, '\n') == out + len - 1 && strchr(out, '\033') == NULL);

    // Every call the table knows has a name to print
    int named = 1;
    for (uint64_t nr = 0; nr <= SYS_MAX; nr++) {
        const struct syscall_desc *desc = syscall_lookup(nr);
        named &= !desc || (desc->name && desc->nargs <= 6 && desc->npaths <= SYSCALL_TRACE_PATHS);
    }
    TEST_ASSERT("trace: every call has a name", named && syscall_lookup(SYS_MAX + 1) == NULL);
}

void test_klog(void)
{
    TEST_SUITE_BEGIN("Kernel Log");

    struct klog_record rec;
    char payload[KLOG_PAYLOAD_MAX + 1];
    char line[KLOG_LINE_MAX + 1];
    uint64_t pos, next;

    // a zeroed ring is empty
    {
        pos = klog_ring_seek(&ring, 0);
        TEST_ASSERT_EQ("klog: an empty ring has no record",
                       klog_ring_read(&ring, &pos, &next, &rec, payload, sizeof(payload)), 0);
    }

    // a record comes back with its header filled in
    {
        uint64_t before = timer_ticks();
        unsigned long flags = irq_save();
        int cpu = cpu_id();
        uint64_t ticks = klog_ring_write(&ring, 7, "abc", 3);
        irq_restore(flags);
        klog_ring_write(&ring, KLOG_TEXT, "", 0);

        pos = klog_ring_seek(&ring, 0);
        memset(payload, 0x7F, sizeof(payload));
        TEST_ASSERT_EQ("klog: a record reads back",
                       klog_ring_read(&ring, &pos, &next, &rec, payload, sizeof(payload)), 1);
        TEST_ASSERT("klog: timestamp", rec.ticks == ticks && ticks >= before);
        TEST_ASSERT_EQ("klog: cpu", rec.cpu, cpu);
        TEST_ASSERT_EQ("klog: type", rec.type, 7);
        TEST_ASSERT_EQ("klog: length", rec.length, 3);
        TEST_ASSERT("klog: payload, and nothing past it", memcmp(payload, "abc\x7F", 4) == 0);

        // a position inside the first record names the second
        TEST_ASSERT_EQ("klog: seek rounds up to a record", klog_ring_seek(&ring, pos + 1), next);

        pos = next;
        TEST_ASSERT("klog: an empty payload is a record",
                    klog_ring_read(&ring, &pos, &next, &rec, payload, sizeof(payload)) == 1
                        && rec.length == 0);
        pos = next;
        TEST_ASSERT_EQ("klog: the head has no record",
                       klog_ring_read(&ring, &pos, &next, &rec, payload, sizeof(payload)), 0);
        TEST_ASSERT_EQ("klog: seek stops at the head", klog_ring_seek(&ring, ~0UL), pos);
    }

    // written past its size, a ring keeps the newest records, whole and in order
    {
        fill(&ring);
        uint32_t kept = check_fill(&ring);
        TEST_ASSERT("klog: a wrapped ring keeps whole records, up to the last", kept > 0);
        TEST_ASSERT("klog: a wrapped ring stays nearly full",
                    ring.head - ring.tail <= KLOG_RING_SIZE
                        && ring.head - ring.tail > KLOG_RING_SIZE - KLOG_LINE_MAX);

        pos = 0;
        TEST_ASSERT("klog: a reader left behind goes on from the oldest record",
                    klog_ring_read(&ring, &pos, &next, &rec, payload, sizeof(payload)) == 1
                        && pos == ring.tail);

        // nothing in it is an address: the bytes mean the same somewhere else
        memcpy(&moved, &ring, sizeof(ring));
        memset(&ring, 0xFF, sizeof(ring));
        TEST_ASSERT_EQ("klog: a ring copied elsewhere reads the same", check_fill(&moved), kept);
    }

    // the length is what was stored, however much of it the caller has room for
    {
        memset(&ring, 0, sizeof(ring));
        memset(payload, 'x', sizeof(payload));
        klog_ring_write(&ring, KLOG_TEXT, payload, sizeof(payload));
        memset(payload, 0x7F, sizeof(payload));
        pos = 0;
        klog_ring_read(&ring, &pos, &next, &rec, payload, 2);
        TEST_ASSERT_EQ("klog: an overlong payload is cut", rec.length, KLOG_PAYLOAD_MAX);
        TEST_ASSERT("klog: a short buffer is not overrun", memcmp(payload, "xx\x7F", 3) == 0);
    }

    // the text form: a stamp, the core, the message, and exactly one newline
    {
        memset(&rec, 0, sizeof(rec));
        rec.cpu = 2;
        rec.type = KLOG_TEXT;
        rec.length = 2;
        size_t len = klog_format(&rec, "hi", line);
        TEST_ASSERT("klog: format adds a missing newline",
                    len == 23 && memcmp(line, "[    0.000000 cpu2] hi\n", len) == 0);
        rec.ticks = timer_ms_to_ticks(1000);
        rec.ticks += rec.ticks / 1000 * 5 / 2;
        klog_format(&rec, "hi", line);
        TEST_ASSERT("klog: the stamp counts microseconds", memcmp(line, "[    1.0025", 11) == 0);
        rec.ticks = 0;
        rec.length = 3;
        TEST_ASSERT_EQ("klog: format keeps the message's own newline",
                       klog_format(&rec, "hi\n", line), len);

        memset(payload, 'x', sizeof(payload));
        memset(line, 0x7F, sizeof(line));
        rec.ticks = ~0UL;
        rec.cpu = 0xFFFF;
        rec.length = KLOG_PAYLOAD_MAX;
        TEST_ASSERT("klog: the longest record fits a line",
                    klog_format(&rec, payload, line) <= KLOG_LINE_MAX
                        && line[KLOG_LINE_MAX] == 0x7F);

        rec.type = 999;
        len = klog_format(&rec, payload, line);
        line[len] = '\0';
        TEST_ASSERT("klog: a type with no text form is named by number",
                    strstr(line, "(type 999, 256 bytes)\n") != NULL);
    }

    // printk keeps a copy in the kernel's log, as one record
    {
        uint64_t mark = klog_seek(~0UL);
        printk("klog: test message %d\n", 12345);
        TEST_ASSERT_EQ("klog: printk writes one record",
                       count_text(mark, "klog: test message 12345\n"), 1);
    }

    test_klog_levels();
    test_klog_syscalls();

    TEST_SUITE_END("Kernel Log");
}
