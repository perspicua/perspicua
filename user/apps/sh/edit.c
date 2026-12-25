/*
 * edit.c - Reading a line: history, key handling and tab completion.
 */

#include "sh.h"

#include <stdbool.h>
#include <stddef.h>

#include "dirent.h"
#include "errno.h"
#include "fcntl.h"
#include "signal.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "syscall.h"
#include "term.h"
#include "wait.h"

#define MAX_HISTORY 32

#define KEY_UP        1001
#define KEY_DOWN      1002
#define KEY_TAB       '\t'
#define KEY_BACKSPACE 127
#define CSI_MAX       16 // longest escape sequence read whole
#define ESC_WAIT_MS   50 // a lone Esc waits this long for the rest of a sequence

#define SIZE_WAIT_MS 300 // a terminal over a network bridge answers in tens of ms
#define SIZE_QUERY   "\0337\033[999;999H\033[6n\0338"
#define ASK_CELLS    40 // no terminal is narrower, so a shorter line cannot have wrapped

static char *history[MAX_HISTORY];
static int history_count = 0;
static int history_index = -1;

// What the last tab press drew, so the next can erase it; set and cleared together.
static struct {
    char buffer[CMD_MAX_LEN];
    int displayed;
    int lines; // rows from the line it was listed under to the prompt after it
} last_completion;

// Screen cells from the start of the prompt to the cursor, which is always at the line's end.
static int shown;
static int prompt_cells;

static int cols = TERM_COLS;
static bool cols_asked;  // for the line being edited
static bool cols_silent; // the terminal never answered, so it is not asked again

// Bytes read while waiting for the size: they are keys, still to be handled.
static unsigned char typed[512];
static int typed_len;

void add_to_history(const char *line)
{
    if (history_count > 0 && strcmp(history[history_count - 1], line) == 0) {
        return;
    }

    if (history_count < MAX_HISTORY) {
        history[history_count++] = sh_strdup(line);
    } else {
        free(history[0]);
        for (int i = 1; i < MAX_HISTORY; i++) {
            history[i - 1] = history[i];
        }
        history[MAX_HISTORY - 1] = sh_strdup(line);
    }
}

static int take_typed(unsigned char *b)
{
    if (typed_len == 0) {
        return 0;
    }
    *b = typed[0];
    memmove(typed, typed + 1, (size_t)--typed_len);
    return 1;
}

static void ask_columns(void)
{
    printf(SIZE_QUERY);
    fflush(stdout);
    int flags = fcntl(0, F_GETFL, 0);
    fcntl(0, F_SETFL, flags | O_NONBLOCK);
    bool answered = false;
    int waited = 0;
    while (waited < SIZE_WAIT_MS && !answered && typed_len < (int)sizeof(typed)) {
        if (read(0, &typed[typed_len], 1) != 1) {
            usleep(5000);
            waited += 5;
            continue;
        }
        typed_len++;
        for (int p = 0; p < typed_len; p++) {
            int rows;
            int used = term_parse_size(typed + p, typed_len - p, &rows, &cols);
            if (used > 0) {
                typed_len -= used;
                memmove(typed + p, typed + p + used, (size_t)(typed_len - p));
                answered = true;
                break;
            }
        }
    }
    fcntl(0, F_SETFL, flags);
    cols_silent = waited >= SIZE_WAIT_MS && !answered;
}

// The terminal's width, asked once a line has to be redrawn that is long enough to have wrapped.
static int columns(void)
{
    if (shown >= ASK_CELLS && !cols_asked && !cols_silent) {
        cols_asked = true;
        ask_columns();
    }
    return cols;
}

// Leaves the cursor on row shown / columns(). After a row's last cell some terminals wrap at
// once and some at the next character, so one is printed and returned from.
static void settle_cursor(void)
{
    if (shown > 0 && shown % columns() == 0) {
        printf(" \r");
    }
}

// Erases the prompt and line, however many rows they fill, and leaves the cursor where they began.
static void erase_line(void)
{
    settle_cursor();
    if (shown / columns() > 0) {
        printf("\033[%dA", shown / columns());
    }
    printf("\r\033[0J");
    shown = 0;
}

static void clear_completion_matches(void)
{
    if (last_completion.lines > 0) {
        erase_line();
        printf("\033[%dA\033[0J", last_completion.lines);
        last_completion.lines = 0;
        last_completion.displayed = 0;
    }
}

static void redraw_line(const char *cmd)
{
    erase_line();
    print_prompt();
    printf("%s", cmd);
    shown = prompt_cells + (int)strlen(cmd);
}

// The byte after an ESC, if one comes within ESC_WAIT_MS; -1 when the Esc key stood alone.
static int read_after_esc(void)
{
    int flags = fcntl(0, F_GETFL, 0);
    fcntl(0, F_SETFL, flags | O_NONBLOCK);
    int got = -1;
    for (int waited = 0; waited < ESC_WAIT_MS; waited += 5) {
        unsigned char b;
        int r = take_typed(&b) ? 1 : read(0, &b, 1);
        if (r == 1) {
            got = b;
            break;
        }
        if (r == 0) {
            break;
        }
        usleep(5000);
    }
    fcntl(0, F_SETFL, flags);
    return got;
}

static volatile int interrupted;

void handle_sigint(int sig)
{
    (void)sig;
    interrupted = 1;
}

bool sigint_pending(void)
{
    return interrupted;
}

// The next byte typed; 0 at the end of input or once Ctrl-C was. The flags on stdin are shared with
// every program that has the terminal, so one of them can leave it non-blocking at any time.
static int read_byte(char *c)
{
    if (interrupted) {
        return 0;
    }
    if (take_typed((unsigned char *)c)) {
        return 1;
    }
    int r;
    while ((r = read(0, c, 1)) < 0) {
        if (interrupted) {
            return 0;
        }
        if (errno == EAGAIN) {
            fcntl(0, F_SETFL, fcntl(0, F_GETFL, 0) & ~O_NONBLOCK);
        } else if (errno != EINTR) {
            break;
        }
    }
    return r;
}

int read_key(void)
{
    // A byte read after ESC that began no sequence: it is the next key.
    static int held = -1;
    char c;
    if (held >= 0 && !interrupted) {
        c = (char)held;
        held = -1;
        return (unsigned char)c;
    }
    int got = read_byte(&c);
    if (interrupted) {
        // The terminal drops what was typed before a Ctrl-C, so a byte read with it came after.
        interrupted = 0;
        typed_len = 0;
        held = got > 0 ? (unsigned char)c : -1;
        return KEY_INTR;
    }
    if (got <= 0) {
        return KEY_EOF;
    }

    if (c == 27) {
        char final;
        int intro = read_after_esc();
        if (intro < 0) {
            return 27;
        }
        if (intro != '[' && intro != 'O') {
            held = intro;
            return 27;
        }
        // Read whole, so an unused sequence leaves no bytes as typed text.
        unsigned char seq[CSI_MAX + 3] = {27, (unsigned char)intro};
        int n = 0;
        do {
            if (read_byte(&final) <= 0) {
                return 27;
            }
            seq[2 + n] = (unsigned char) final;
        } while (intro == '[' && final >= 0x20 && final <= 0x3f && ++n < CSI_MAX);

        int rows;
        if (term_parse_size(seq, n + 3, &rows, &cols) > 0) {
            cols_silent = false; // it came late, but the terminal does answer
        }
        if (final == 'A') {
            return KEY_UP;
        }
        if (final == 'B') {
            return KEY_DOWN;
        }
        return 27;
    }
    return (unsigned char)c;
}

// The start of the last word in buf
static int find_token_start(const char *buf, int cursor_pos)
{
    if (cursor_pos == 0) {
        return 0;
    }

    int pos = cursor_pos - 1;

    while (pos >= 0) {
        if (buf[pos] == ' ' || buf[pos] == '\t') {
            return pos + 1;
        }
        pos--;
    }

    return 0;
}

static void sort_matches(char **matches, int count)
{
    for (int i = 0; i < count - 1; i++) {
        for (int j = 0; j < count - i - 1; j++) {
            if (strcmp(matches[j], matches[j + 1]) > 0) {
                char *temp = matches[j];
                matches[j] = matches[j + 1];
                matches[j + 1] = temp;
            }
        }
    }
}

static int find_common_prefix_len(char **matches, int count)
{
    if (count == 0 || !matches[0]) {
        return 0;
    }

    int common_len = strlen(matches[0]);
    for (int i = 1; i < count; i++) {
        int j = 0;
        while (j < common_len && matches[i][j] && matches[0][j] == matches[i][j]) {
            j++;
        }
        common_len = j;
    }
    return common_len;
}

// True when the word being completed is a command, not a file argument
static int is_cmd_position(const char *buf, int token_start)
{
    if (token_start == 0) {
        return 1;
    }

    int pos = token_start - 1;
    while (pos > 0 && buf[pos] == ' ') {
        pos--;
    }

    if (pos <= 0) {
        return 1;
    }

    if (buf[pos] == '|' || buf[pos] == ';' || buf[pos] == '&') {
        return 1;
    } else {
        return 0;
    }
}

static char **find_cmd_matches(const char *prefix, int *count_out)
{
    char *path_env = getenv("PATH");
    if (!path_env) {
        path_env = "/bin:/";
    }

    size_t prefix_len = strlen(prefix);

    char path_cpy[256];
    strncpy(path_cpy, path_env, sizeof(path_cpy) - 1);
    path_cpy[sizeof(path_cpy) - 1] = 0;
    char *path_part = strtok(path_cpy, ":");

    int capacity = 32;
    int matches_count = 0;
    char **matches = malloc(capacity * sizeof(char *));
    if (!matches) {
        *count_out = 0;
        return NULL;
    }

    for (; path_part; path_part = strtok(NULL, ":")) {
        DIR *dir = opendir(path_part);
        if (!dir) {
            continue;
        }

        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            char *entry_name = entry->d_name;

            if (entry_name[0] == '.') {
                continue;
            }

            int name_len = strlen(entry_name);
            if (name_len < 4 || strcmp(entry_name + name_len - 4, ".elf") != 0) {
                continue;
            }

            int cmd_len = name_len - 4;
            char *cmd_name = malloc(cmd_len + 1);
            if (!cmd_name) {
                continue;
            }
            strncpy(cmd_name, entry_name, cmd_len);
            cmd_name[cmd_len] = 0;

            if (prefix_len == 0 || !strncmp(cmd_name, prefix, prefix_len)) {
                int dup = 0;
                for (int i = 0; i < matches_count; i++) {
                    if (strcmp(cmd_name, matches[i]) == 0) {
                        dup = 1;
                    }
                }

                if (matches_count == capacity) {
                    int new_capacity = 2 * capacity;
                    char **tmp = realloc(matches, new_capacity * sizeof(char *));
                    if (!tmp) {
                        for (int i = 0; i < matches_count; i++) {
                            free(matches[i]);
                        }
                        free(matches);
                        free(cmd_name);
                        closedir(dir);
                        *count_out = 0;
                        return NULL;
                    }
                    capacity = new_capacity;
                    matches = tmp;
                }

                if (!dup && matches_count < capacity) {
                    matches[matches_count++] = cmd_name;
                } else {
                    free(cmd_name);
                }
            }
        }
        closedir(dir);
    }

    if (matches_count == 0) {
        free(matches);
        *count_out = 0;
        return NULL;
    }

    sort_matches(matches, matches_count);

    void *temp = realloc(matches, (matches_count + 1) * sizeof(char *));
    if (!temp) {
        free(matches);
        *count_out = 0;
        return NULL;
    }

    matches = temp;
    matches[matches_count] = NULL;
    *count_out = matches_count;

    return matches;
}

static void split_path(const char *partial, char **dir_out, char **prefix_out)
{
    char *last_slash = strrchr(partial, '/');
    if (!last_slash) {
        *dir_out = NULL;
        *prefix_out = sh_strdup(partial);
    } else if (last_slash == partial) {
        *dir_out = sh_strdup("/");
        *prefix_out = sh_strdup(partial + 1);
    } else {
        int dir_len = last_slash - partial;
        *dir_out = sh_strndup(partial, dir_len);
        *prefix_out = sh_strdup(last_slash + 1);
    }
}

static char **find_file_matches(const char *dir, const char *prefix, int *count_out)
{
    const char *search_dir = (dir == NULL || !strcmp(dir, "")) ? "." : dir;
    int include_dir_prefix = (dir != NULL && strcmp(dir, "") != 0);

    size_t prefix_len = strlen(prefix);
    int prefix_is_hidden = (prefix_len > 0 && prefix[0] == '.');

    int capacity = 32;
    int matches_count = 0;
    char **matches = malloc(capacity * sizeof(char *));
    if (!matches) {
        *count_out = 0;
        return NULL;
    }

    DIR *d = opendir(search_dir);
    if (!d) {
        free(matches);
        *count_out = 0;
        return NULL;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(d))) {
        char *entry_name = entry->d_name;

        if (!strcmp(entry_name, ".") || !strcmp(entry_name, "..")) {
            continue;
        }

        if (entry_name[0] == '.' && !prefix_is_hidden) {
            continue;
        }

        if (prefix_len > 0 && strncmp(entry_name, prefix, prefix_len)) {
            continue;
        }

        size_t full_path_len = strlen(search_dir) + 1 + strlen(entry_name) + 1;
        char *full_path = malloc(full_path_len);
        if (!full_path) {
            continue;
        }

        size_t dir_len_tmp = strlen(search_dir);
        if (dir_len_tmp > 0 && search_dir[dir_len_tmp - 1] == '/') {
            snprintf(full_path, full_path_len, "%s%s", search_dir, entry_name);
        } else {
            snprintf(full_path, full_path_len, "%s/%s", search_dir, entry_name);
        }

        struct stat st;
        int is_dir = 0;
        if (!stat(full_path, &st)) {
            is_dir = S_ISDIR(st.st_mode);
        }
        free(full_path);

        char *match_str;
        size_t match_len;
        if (include_dir_prefix) {
            // "../foo" completes to "../foobar/", with one slash however dir ends
            size_t dir_len = strlen(dir);
            int dir_ends_slash = (dir_len > 0 && dir[dir_len - 1] == '/');

            match_len =
                dir_len + (dir_ends_slash ? 0 : 1) + strlen(entry_name) + (is_dir ? 1 : 0) + 1;
            match_str = malloc(match_len);
            if (!match_str) {
                continue;
            }
            if (dir_ends_slash) {
                if (is_dir) {
                    snprintf(match_str, match_len, "%s%s/", dir, entry_name);
                } else {
                    snprintf(match_str, match_len, "%s%s", dir, entry_name);
                }
            } else {
                if (is_dir) {
                    snprintf(match_str, match_len, "%s/%s/", dir, entry_name);
                } else {
                    snprintf(match_str, match_len, "%s/%s", dir, entry_name);
                }
            }
        } else {
            if (is_dir) {
                match_str = malloc(strlen(entry_name) + 2);
                if (!match_str) {
                    continue;
                }
                snprintf(match_str, strlen(entry_name) + 2, "%s/", entry_name);
            } else {
                match_str = sh_strdup(entry_name);
                if (!match_str) {
                    continue;
                }
            }
        }

        if (matches_count == capacity) {
            int new_capacity = 2 * capacity;
            char **tmp = realloc(matches, new_capacity * sizeof(char *));
            if (!tmp) {
                for (int i = 0; i < matches_count; i++) {
                    free(matches[i]);
                }
                free(matches);
                free(match_str);
                *count_out = 0;
                closedir(d);
                return NULL;
            }
            capacity = new_capacity;
            matches = tmp;
        }

        matches[matches_count++] = match_str;
    }

    closedir(d);

    if (matches_count == 0) {
        free(matches);
        *count_out = 0;
        return NULL;
    }

    sort_matches(matches, matches_count);

    void *temp = realloc(matches, (matches_count + 1) * sizeof(char *));
    if (!temp) {
        free(matches);
        *count_out = 0;
        return NULL;
    }

    matches = temp;
    matches[matches_count] = NULL;
    *count_out = matches_count;

    return matches;
}

int do_completions(char *cmd_buffer, int *cmd_len, int cursor_pos)
{
    int token_start = find_token_start(cmd_buffer, cursor_pos);

    int prefix_len = cursor_pos - token_start;
    char *prefix = sh_strndup(cmd_buffer + token_start, prefix_len);

    int is_cmd = is_cmd_position(cmd_buffer, token_start);
    int match_count = 0;
    char **matches;

    if (is_cmd) {
        matches = find_cmd_matches(prefix, &match_count);
    } else {
        char *dir = NULL;
        char *file_prefix = NULL;
        split_path(prefix, &dir, &file_prefix);
        matches = find_file_matches(dir, file_prefix, &match_count);

        free(dir);
        free(file_prefix);
    }

    if (match_count == 0) {
        if (matches) {
            free(matches);
        }
        free(prefix);
        return cursor_pos;
    }

    int new_cursor = cursor_pos;

    if (match_count == 1) {
        char *completion = matches[0];
        int completion_len = strlen(completion);

        int is_directory = (completion_len > 0 && completion[completion_len - 1] == '/');

        // No space after a directory, so the path can go on
        int add_space = is_directory ? 0 : 1;
        int insert_len = completion_len - prefix_len + add_space;
        int tail_len = *cmd_len - cursor_pos;

        if (*cmd_len + insert_len >= CMD_MAX_LEN - 1) {
            goto cleanup;
        }

        memmove(cmd_buffer + cursor_pos + insert_len, cmd_buffer + cursor_pos, tail_len);

        memcpy(cmd_buffer + token_start, completion, completion_len);

        if (add_space) {
            cmd_buffer[token_start + completion_len] = ' ';
        }

        *cmd_len += insert_len;
        cmd_buffer[*cmd_len] = '\0';

        new_cursor = token_start + completion_len + add_space;

        last_completion.displayed = 0;
        last_completion.lines = 0;
    } else {
        int common_len = find_common_prefix_len(matches, match_count);

        if (common_len > prefix_len) {
            int insert_len = common_len - prefix_len;
            int tail_len = *cmd_len - cursor_pos;

            if (*cmd_len + insert_len < CMD_MAX_LEN - 1) {
                memmove(cmd_buffer + cursor_pos + insert_len, cmd_buffer + cursor_pos, tail_len);
                memcpy(cmd_buffer + token_start, matches[0], common_len);

                *cmd_len += insert_len;
                cmd_buffer[*cmd_len] = '\0';

                new_cursor = token_start + common_len;

                last_completion.displayed = 0;
                last_completion.lines = 0;
            }
        } else {
            int already_displayed =
                (last_completion.displayed && strcmp(cmd_buffer, last_completion.buffer) == 0);

            if (!already_displayed) {
                settle_cursor();
                int lines = shown / columns() + 1;
                printf("\n");
                for (int i = 0; i < match_count; i++) {
                    printf("%s\n", matches[i]);
                    lines += ((int)strlen(matches[i]) - 1) / cols + 1;
                }
                shown = 0; // the caller redraws the line below them

                strncpy(last_completion.buffer, cmd_buffer, CMD_MAX_LEN - 1);
                last_completion.buffer[CMD_MAX_LEN - 1] = '\0';
                last_completion.displayed = 1;
                last_completion.lines = lines;
            }
        }
    }

cleanup:
    for (int i = 0; i < match_count; i++) {
        free(matches[i]);
    }
    free(matches);
    free(prefix);

    return new_cursor;
}

void print_prompt(void)
{
    char cwd[256];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        cwd[0] = '\0';
    }
    prompt_cells = printf("perspicua:%s$ ", cwd);
}

// One whole edited line, with history, backspace, completion and echo; returns its length.
int sh_read_line(char *buf, size_t size)
{
    int len = 0;
    buf[0] = '\0';

    history_index = -1;
    last_completion.displayed = 0;
    last_completion.lines = 0;
    last_completion.buffer[0] = '\0';
    shown = prompt_cells;
    cols_asked = false;

    // A full-screen program killed outright leaves the cursor hidden and line wrap off.
    printf("\033[?25h\033[?7h");

    while (1) {
        int key = read_key();
        // A partial line still runs; the next call reports the end of input.
        if (key == KEY_EOF) {
            if (len == 0) {
                return -1;
            }
            buf[len] = '\0';
            printf("\n");
            return len;
        }

        if (key == '\n' || key == '\r') {
            buf[len] = '\0';
            if (last_completion.lines > 0) {
                clear_completion_matches();
                redraw_line(buf);
            }
            printf("\n");
            return len;
        } else if (key == KEY_INTR) {
            if (last_completion.lines > 0) {
                clear_completion_matches();
                redraw_line(buf);
            }
            printf("^C\n");
            buf[0] = '\0';
            g_last_status = 128 + SIGINT;
            return 0;
        } else if (key == KEY_BACKSPACE || key == '\b') {
            if (len > 0) {
                len--;
                buf[len] = '\0';
                if (last_completion.displayed || shown % columns() == 0) {
                    clear_completion_matches();
                    redraw_line(buf);
                } else {
                    printf("\b \b");
                    shown--;
                }
                last_completion.displayed = 0;
            }
        } else if (key == KEY_UP) {
            clear_completion_matches();
            if (history_count > 0 && history_index < history_count - 1) {
                history_index++;
                strcpy(buf, history[history_count - 1 - history_index]);
                len = strlen(buf);
            }
            redraw_line(buf);
            last_completion.displayed = 0;
        } else if (key == KEY_DOWN) {
            clear_completion_matches();
            if (history_index > 0) {
                history_index--;
                strcpy(buf, history[history_count - 1 - history_index]);
                len = strlen(buf);
            } else if (history_index == 0) {
                history_index = -1;
                buf[0] = '\0';
                len = 0;
            }
            redraw_line(buf);
            last_completion.displayed = 0;
        } else if (key == KEY_TAB) {
            buf[len] = '\0'; // Ensure null-terminated before completion
            do_completions(buf, &len, len);
            redraw_line(buf);
        } else if (key >= 32 && key <= 126) {
            if ((size_t)len < size - 1) {
                if (last_completion.displayed) {
                    clear_completion_matches();
                    buf[len++] = (char)key;
                    buf[len] = '\0'; // Keep null-terminated
                    redraw_line(buf);
                } else {
                    buf[len++] = (char)key;
                    buf[len] = '\0'; // Keep null-terminated
                    printf("%c", (char)key);
                    shown++;
                }
                last_completion.displayed = 0;
            }
        }
    }
}
