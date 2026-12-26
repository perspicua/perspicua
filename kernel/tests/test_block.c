/*
 * test_block.c - Block requests: the in-flight list, its /proc view, and failed requests.
 */

#include <stddef.h>
#include <stdint.h>

#include "test.h"

#include "string.h"

#include "uapi/errno.h"

#include "driver/block.h"
#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "sched/sched.h"

#define BLOCK 512

static struct block_request *held[2];
static int nr_held;

// A driver that answers later, when the test says so.
static void hold_submit(struct block_request *req)
{
    held[nr_held++] = req;
}

static struct block_device pair_dev;
static struct block_request *volatile handed;
static volatile int answers;

static void hand_over_submit(struct block_request *req)
{
    __atomic_store_n(&handed, req, __ATOMIC_RELEASE);
}

static void answer_requests(void)
{
    for (int i = 0; i < 200; i++) {
        struct block_request *req;
        while (!(req = __atomic_exchange_n(&handed, NULL, __ATOMIC_ACQ_REL))) {
            sched_schedule();
        }
        block_complete(req, (int)req->first);
    }
    answers = 1;
}

static const char *read_proc_block(void)
{
    static char text[512];
    memset(text, 0, sizeof(text));
    int fd = vfs_open("/proc/block", O_RDONLY);
    if (fd >= 0) {
        vfs_read(fd, text, sizeof(text) - 1);
        vfs_close(fd);
    }
    return text;
}

void test_block(void)
{
    TEST_SUITE_BEGIN("Block Requests");

    static uint8_t a[BLOCK], b[BLOCK * 2];
    struct block_device *dev = block_device_lookup("sd0");
    TEST_ASSERT("sd0 registered", dev != NULL);
    if (!dev) {
        TEST_SUITE_END("Block Requests");
        return;
    }

    // requests are listed from submit to completion, whatever order they complete in
    {
        void (*submit)(struct block_request *) = dev->submit;
        struct block_request one = {.dev = dev, .op = BLOCK_READ, .count = 1, .buffer = a};
        struct block_request two = {
            .dev = dev, .op = BLOCK_READ, .first = 7, .count = 2, .buffer = b};
        nr_held = 0;
        dev->submit = hold_submit;
        block_submit(&one);
        block_submit(&two);
        dev->submit = submit;

        TEST_ASSERT_EQ("both reach the driver", nr_held, 2);
        TEST_ASSERT("neither is complete", !one.done && !two.done);
        const char *text = read_proc_block();
        TEST_ASSERT("proc counts them", strstr(text, "sd0 in_flight 2\n") != NULL);
        const char *first = strstr(text, "  read first 0 count 1 ");
        const char *second = strstr(text, "  read first 7 count 2 ");
        TEST_ASSERT("proc lists them, oldest first", first && second && first < second);

        submit(&one);
        TEST_ASSERT_EQ("the first completes", block_wait(&one), 0);
        TEST_ASSERT("with its data", a[510] == 0x55 && a[511] == 0xAA);
        text = read_proc_block();
        TEST_ASSERT("proc shows the other alone", strstr(text, "sd0 in_flight 1\n") != NULL
                                                      && strstr(text, "first 7") != NULL
                                                      && strstr(text, "first 0") == NULL);
        block_complete(&two, -EIO);
        TEST_ASSERT_EQ("the second returns what the driver said", block_wait(&two), -EIO);
        TEST_ASSERT("the list is empty", dev->in_flight == NULL);
        TEST_ASSERT("and proc says so", strstr(read_proc_block(), "sd0 in_flight 0\n") != NULL);
    }

    // a failed request is its caller's alone
    {
        unsigned long reads = block_test_reads;
        block_test_fail_nth(1);
        TEST_ASSERT_EQ("a failed read", block_read(dev, a, 0, 1), -EIO);
        TEST_ASSERT_EQ("never reaches the driver", block_test_reads, reads);
        TEST_ASSERT("a failed read leaves the list empty", dev->in_flight == NULL);
        TEST_ASSERT_EQ("the next read works", block_read(dev, a, 0, 1), 0);

        block_test_fail_nth(1);
        TEST_ASSERT_EQ("a failed write", block_write(dev, a, 0, 1), -EIO);
        TEST_ASSERT("a failed write leaves the list empty", dev->in_flight == NULL);
        TEST_ASSERT_EQ("nothing is left armed", block_test_fail_nth(0), 0);
    }

    // it reaches a file's reader, and is not cached
    {
        char text[16];
        struct vfs_file *f;
        int fd = vfs_open("/README.md", O_RDONLY);
        TEST_ASSERT("open a file", fd >= 0);
        f = vfs_test_file_at(fd);
        TEST_ASSERT_EQ("setup: read it", vfs_pread(fd, text, sizeof(text), 0), (int)sizeof(text));
        pagecache_invalidate(f->node);
        block_test_fail_nth(1);
        TEST_ASSERT_EQ("a read of it fails", vfs_pread(fd, text, sizeof(text), 0), -EIO);
        TEST_ASSERT_EQ("the request was the one refused", block_test_fail_nth(0), 0);
        TEST_ASSERT_EQ("and then succeeds", vfs_pread(fd, text, sizeof(text), 0),
                       (int)sizeof(text));
        vfs_close(fd);
        TEST_ASSERT("the list is empty after", dev->in_flight == NULL);
    }

    // a driver may answer from another task while the submitter's stack holds the request
    {
        pair_dev = (struct block_device){
            .name = "pair", .block_count = 1000, .block_size = BLOCK, .submit = hand_over_submit};
        answers = 0;
        sched_create_task(answer_requests);
        int right = 0;
        for (int i = 0; i < 200; i++) {
            right += block_read(&pair_dev, a, (size_t)i, 1) == i;
        }
        WAIT_UNTIL(answers);
        TEST_ASSERT_EQ("every request gets its own answer", right, 200);
        TEST_ASSERT("none is left in flight", pair_dev.in_flight == NULL);
        TEST_ASSERT("the answering task ended", answers);
    }

    // a request that leaves the device never reaches the driver
    {
        nr_held = 0;
        pair_dev.submit = hold_submit;
        TEST_ASSERT_EQ("past the end", block_read(&pair_dev, a, 1000, 1), -EIO);
        TEST_ASSERT_EQ("wrapping around", block_write(&pair_dev, a, (size_t)-1, 2), -EIO);
        TEST_ASSERT_EQ("the driver saw neither", nr_held, 0);
        TEST_ASSERT("neither is in flight", pair_dev.in_flight == NULL);
    }

    // the raw device ends as a file does
    {
        int fd = vfs_open("/dev/sd0", O_RDONLY);
        vfs_off_t end = (vfs_off_t)(dev->block_count * dev->block_size);
        TEST_ASSERT_EQ("seek to the last block", vfs_lseek(fd, end - BLOCK, SEEK_SET), end - BLOCK);
        TEST_ASSERT_EQ("a read across the end is cut short", vfs_read(fd, b, sizeof(b)), BLOCK);
        TEST_ASSERT_EQ("and the next one reads nothing", vfs_read(fd, b, sizeof(b)), 0);
        vfs_close(fd);
    }

    TEST_SUITE_END("Block Requests");
}
