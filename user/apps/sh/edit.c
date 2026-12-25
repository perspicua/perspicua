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
#define KEY_LEFT      1003
#define KEY_RIGHT     1004
#define KEY_HOME      1005
#define KEY_END       1006
#define KEY_DELETE    1007
#define KEY_TAB       '\t'
#define KEY_BACKSPACE 127
#define KEY_CTRL(c)   ((c) - '@')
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

// Screen cells from the start of the prompt to the cursor, and to the end of the line.
static int cursor;
static int line_cells;
static int prompt_cells;
// The cursor is where printing left it: at a row's end, some terminals have wrapped it already
// and some do at the next character.
static bool just_printed;
static bool overflowed; // something typed did not fit in the line

static int cols = TERM_COLS;
static int rows = TERM_ROWS;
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

static void know_size(void)
{
    if (!cols_asked && !cols_silent) {
        cols_asked = true;
        ask_columns();
    }
}

// The terminal's width, asked once the line is long enough to have wrapped.
static int columns(void)
{
    if (line_cells >= ASK_CELLS) {
        know_size();
    }
    return cols;
}

// The cells that n bytes of UTF-8 take, at one a character.
static int cells(const char *s, int n)
{
    int count = 0;
    for (int i = 0; i < n; i++) {
        count += (s[i] & 0xC0) != 0x80;
    }
    return count;
}

// Puts the cursor on row cursor / columns() for certain: past a full row, a character is printed
// and returned from.
static void settle_cursor(void)
{
    if (just_printed && cursor > 0 && cursor % columns() == 0) {
        printf(" \r");
    }
    just_printed = false;
}

static void move_to(int target)
{
    if (target == cursor) {
        return;
    }
    settle_cursor();
    int down = target / columns() - cursor / columns();
    int right = target % columns() - cursor % columns();
    if (down != 0) {
        printf("\033[%d%c", down > 0 ? down : -down, down > 0 ? 'B' : 'A');
    }
    if (right != 0) {
        printf("\033[%d%c", right > 0 ? right : -right, right > 0 ? 'C' : 'D');
    }
    cursor = target;
}

// Draws the line again from byte from, the first that changed, and puts the cursor at byte pos.
static void draw_from(const char *buf, int from, int pos)
{
    int len = (int)strlen(buf);
    move_to(prompt_cells + cells(buf, from));
    settle_cursor();
    printf("\033[0J%s", buf + from);
    line_cells = prompt_cells + cells(buf, len);
    just_printed = from < len;
    cursor = line_cells;
    move_to(prompt_cells + cells(buf, pos));
}

static void start_line(void)
{
    print_prompt();
    cursor = line_cells = prompt_cells;
    just_printed = true;
}

static void draw_line(const char *buf, int pos)
{
    move_to(0);
    printf("\033[0J");
    start_line();
    draw_from(buf, 0, pos);
}

// Erases the completions listed above the line, where they are still all on the screen.
static void clear_list(const char *buf, int pos)
{
    if (last_completion.lines > 0) {
        move_to(0);
        printf("\033[%dA\033[0J", last_completion.lines);
        cursor = 0;
        draw_line(buf, pos);
    }
    last_completion.lines = 0;
    last_completion.displayed = 0;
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

        if (term_parse_size(seq, n + 3, &rows, &cols) > 0) {
            cols_silent = false; // it came late, but the terminal does answer
        }
        switch (final) {
            case 'A':
                return KEY_UP;
            case 'B':
                return KEY_DOWN;
            case 'C':
                return KEY_RIGHT;
            case 'D':
                return KEY_LEFT;
            case 'H':
                return KEY_HOME;
            case 'F':
                return KEY_END;
        }
        if (final == '~' && (seq[3] == '~' || seq[3] == ';')) {
            switch (seq[2]) {
                case '1':
                case '7':
                    return KEY_HOME;
                case '4':
                case '8':
                    return KEY_END;
                case '3':
                    return KEY_DELETE;
            }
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

// A match as listed: without the directory the line already shows.
static const char *base_of(const char *match)
{
    const char *base = match;
    for (const char *p = match; *p; p++) {
        if (*p == '/' && p[1]) {
            base = p + 1;
        }
    }
    return base;
}

// Prints the matches in columns, down then across; returns the rows they take.
static int print_matches(char **matches, int count)
{
    int widest = 0;
    for (int i = 0; i < count; i++) {
        int w = cells(base_of(matches[i]), (int)strlen(base_of(matches[i])));
        widest = w > widest ? w : widest;
    }
    int across = cols / (widest + 2) > 0 ? cols / (widest + 2) : 1;
    int down = (count + across - 1) / across;
    int taken = 0;
    for (int r = 0; r < down; r++) {
        int w = 0;
        for (int i = r; i < count; i += down) {
            const char *name = base_of(matches[i]);
            w = cells(name, (int)strlen(name));
            printf("%s", name);
            for (int pad = w; i + down < count && pad < widest + 2; pad++) {
                printf(" ");
            }
        }
        printf("\n");
        taken += across == 1 && w > 0 ? (w - 1) / cols + 1 : 1;
    }
    return taken;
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
                know_size();
                move_to(line_cells);
                settle_cursor();
                printf("\n");
                int lines = line_cells / cols + 1 + print_matches(matches, match_count);
                cursor = 0; // the caller draws the line again below them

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
    char cwd[256], prompt[sizeof(cwd) + 16];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        cwd[0] = '\0';
    }
    snprintf(prompt, sizeof(prompt), "perspicua:%s$ ", cwd);
    printf("%s", prompt);
    prompt_cells = cells(prompt, (int)strlen(prompt));
}

static int char_before(const char *buf, int pos)
{
    while (pos > 0 && (buf[--pos] & 0xC0) == 0x80) {}
    return pos;
}

static int char_after(const char *buf, int pos)
{
    if (buf[pos]) {
        while ((buf[++pos] & 0xC0) == 0x80) {}
    }
    return pos;
}

// Where the word before pos starts, with the blanks after it.
static int word_before(const char *buf, int pos)
{
    while (pos > 0 && buf[pos - 1] == ' ') {
        pos--;
    }
    while (pos > 0 && buf[pos - 1] != ' ') {
        pos--;
    }
    return pos;
}

// Takes bytes [from, to) out of the line and leaves the cursor there.
static int cut(char *buf, int from, int to)
{
    if (from < to) {
        overflowed = false;
        memmove(buf + from, buf + to, strlen(buf + to) + 1);
        draw_from(buf, from, from);
    }
    return from;
}

// Puts one character's n bytes in at pos, if they fit; returns where the cursor goes.
static int insert(char *buf, size_t size, int pos, const char *s, int n)
{
    size_t len = strlen(buf);
    if (len + (size_t)n >= size) {
        overflowed = true;
        return pos;
    }
    memmove(buf + pos + n, buf + pos, len - (size_t)pos + 1);
    memcpy(buf + pos, s, (size_t)n);
    if ((size_t)pos == len) {
        printf("%s", buf + pos);
        cursor = ++line_cells;
        just_printed = true;
    } else {
        draw_from(buf, pos, pos + n);
    }
    return pos + n;
}

// The bytes of a character that UTF-8 spells with this first one; 0 if none starts so.
static int utf8_length(int first)
{
    return first < 0x80                    ? 1
           : first >= 0xC2 && first < 0xE0 ? 2
           : first >= 0xE0 && first < 0xF0 ? 3
           : first >= 0xF0 && first < 0xF5 ? 4
                                           : 0;
}

// The history entry back steps before the last, or an empty line for -1.
static int show_history(char *buf, int back)
{
    history_index = back;
    overflowed = false;
    strcpy(buf, back < 0 ? "" : history[history_count - 1 - back]);
    draw_from(buf, 0, (int)strlen(buf));
    return (int)strlen(buf);
}

// One whole edited line, with history, completion and echo; returns its length, -1 at the end.
int sh_read_line(char *buf, size_t size)
{
    int pos = 0; // the cursor's byte in buf
    char part[4];
    int part_len = 0; // bytes so far of a character that takes several
    buf[0] = '\0';
    overflowed = false;

    history_index = -1;
    last_completion.displayed = 0;
    last_completion.lines = 0;
    last_completion.buffer[0] = '\0';
    cursor = line_cells = prompt_cells;
    just_printed = true;
    cols_asked = false;

    // A full-screen program killed outright leaves the cursor hidden and line wrap off.
    printf("\033[?25h\033[?7h");

    while (1) {
        int key = read_key();
        int len = (int)strlen(buf);

        if (key >= 0x80 && key <= 0xFF) {
            if ((key & 0xC0) != 0x80) {
                part_len = 0;
            } else if (part_len == 0) {
                continue;
            }
            part[part_len++] = (char)key;
            int need = utf8_length((unsigned char)part[0]);
            if (part_len < need) {
                continue;
            }
            if (need > 0) {
                clear_list(buf, pos);
                pos = insert(buf, size, pos, part, need);
            }
            part_len = 0;
            continue;
        }
        part_len = 0;

        if (key == KEY_TAB) {
            pos = do_completions(buf, &len, pos);
            draw_line(buf, pos);
            // Listed past the top of the screen, they cannot be erased.
            if (last_completion.lines + line_cells / cols + 1 > rows) {
                last_completion.lines = 0;
            }
            continue;
        }
        if (key == 27) {
            continue;
        }

        clear_list(buf, pos);
        switch (key) {
            case KEY_EOF:
                // A partial line still runs; the next call reports the end of input.
                if (len == 0) {
                    return -1;
                }
                // fall through
            case '\n':
            case '\r':
                move_to(line_cells);
                printf("\n");
                if (overflowed) {
                    fprintf(stderr, "sh: line longer than %d bytes\n", (int)size - 1);
                    g_last_status = 2;
                    return 0;
                }
                return len;
            case KEY_INTR:
                move_to(line_cells);
                printf("^C\n");
                buf[0] = '\0';
                g_last_status = 128 + SIGINT;
                return 0;
            case KEY_CTRL('D'):
                if (len == 0) {
                    printf("\n");
                    return -1;
                }
                // fall through
            case KEY_DELETE:
                pos = cut(buf, pos, char_after(buf, pos));
                break;
            case KEY_BACKSPACE:
            case '\b':
                pos = cut(buf, char_before(buf, pos), pos);
                break;
            case KEY_CTRL('U'):
                pos = cut(buf, 0, pos);
                break;
            case KEY_CTRL('K'):
                pos = cut(buf, pos, len);
                break;
            case KEY_CTRL('W'):
                pos = cut(buf, word_before(buf, pos), pos);
                break;
            case KEY_CTRL('L'):
                printf("\033[H\033[2J");
                cursor = 0;
                draw_line(buf, pos);
                break;
            case KEY_LEFT:
                pos = char_before(buf, pos);
                move_to(prompt_cells + cells(buf, pos));
                break;
            case KEY_RIGHT:
                pos = char_after(buf, pos);
                move_to(prompt_cells + cells(buf, pos));
                break;
            case KEY_HOME:
            case KEY_CTRL('A'):
                pos = 0;
                move_to(prompt_cells);
                break;
            case KEY_END:
            case KEY_CTRL('E'):
                pos = len;
                move_to(line_cells);
                break;
            case KEY_UP:
                if (history_index < history_count - 1) {
                    pos = show_history(buf, history_index + 1);
                }
                break;
            case KEY_DOWN:
                if (history_index >= 0) {
                    pos = show_history(buf, history_index - 1);
                }
                break;
            default:
                if (key >= 32 && key < 127) {
                    char c = (char)key;
                    pos = insert(buf, size, pos, &c, 1);
                }
        }
    }
}
