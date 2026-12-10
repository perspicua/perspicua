/*
 * cmdline.c - The boot command line, read from the devicetree's /chosen/bootargs.
 */

#include "core/cmdline.h"

#include <stddef.h>
#include <stdint.h>

#include "string.h"

#include "devicetree/fdt.h"

// Whether option is one of the space-separated words in the first len bytes of args.
static int args_have_word(const char *args, size_t len, const char *option)
{
    size_t want = strlen(option);

    size_t i = 0;
    while (i < len) {
        while (i < len && args[i] == ' ') {
            i++;
        }
        size_t word_start = i;
        while (i < len && args[i] != ' ') {
            i++;
        }
        if (i - word_start == want && memcmp(args + word_start, option, want) == 0) {
            return 1;
        }
    }
    return 0;
}

int cmdline_has(const char *option)
{
    const uint32_t *chosen = fdt_find_node_by_path("/chosen");
    struct fdt_property bootargs;
    if (!chosen || fdt_get_property(chosen, "bootargs", &bootargs) != 0) {
        return 0;
    }

    const char *args = (const char *)bootargs.value;
    return args_have_word(args, strnlen(args, bootargs.size), option);
}

#ifdef CONFIG_TESTS
int cmdline_test_line_has(const char *line, const char *option)
{
    return args_have_word(line, strlen(line), option);
}
#endif
