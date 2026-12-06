#define _GNU_SOURCE 1
#include <config.h>
#include <dlfcn.h>
#include <errno.h>
#include <fnmatch.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#include "builtins.h"
#include "variables.h"
#include "execute_cmd.h"
#include "common.h"
#include "shell.h"
#include "externs.h"
#include "alias.h"
#include "version.h"
#include "unwind_prot.h"
#include "xmalloc.h"
#include "quit.h"
#include <readline/readline.h>
#include <readline/history.h>
#include <readline/keymaps.h>
#include <readline/tilde.h>
#ifdef BINIT_EXPECTED_BASH
#if DEFAULT_COMPAT_LEVEL != BINIT_EXPECTED_BASH || \
    RL_READLINE_VERSION != (0x0800 + BINIT_EXPECTED_BASH % 10)
#error "release module requires matching Bash and Readline headers"
#endif
#endif
#include "menu.h"
#include "effects.h"
#include "layout.h"
#include "worker.h"
#include "prompt_worker.h"
#ifdef BINIT_HIGHLIGHT
#include "highlight.h"
#endif

#define EXPORT __attribute__((visibility("default")))
#define INPUT_LIMIT 128

enum key {
    KEY_UP = 256, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_BACKWARD,
    KEY_HOME, KEY_END, KEY_PAGE_UP, KEY_PAGE_DOWN, KEY_REPLAY
};

enum history_scope { HISTORY_ALL, HISTORY_DIRECTORY, HISTORY_SESSION };

struct context {
    char *line;
    int point, mark;
    rl_compdisp_func_t *display;
    rl_command_func_t *last;
    rl_hook_func_t *event;
    rl_getc_func_t *input_getc;
    rl_hook_func_t *input_event;
    int query_items, show_all, prefix_first;
    bool transient_input, undo, captured, painted, resized, oversized, bare_escape, interrupted, escape_wait;
    int row, column, rows, columns, height, list_rows, cells, cell_width, description_column;
    int input[INPUT_LIMIT];
    size_t input_count, input_index;
    long input_deadline;
    char sequence[32];
    size_t sequence_length;
    struct binit_menu menu;
    bool filtering, history, filenames, delete_pending;
    bool history_cycling;
    enum history_scope history_scope;
    const char **history_items;
    bool history_truncated;
    char history_basis[BINIT_QUERY_SIZE];
    char *delete_text;
    const HIST_ENTRY *delete_entry;
    time_t delete_time;
    char word[64];
    /* File type of each filename candidate, looked up when first shown: 0 unknown, then a file_kind. */
    unsigned char *kinds;
    /* A fallback opened with the typed text as its filter keeps the line as it was typed. */
    char *typed_line;
    int typed_point;
    /* Readline's bell style, silenced while the first attempt may find nothing. */
    char bell_style[16];
    /* A menu of the files a typed pattern matches; `*` inserts every one. */
    char **glob_matches;
    bool glob, insert_all;
    /* Descriptions from the command's manual page, one per candidate or NULL, and the candidates the
       manual page supplied when Bash's completion offered none. */
    const char **descriptions;
    size_t description_count;
    char **option_values;
};

struct binding {
    Keymap map;
    rl_command_func_t *previous;
    bool owned;
};

static struct context *active;
static struct binding bindings[2];
static FUNMAP *function_entry;
static bool enabled;
static int terminal_support;
extern struct builtin binit_complete_struct;
static int native_complete(int, int);
static void install_pre_input_hook(void);
static void remove_unused_pre_input_hook(void);
extern int running_trap;
static rl_hook_func_t *previous_pre_input;
static bool pre_input_installed;
static bool wait_enabled;
static bool wait_edit_armed;
static rl_voidfunc_t *wait_previous_display;
static void wait_edit_display(void);
static void finish_wait_edit(void);
static bool history_enabled, history_owns_suggestions, history_dismissed, history_live;
static enum binit_match history_method;
static bool history_context_enabled, history_delete_enabled;
static enum history_scope history_scope;
struct history_context_entry {
    const HIST_ENTRY *entry;
    char *line, *directory;
    time_t time;
    int status;
    long duration_ms;
};
static struct history_context_entry history_context[1000];
static const HIST_ENTRY *history_last_entry;
static char *history_last_directory;
static long history_command_started;
static bool history_input_enabled;
static bool history_painted, colors_painted;
static bool history_deprep_active, history_deprep_running, history_deprep_detached;
static rl_voidfunc_t *history_previous_deprep, *history_base_deprep;
static char history_line[4097];
static struct binding history_tabs[2], history_searches[2], word_keys[2], clear_key;
static bool keys_enabled;
/* Space and Enter in emacs-standard, vi-insert and vi-command while abbreviations are on. */
static struct binding abbreviation_keys[3][3];
static bool abbreviations_enabled;
/* Whether `?` has shown the panel keys; remembered for the shell session. */
static bool keys_shown;
static size_t history_matches;
static bool poll_installed;
static bool poll_running;
static bool poll_removal_deferred;
static bool poll_explicit;
/* The idle poll also runs while a job may print a `set -b` notice during the line. */
static bool notice_poll;
static long last_poll;
static rl_hook_func_t *previous_event_hook;
static bool suggestions_enabled;
enum suggestion_strategy { SUGGEST_HISTORY = 1, SUGGEST_PREVIOUS, SUGGEST_COMPLETION, SUGGEST_DIRECTORY, SUGGEST_PATH };
enum suggestion_unit { SUGGEST_FULL, SUGGEST_WORD, SUGGEST_CHARACTER };
static enum suggestion_strategy suggestion_strategies[5] = {SUGGEST_HISTORY};
static size_t suggestion_strategy_count = 1;
static enum suggestion_unit suggestion_accept;
static int suggestion_limit = 4096;
static const char *suggestion_style = "\033[2;3m";
static char suggestion_ignore[1025], suggestion_completion_ignore[1025];
static char suggestion_preview_line[4097], suggestion_preview_value[1025];
static char suggestion_preview_directory[4097];
static bool suggestion_preview_enabled;
/* The rest of a file or command name that the last word begins, answered by the path worker for the
   line and directory it was asked about. */
static struct {
    char line[4097], directory[4097], value[1025];
    bool enabled, pending;
} path_suggestion;
static bool suggestion_poll;
static bool highlighting_enabled;
/* The lines already entered of a command Bash is still reading at PS2, each ending in a newline, so a
   continuation line is colored as part of the whole command. Unknown when a line did not fit. */
static char entered_lines[4096];
static size_t entered_length;
static bool entered_known;
/* The colors of the last painted line, for binit report. */
static uint8_t painted_colors[4096];
static size_t painted_length;
/* Set by each redisplay: Bash can leave the input twice after Ctrl-C, and the second time the overlays
   are already erased, so only the first exit from a line is recorded. */
static bool line_snapshot_due;
static bool overlay_prompt(void);
static bool highlighting_poll;
static bool suggestion_visible, ghost_on_blank_row;
static int ghost_column;
static bool redisplay_running;
static rl_voidfunc_t *previous_redisplay;

/* Readline runs the event hook only after its keyboard timeout, 0.1 s by default, passes without input.
   While a lookup is pending the hook runs every 10 ms, so the answer replaces the provisional color or
   shows the suggestion within a frame or two; Readline's own timeout returns once nothing is pending. */
#define FAST_POLL_US 10000
static int saved_keyboard_timeout = -1;
static bool fast_poll_highlight, fast_poll_suggestion;

static void update_fast_poll(void)
{
    bool on = fast_poll_highlight || fast_poll_suggestion;
    if (on && saved_keyboard_timeout < 0) {
        saved_keyboard_timeout = rl_set_keyboard_input_timeout(FAST_POLL_US);
    } else if (!on && saved_keyboard_timeout >= 0) {
        rl_set_keyboard_input_timeout(saved_keyboard_timeout);
        saved_keyboard_timeout = -1;
    }
}

static rl_voidfunc_t **editor_display_slot(void)
{
    return rl_redisplay_function == wait_edit_display ? &wait_previous_display : &rl_redisplay_function;
}
static int option(const char *);
static size_t history_panel(const char **, const struct binit_layout *, int, int, bool);
static void history_draw(const char **, size_t, int, int *);
static void history_clear(void);
static int history_tab(int, int);
static int binit_history_search(int, int);
static void refresh_history_results(struct context *, bool);
static void completion_cleanup(void *);
static void select_history_delete(struct context *);
static void delete_history_line(const struct context *);
static const struct history_context_entry *history_context_for(const char *);
static const struct history_context_entry *history_context_at(HIST_ENTRY *, int);
static time_t history_time_for(const char *);
static bool panel_color(void);
static void write_highlighted(const char *, const char *, enum binit_match, const char *, bool);
static void install_poll_hook(void);
static void remove_poll_hook(void);
static void path_suggestion_reset(void);
static void detach_poll_hook(void);

/* The expansion of an abbreviation in the BINIT_ABBREVIATIONS associative array, or NULL. */
static const char *abbreviation_value(const char *name)
{
    if (!abbreviations_enabled || !*name) return NULL;
    SHELL_VAR *table = find_variable("BINIT_ABBREVIATIONS");
    if (!table || !assoc_p(table) || invisible_p(table)) return NULL;
    const char *value = assoc_reference(assoc_cell(table), (char *)name);
    return value && *value ? value : NULL;
}

/* Option and summary lookups read aliases in every build, not only with highlighting. */
extern int expand_aliases;
#ifdef BINIT_HIGHLIGHT
extern int find_reserved_word(char *);

/* Whether an alias leaves the next typed word in command position or opens a construct that the typed
   words continue, as alias then='if true; then' does. Such a line cannot be read without expanding
   the alias, so it stays uncolored; any other alias reads as a command whose arguments follow. */
static bool alias_reshapes(const alias_t *alias)
{
    static const char *const openers[] = {"!", "[[", "case", "coproc", "do", "elif", "else", "for",
                                          "function", "if", "in", "select", "then", "time", "until", "while", "{"};
    for (int depth = 0; alias && depth < 8; ++depth) {
        const char *value = alias->value;
        size_t length = strlen(value), segment = 0;
        while (length && strchr(" \t\n", value[length - 1])) --length;
        if (!length) return true;
        char quote = 0;
        for (size_t i = 0; i < length; ++i) {
            if (quote) {
                if (value[i] == quote) quote = 0;
                else if (value[i] == '\\' && quote == '"') ++i;
            } else if (value[i] == '\\') {
                ++i;
            } else if (value[i] == '\'' || value[i] == '"') {
                quote = value[i];
            } else if (strchr(";|&\n(", value[i])) {
                segment = i + 1;
            }
        }
        if (quote || strchr("|&;({\\", value[length - 1])) return true;
        size_t start = length;
        while (start > segment && !strchr(" \t", value[start - 1])) --start;
        for (size_t i = 0; i < sizeof openers / sizeof *openers; ++i)
            if (strlen(openers[i]) == length - start && !memcmp(value + start, openers[i], length - start)) return true;
        while (segment < length && strchr(" \t", value[segment])) ++segment;
        size_t head = strcspn(value + segment, " \t");
        char name[257];
        if (!head || head >= sizeof name) return false;
        memcpy(name, value + segment, head);
        name[head] = '\0';
        const alias_t *next = find_alias(name);
        if (!next || next == alias) return false;
        alias = next;
    }
    return true;
}

static bool alias_context_unknown(const char *line)
{
    while (*line == ' ' || *line == '\t') ++line;
    size_t length = 0;
    while (line[length] && !strchr(" \t\n;|&()<>", line[length])) ++length;
    if (!length || length > 256 || !expand_aliases) return false;
    char name[257];
    memcpy(name, line, length);
    name[length] = '\0';
    const alias_t *alias = find_alias(name);
    return alias && alias_reshapes(alias);
}

/* The text an alias expands to, for the highlighter to read the words a command really receives. */
static const char *highlight_alias_value(const char *word, size_t length)
{
    char name[257];
    if (!expand_aliases || !length || length >= sizeof name) return NULL;
    memcpy(name, word, length);
    name[length] = '\0';
    const alias_t *alias = find_alias(name);
    // An abbreviation is read like an alias: its expansion is what the line will run.
    return alias ? alias->value : abbreviation_value(name);
}
#endif

/* Whether every character of the typed line has a width. A tab does: the layout expands it to the next
   multiple of eight columns, as Readline draws it. */
static bool line_measurable(const char *text, size_t size)
{
    for (size_t start = 0; start <= size;) {
        const char *tab = memchr(text + start, '\t', size - start);
        size_t end = tab ? (size_t)(tab - text) : size;
        if (binit_cells(text + start, end - start) < 0) return false;
        if (!tab) break;
        start = end + 1;
    }
    return true;
}

static bool suggestion_eligible(void)
{
    if (!suggestions_enabled || active || !interactive_shell || executing_builtin || running_trap || parse_and_execute_level || get_current_prompt_level() != 1 ||
        rl_point != rl_end || rl_end <= 0 || rl_end > suggestion_limit || !rl_line_buffer) return false;
    return line_measurable(rl_line_buffer, (size_t)rl_end);
}

/* The newest entry that begins with the last searched prefix. A longer prefix can match only there or
   in an older entry, so typing on scans each entry at most once instead of the whole history per key.
   The history's length, array and last line identify it; Readline also rewrites an entry in place when a
   recalled line is edited, so browsing history drops the cache (history_scan_forget). */
static struct {
    char prefix[4097];
    size_t length;
    int newest;
    int history_length;
    HIST_ENTRY **entries;
    uint64_t last_line;
} prefix_scan = {.newest = -2};

static uint64_t history_line_hash(HIST_ENTRY **entries)
{
    uint64_t hash = 1469598103934665603u;
    const char *line = history_length > 0 && entries[history_length - 1]->line ? entries[history_length - 1]->line : "";
    for (const unsigned char *p = (const unsigned char *)line; *p; ++p) hash = (hash ^ *p) * 1099511628211u;
    return hash;
}

static void history_scan_forget(void)
{
    if (where_history() != history_length) prefix_scan.newest = -2;
}

static int history_scan_start(HIST_ENTRY **entries, uint64_t last_line)
{
    size_t length = (size_t)rl_end;
    if (prefix_scan.newest != -2 && where_history() == history_length && prefix_scan.history_length == history_length &&
        prefix_scan.entries == entries &&
        prefix_scan.last_line == last_line &&
        prefix_scan.length <= length && memcmp(prefix_scan.prefix, rl_line_buffer, prefix_scan.length) == 0)
        return prefix_scan.newest;
    return history_length - 1;
}

static void history_scan_record(HIST_ENTRY **entries, int start, uint64_t last_line)
{
    size_t length = (size_t)rl_end;
    if (length >= sizeof prefix_scan.prefix || where_history() != history_length) {
        prefix_scan.newest = -2;
        return;
    }
    int newest = -1;
    for (int i = start; i >= 0; --i)
        if (entries[i]->line && strncmp(entries[i]->line, rl_line_buffer, length) == 0) {
            newest = i;
            break;
        }
    memcpy(prefix_scan.prefix, rl_line_buffer, length);
    prefix_scan.length = length;
    prefix_scan.newest = newest;
    prefix_scan.history_length = history_length;
    prefix_scan.entries = entries;
    prefix_scan.last_line = last_line;
}

/* Searches this shell's history from the newest entry down to `lowest`. */
static const char *memory_prefix(bool previous, bool directory, int lowest)
{
    HIST_ENTRY **entries = history_list();
    if (!entries) return NULL;
    const char *fallback = NULL;
    const char *last = history_length > 0 ? entries[history_length - 1]->line : NULL;
    const char *cwd = directory ? get_string_value("PWD") : NULL;
    uint64_t last_line = history_line_hash(entries);
    int start = history_scan_start(entries, last_line);
    history_scan_record(entries, start, last_line);
    for (int i = prefix_scan.newest == -2 ? start : prefix_scan.newest; i >= lowest; --i) {
        const char *line = entries[i]->line;
        if (!line || strncmp(line, rl_line_buffer, (size_t)rl_end) != 0 || !line[rl_end]) continue;
        if (directory) {
            const struct history_context_entry *entry = history_context_at(entries[i], i);
            if (!entry || !cwd || strcmp(entry->directory, cwd) != 0) continue;
        }
        const char *suffix = line + rl_end;
        size_t size = strnlen(suffix, 1025);
        // An entry that cannot be shown is skipped; an older one may still match.
        if (size > 1024 || binit_cells(suffix, size) < 0) continue;
        if (suggestion_ignore[0] && fnmatch(suggestion_ignore, line, 0) == 0) continue;
        if (!previous) return suffix;
        if (!fallback) fallback = suffix;
        if (last && i > 0 && i < history_length - 1 && entries[i - 1]->line &&
            strcmp(entries[i - 1]->line, last) == 0) return suffix;
    }
    return fallback;
}

/* Bash counts the commands of this session not yet written to HISTFILE; `history -a` resets it. `history -d`
   of an older entry also lowers it, so the newest unsaved command can then be found after HISTFILE's lines. */
extern int history_lines_this_session;

/* Lines appended to HISTFILE after this shell started, oldest first. Bash keeps each shell's history in
   memory, so without them a command run in another open shell is not suggested until a new shell starts.
   With `history -a` at each prompt they also hold this shell's own commands, in the order all shells ran
   them. Read once per line, from where the last read stopped. */
static struct {
    char **lines;
    size_t count, capacity;
    off_t offset;
    dev_t device;
    ino_t inode;
    bool started, due, missing;
    char path[4096];
    // The last prefix no line matched, at the line count it was searched with.
    char unmatched[4097];
    size_t unmatched_count;
} shared_history = {.due = true};

enum { SHARED_HISTORY_LIMIT = 100000, SHARED_READ_LIMIT = 1 << 20 };

static void shared_history_forget(void)
{
    for (size_t i = 0; i < shared_history.count; ++i) free(shared_history.lines[i]);
    shared_history.count = 0;
    shared_history.unmatched[0] = '\0';
}

static void shared_history_add(const char *line, size_t length)
{
    // A line this long cannot be shown as a suggestion; it would only hold memory.
    if (!length || length > 4096 || (line[0] == '#' && length > 1 && strspn(line + 1, "0123456789") == length - 1)) return;
    if (shared_history.count == SHARED_HISTORY_LIMIT) {
        // Past the limit the oldest half goes, as Bash trims its own list to HISTSIZE.
        size_t drop = SHARED_HISTORY_LIMIT / 2;
        for (size_t i = 0; i < drop; ++i) free(shared_history.lines[i]);
        memmove(shared_history.lines, shared_history.lines + drop, (shared_history.count - drop) * sizeof *shared_history.lines);
        shared_history.count -= drop;
    }
    if (shared_history.count == shared_history.capacity) {
        size_t capacity = shared_history.capacity ? shared_history.capacity * 2 : 256;
        char **lines = realloc(shared_history.lines, capacity * sizeof *lines);
        if (!lines) return;
        shared_history.lines = lines;
        shared_history.capacity = capacity;
    }
    char *copy = malloc(length + 1);
    if (!copy) return;
    memcpy(copy, line, length);
    copy[length] = '\0';
    shared_history.lines[shared_history.count++] = copy;
}

static void shared_history_refresh(void)
{
    if (!shared_history.due) return;
    shared_history.due = false;
    const char *path = get_string_value("HISTFILE");
    struct stat info;
    if (!path || !*path || strlen(path) >= sizeof shared_history.path) return;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
        // Bash read nothing at startup: once another shell creates the file, all of it is new.
        if (!shared_history.started) {
            memcpy(shared_history.path, path, strlen(path) + 1);
            shared_history.started = shared_history.missing = true;
        }
        return;
    }
    bool same_path = shared_history.started && strcmp(path, shared_history.path) == 0;
    if (same_path && shared_history.missing) {
        shared_history.missing = false;
        shared_history.device = info.st_dev;
        shared_history.inode = info.st_ino;
        shared_history.offset = 0;
    } else if (!same_path || info.st_dev != shared_history.device || info.st_ino != shared_history.inode ||
               info.st_size < shared_history.offset) {
        // Bash read the file at startup; one rewritten since, as `history -w` after `history -c` does, or
        // another HISTFILE, is new from its current end on, and lines kept from before are dropped.
        shared_history_forget();
        memcpy(shared_history.path, path, strlen(path) + 1);
        shared_history.device = info.st_dev;
        shared_history.inode = info.st_ino;
        shared_history.offset = info.st_size;
        shared_history.started = true;
        shared_history.missing = false;
        return;
    }
    if (info.st_size == shared_history.offset) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    off_t from = shared_history.offset;
    if (info.st_size - from > SHARED_READ_LIMIT) from = info.st_size - SHARED_READ_LIMIT;
    size_t size = (size_t)(info.st_size - from);
    char *text = malloc(size);
    ssize_t got = text ? pread(fd, text, size, from) : -1;
    close(fd);
    if (got > 0) {
        size_t start = 0, end = (size_t)got;
        // A read that skipped ahead starts mid-line: the partial line is dropped.
        if (from != shared_history.offset) {
            const char *newline = memchr(text, '\n', end);
            start = newline ? (size_t)(newline - text) + 1 : end;
        }
        size_t consumed = start;
        for (size_t i = start; i < end; ++i) {
            if (text[i] != '\n') continue;
            shared_history_add(text + consumed, i - consumed);
            consumed = i + 1;
        }
        // A line still being written stays for the next read.
        shared_history.offset = from + (off_t)consumed;
    }
    free(text);
}

static const char *shared_prefix(void)
{
    shared_history_refresh();
    // A longer prefix than one no line matched matches none either, until new lines arrive.
    size_t known = strlen(shared_history.unmatched);
    if (shared_history.unmatched[0] && shared_history.unmatched_count == shared_history.count &&
        (size_t)rl_end >= known && memcmp(rl_line_buffer, shared_history.unmatched, known) == 0) return NULL;
    for (size_t i = shared_history.count; i-- > 0;) {
        const char *line = shared_history.lines[i];
        if (strncmp(line, rl_line_buffer, (size_t)rl_end) != 0 || !line[rl_end]) continue;
        const char *suffix = line + rl_end;
        size_t size = strnlen(suffix, 1025);
        if (size > 1024 || binit_cells(suffix, size) < 0) continue;
        if (suggestion_ignore[0] && fnmatch(suggestion_ignore, line, 0) == 0) continue;
        return suffix;
    }
    if ((size_t)rl_end < sizeof shared_history.unmatched) {
        memcpy(shared_history.unmatched, rl_line_buffer, (size_t)rl_end);
        shared_history.unmatched[rl_end] = '\0';
        shared_history.unmatched_count = shared_history.count;
    }
    return NULL;
}

/* The newest match: this session's commands not yet in HISTFILE, then what all shells appended to it since
   this one started, then the history Bash loaded at startup. The previous and directory strategies need
   Bash's own entries, which carry their order and context. */
static const char *history_prefix(bool previous, bool directory)
{
    if (previous || directory) return memory_prefix(previous, directory, 0);
    int unsaved = history_lines_this_session > 0 ? history_lines_this_session : 0;
    int lowest = unsaved < history_length ? history_length - unsaved : 0;
    const char *suffix = lowest < history_length ? memory_prefix(false, false, lowest) : NULL;
    if (!suffix) suffix = shared_prefix();
    return suffix ? suffix : memory_prefix(false, false, 0);
}

static const char *history_suggestion(void)
{
    if (!suggestion_eligible()) {
        // Where HISTFILE ends when the first prompt appears: what other shells add from then on is new to
        // this one. Their lines are read at the first key of a line, which may come long after its prompt.
        if (suggestions_enabled && !shared_history.started && !rl_end && interactive_shell && !executing_builtin &&
            !running_trap && !parse_and_execute_level && get_current_prompt_level() == 1) {
            shared_history_refresh();
            shared_history.due = true;
        }
        return NULL;
    }
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum suggestion_strategy strategy = suggestion_strategies[i];
        const char *suffix;
        if (strategy == SUGGEST_COMPLETION) {
            const char *cwd = get_string_value("PWD");
            suffix = cwd && suggestion_preview_value[0] && strcmp(suggestion_preview_directory, cwd) == 0 &&
                strcmp(suggestion_preview_line, rl_line_buffer) == 0 ? suggestion_preview_value : NULL;
        } else if (strategy == SUGGEST_PATH) {
            const char *cwd = get_string_value("PWD");
            suffix = cwd && path_suggestion.value[0] && strcmp(path_suggestion.directory, cwd) == 0 &&
                strcmp(path_suggestion.line, rl_line_buffer) == 0 ? path_suggestion.value : NULL;
        } else {
            suffix = history_prefix(strategy == SUGGEST_PREVIOUS, strategy == SUGGEST_DIRECTORY);
        }
        if (suffix) return suffix;
    }
    return NULL;
}

/* Why no suggestion shows for the current line, for binit report. */
static const char *suggestion_problem(void)
{
    if (!suggestions_enabled) return "suggestions-off";
    if (get_current_prompt_level() != 1) return "continuation-line";
    if (rl_end <= 0) return "empty-line";
    if (rl_point != rl_end) return "cursor-not-at-end";
    if (rl_end > suggestion_limit) return "line-over-BINIT_SUGGESTION_LIMIT";
    if (!line_measurable(rl_line_buffer, (size_t)rl_end)) return "line-has-control-characters";
    return "no-match";
}

static int mode_cells(void)
{
    if (!option("show-mode-in-prompt") || rl_display_prompt != rl_prompt) return 0;
    const char *name = rl_editing_mode == 1 /* Readline's emacs mode */ ? "emacs-mode-string" :
                       rl_get_keymap() == vi_insertion_keymap ? "vi-ins-mode-string" : "vi-cmd-mode-string";
    const char *text = rl_variable_value(name);
    return text ? binit_prompt_cells(text) : 0;
}

/* Where Readline has drawn the line, or false when the overlays cannot be placed with confidence. */
/* Why the last current_layout call left the line to Readline, for binit report. */
static const char *layout_problem = "";

static bool current_layout(struct binit_layout *layout, int *rows, int *columns)
{
    const char *up = rl_get_termcap("up");
    layout_problem = "terminal-cannot-move-up";
    if (!rl_line_buffer || !rl_instream || !up || !*up) return false;
    rl_get_screen_size(rows, columns); /* Readline wraps at its own idea of the width */
    int prompt = binit_prompt_cells(rl_display_prompt ? rl_display_prompt : ""), mode = mode_cells();
    layout_problem = prompt < 0 ? "prompt-has-unmarked-escapes" : "mode-string-has-unmarked-escapes";
    if (prompt < 0 && MB_CUR_MAX == 1) {
        // A single-byte locale such as C cannot measure UTF-8 text: Readline counts each byte as a column.
        const char *text = rl_display_prompt ? rl_display_prompt : "", *line = strrchr(text, '\n');
        for (const unsigned char *at = (const unsigned char *)(line ? line + 1 : text); *at; ++at)
            if (*at >= 0x80) {layout_problem = "prompt-text-outside-locale"; break;}
    }
    if (prompt < 0 || mode < 0) return false;
    // Readline marks an edited history line with '*' before the prompt.
    if (option("mark-modified-lines") && current_history() && rl_undo_list) ++prompt;
    layout_problem = "line-has-tabs-or-control-characters";
    if (!binit_layout(prompt + mode, *columns, rl_line_buffer, (size_t)rl_end, (size_t)rl_point, layout)) return false;
    layout_problem = "line-taller-than-screen";
    if (layout->rows > *rows - 1) return false;
    // In horizontal-scroll mode Readline scrolls a long line instead of wrapping it.
    layout_problem = "horizontal-scroll-mode";
    if (option("horizontal-scroll-mode") && (layout->rows != 1 || layout->end.column >= *columns - 1)) return false;
    layout_problem = "";
    return true;
}

/* The overlays are drawn after Readline's redisplay and only ever move relative to Readline's cursor:
   an absolute row from an earlier cursor query is wrong after the screen scrolls or reflows. */
static void move_to(int *row, int to_row, int to_column)
{
    if (to_row < *row) fprintf(rl_outstream, "\033[%dA", *row - to_row);
    else if (to_row > *row) fprintf(rl_outstream, "\033[%dB", to_row - *row);
    *row = to_row;
    fprintf(rl_outstream, "\033[%dG", to_column + 1);
}

#ifdef BINIT_HIGHLIGHT
static bool highlighting_extended, highlighting_errors;
static bool highlight_custom_styles;

static const struct {
    const char *name;
    const char *sgr;
} highlight_styles[HL_COLOR_COUNT] = {
    [HL_PLAIN] = {"plain", "0"},
    [HL_COMMENT] = {"comment", "2;3"},
    [HL_STRING] = {"string", "32"},
    [HL_COMMAND] = {"command", "36"},
    [HL_VARIABLE] = {"variable", "33"},
    [HL_KEYWORD] = {"keyword", "1;35"},
    [HL_ALIAS] = {"alias", "96"},
    [HL_FUNCTION] = {"function", "95"},
    [HL_BUILTIN] = {"builtin", "1;36"},
    [HL_EXTERNAL] = {"external", "36"},
    [HL_MISSING] = {"missing", "31"},
    [HL_PATH] = {"path", "4;32"},
    [HL_MISSING_PATH] = {"missing-path", "4;31"},
    [HL_OPTION] = {"option", "34"},
    [HL_EXPANSION] = {"expansion", "93"},
    [HL_SUBSTITUTION] = {"substitution", "35"},
    [HL_REDIRECTION] = {"redirection", "94"},
    [HL_BRACKET] = {"bracket", "1;33"},
    [HL_GIT] = {"git", "1;34"},
    [HL_SYNTAX_ERROR] = {"syntax-error", "1;31"},
};
static char highlight_overrides[HL_COLOR_COUNT][24];

#define HIGHLIGHT_FRAME_LIMIT 16384u
struct highlight_request {
    size_t size, count;
    char frame[HIGHLIGHT_FRAME_LIMIT + 2u];
    char directory[BINIT_HIGHLIGHT_LIMIT + 1u];
};
static struct highlight_request highlight_wanted, highlight_pending, highlight_resolved;
static char highlight_result[BINIT_HIGHLIGHT_TOKENS];
/* Colors from the last answered lookup, by word start, kind ('c' command, 'p' path) and text. A word
   keeps its color while a newer lookup runs when it only grew or shrank at its end, so typing does not
   flash it back to the unresolved color; a different word at the same place, as after recalling
   history, starts unresolved. */
static struct {
    size_t start, length;
    char kind;
    uint8_t color;
    char text[64];
} highlight_shown[BINIT_HIGHLIGHT_TOKENS];
static size_t highlight_shown_count;

static bool highlight_same_word(size_t i, const char *name)
{
    size_t length = strlen(name), common = highlight_shown[i].length < length ? highlight_shown[i].length : length;
    if (common > sizeof highlight_shown[i].text - 1u) common = sizeof highlight_shown[i].text - 1u;
    return memcmp(highlight_shown[i].text, name, common) == 0;
}

static bool highlight_options(void)
{
    const char *extended = get_string_value("BINIT_HIGHLIGHT_EXTENDED");
    const char *errors = get_string_value("BINIT_HIGHLIGHT_ERRORS");
    if (extended && *extended && strcmp(extended, "0") != 0 && strcmp(extended, "1") != 0) {
        fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_EXTENDED\n", stderr);
        return false;
    }
    if (errors && *errors && strcmp(errors, "0") != 0 && strcmp(errors, "1") != 0) {
        fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_ERRORS\n", stderr);
        return false;
    }
    char styles[HL_COLOR_COUNT][sizeof highlight_overrides[0]] = {{0}};
    const char *p = get_string_value("BINIT_HIGHLIGHT_STYLES");
    bool custom = p && *p;
    while (p && *p) {
        const char *separator = strchr(p, ',');
        const char *end = separator ? separator : p + strlen(p);
        const char *value = memchr(p, '=', (size_t)(end - p));
        if (!value) goto bad_style;
        size_t color = 0, name_size = (size_t)(value - p);
        while (color < HL_COLOR_COUNT &&
               (strlen(highlight_styles[color].name) != name_size ||
                memcmp(p, highlight_styles[color].name, name_size) != 0)) ++color;
        ++value;
        size_t size = (size_t)(end - value);
        if (color == HL_COLOR_COUNT || !size || size >= sizeof styles[color] ||
            styles[color][0] || *value == ';' || end[-1] == ';') goto bad_style;
        for (const char *ch = value; ch < end; ++ch) {
            if ((*ch < '0' || *ch > '9') && (*ch != ';' || ch[-1] == ';')) goto bad_style;
        }
        memcpy(styles[color], value, size);
        if (separator && !separator[1]) goto bad_style;
        p = separator ? separator + 1 : NULL;
    }
    memcpy(highlight_overrides, styles, sizeof styles);
    highlighting_extended = !extended || !*extended || strcmp(extended, "1") == 0;
    highlighting_errors = errors && strcmp(errors, "1") == 0;
    highlight_custom_styles = custom;
    return true;
bad_style:
    fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_STYLES\n", stderr);
    return false;
}

static void set_highlighting_poll(bool on)
{
    highlighting_poll = on;
    fast_poll_highlight = on;
    update_fast_poll();
}

static void highlight_work_reset(void)
{
    binit_path_worker_close(BINIT_PATH_HIGHLIGHT);
    highlight_wanted.size = highlight_pending.size = highlight_resolved.size = 0;
    highlight_shown_count = 0;
    if (highlighting_poll && !suggestion_poll && !poll_explicit && !notice_poll) remove_poll_hook();
    set_highlighting_poll(false);
}

static bool same_highlight_request(const struct highlight_request *a, const struct highlight_request *b)
{
    return a->size && a->size == b->size && memcmp(a->frame, b->frame, a->size) == 0 &&
           strcmp(a->directory, b->directory) == 0;
}

static bool highlight_field(struct highlight_request *request, char kind, const char *text)
{
    size_t remaining = sizeof request->frame - request->size;
    size_t length = strnlen(text, remaining);
    if (length == remaining || length + 1u + (kind != 0) > remaining) return false;
    if (kind) request->frame[request->size++] = kind;
    memcpy(request->frame + request->size, text, length + 1u);
    request->size += length + 1u;
    return true;
}

static bool highlight_literal(struct binit_highlight_token scope, char *name, bool *quoted)
{
    const char *start = rl_line_buffer + scope.start, *end = rl_line_buffer + scope.end;
    char quote = (*start == '\'' || *start == '"') ? *start++ : '\0';
    *quoted = quote != '\0';
    if (quote && (start == end || *--end != quote)) return false;
    if (start == end || (quote && *start == '~')) return false;
    if (*start == '~' && start[1] != '/') return false;
    char *out = name;
    for (const char *p = start; p < end; ++p) {
        if (quote == '"' && strchr("$\"\\`", *p)) return false;
        if (quote == '\'' && *p == '\'') return false;
        if (!quote && *p == '\\' && p + 1 < end) {
            *quoted = true;
            ++p;
        } else if (!quote && strchr(" \t\r\n'\"`\\$*?[]{}<>()|&;!", *p)) {
            return false;
        }
        *out++ = *p;
    }
    *out = '\0';
    return !(*quoted && *name == '~');
}

static uint8_t highlight_command(char *name, bool quoted)
{
    if (!quoted && find_reserved_word(name) >= 0) return HL_KEYWORD;
    if (!quoted && ((expand_aliases && find_alias(name)) || abbreviation_value(name))) return HL_ALIAS;
    if (find_function(name)) return HL_FUNCTION;
    struct builtin *previous_builtin = current_builtin;
    sh_builtin_func_t *builtin = find_shell_builtin(name);
    current_builtin = previous_builtin;
    return builtin ? HL_BUILTIN : HL_COMMAND;
}

/* The last command word no local name began with; cleared when a line ends, as names may change. */
static char local_unmatched[256];

static bool local_command_scan(const char *prefix, size_t length, const char **keywords, size_t keyword_count)
{
    for (size_t i = 0; i < keyword_count; ++i)
        if (strncmp(keywords[i], prefix, length) == 0) return true;
    for (int i = 0; i < num_shell_builtins; ++i)
        if (shell_builtins[i].name && (shell_builtins[i].flags & BUILTIN_ENABLED) &&
            strncmp(shell_builtins[i].name, prefix, length) == 0) return true;
    bool found = false;
    alias_t **aliases = expand_aliases ? all_aliases() : NULL;
    for (alias_t **alias = aliases; alias && *alias && !found; ++alias)
        found = strncmp((*alias)->name, prefix, length) == 0;
    free(aliases);
    if (found) return true;
    SHELL_VAR **functions = all_visible_functions();
    for (SHELL_VAR **function = functions; function && *function && !found; ++function)
        found = strncmp((*function)->name, prefix, length) == 0;
    free(functions);
    return found;
}

/* Whether a keyword, builtin, alias or function name begins with the command word being typed. */
static bool local_command_begins(const char *prefix)
{
    static const char *keywords[] = {"if", "then", "else", "elif", "fi", "case", "esac", "for", "select", "while",
                                     "until", "do", "done", "function", "time", "coproc"};
    // Typing on: a word that extends one no local name began with needs no second scan.
    size_t length = strlen(prefix);
    if (!length) return false;
    if (local_unmatched[0] && strncmp(prefix, local_unmatched, strlen(local_unmatched)) == 0) return false;
    bool begins = local_command_scan(prefix, length, keywords, sizeof keywords / sizeof *keywords);
    if (!begins && length < sizeof local_unmatched) memcpy(local_unmatched, prefix, length + 1);
    return begins;
}

/* The lookup kind for each role: a command, a file read, an argument, the argument being typed and a
   file written. The command word being typed is 'b': it is not missing while a command begins with it. */
static char highlight_kind(enum binit_highlight_role role)
{
    static const char kinds[] = {[HL_COMMAND_NAME] = 'c', [HL_PATH_NAME] = 'p', [HL_ARGUMENT_NAME] = 'a',
                                 [HL_PARTIAL_NAME] = 'q', [HL_OUTPUT_NAME] = 'o'};
    return kinds[role];
}

/* Only a file that a command reads, or a written file whose directory is missing, is an error; an
   argument that names no file is an ordinary word. 'r' marks the start of an existing name and 'w' a
   new file in an existing directory. */
static uint8_t highlight_path_color(char kind, char result)
{
    switch (result) {
        case 'e': return HL_EXTERNAL;
        case 'm': return HL_MISSING;
        case 'r': return kind == 'b' ? HL_COMMAND : HL_PATH;
        case 'p': return HL_PATH;
        case 'n': return kind == 'p' || kind == 'o' ? HL_MISSING_PATH : HL_PLAIN;
        default: return HL_PLAIN;
    }
}

static void highlight_live(uint8_t *colors, const struct binit_highlight_tokens *tokens)
{
    struct highlight_request *request = &highlight_wanted;
    const char *directory = get_string_value("PWD"), *path = get_string_value("PATH"),
               *home = get_string_value("HOME");
    bool usable = directory && strnlen(directory, sizeof request->directory) < sizeof request->directory;
    struct binit_highlight_token pending[BINIT_HIGHLIGHT_TOKENS];
    char kinds[BINIT_HIGHLIGHT_TOKENS];
    const char *names[BINIT_HIGHLIGHT_TOKENS];
    request->count = 0;
    request->size = 2;
    if (!usable || !highlight_field(request, 0, path ? "1" : "0") ||
        !highlight_field(request, 0, path ? path : "") ||
        !highlight_field(request, 0, home ? home : "")) usable = false;
    for (size_t i = 0; i < tokens->count; ++i) {
        struct binit_highlight_token scope = tokens->items[i];
        char name[BINIT_HIGHLIGHT_LIMIT + 1u];
        bool quoted;
        if (!highlight_literal(scope, name, &quoted)) continue;
        bool command = scope.role == HL_COMMAND_NAME;
        char kind = highlight_kind(scope.role);
        uint8_t color = command ? highlight_command(name, quoted) : HL_PLAIN;
        // A command name being typed stays the command color while a local name begins with it.
        if (command && color == HL_COMMAND && scope.end == (size_t)rl_point) {
            if (local_command_begins(name)) continue;
            kind = 'b';
        }
        if (color != HL_COMMAND && command) {
            if (i == 0 && color == HL_ALIAS && find_alias(name) && alias_reshapes(find_alias(name))) {
                memset(colors, HL_PLAIN, (size_t)rl_end);
                request->size = 0;
            }
            memset(colors + scope.start, color, (size_t)(scope.end - scope.start));
            if (!request->size) return;
        } else {
            size_t at = request->size + 1u;
            if (usable && highlight_field(request, kind, name)) {
                kinds[request->count] = kind;
                names[request->count] = request->frame + at;
                pending[request->count++] = scope;
            }
        }
    }
    if (!request->count) {
        request->size = 0;
        highlight_shown_count = 0;
        return;
    }
    size_t payload = request->size - 2;
    request->frame[0] = (char)(payload & 255u);
    request->frame[1] = (char)(payload >> 8u);
    memcpy(request->directory, directory, strlen(directory) + 1u);
    bool resolved = same_highlight_request(request, &highlight_resolved);
    if (!resolved) {
        const char *manager = get_string_value("__binit_manager");
        if (manager && manager[0] == '/' && !highlighting_poll) {
            set_highlighting_poll(true);
            install_poll_hook();
        }
    }
    for (size_t i = 0; i < request->count; ++i) {
        uint8_t color = HL_PLAIN;
        if (resolved) {
            color = highlight_path_color(kinds[i], highlight_result[i]);
        } else {
            for (size_t j = 0; j < highlight_shown_count; ++j) {
                if (highlight_shown[j].start == pending[i].start && highlight_shown[j].kind == kinds[i] &&
                    highlight_same_word(j, names[i])) color = highlight_shown[j].color;
            }
        }
        if (color) memset(colors + pending[i].start, color, (size_t)(pending[i].end - pending[i].start));
        if (resolved) {
            highlight_shown[i].start = pending[i].start;
            highlight_shown[i].kind = kinds[i];
            highlight_shown[i].color = color;
            highlight_shown[i].length = strlen(names[i]);
            snprintf(highlight_shown[i].text, sizeof highlight_shown[i].text, "%s", names[i]);
        }
    }
    if (resolved) highlight_shown_count = request->count;
}

/* Where the repaint has left the cursor. A row written to the right margin keeps the cursor on its last
   cell until the next cell makes the terminal wrap. */
struct paint_cursor {
    int row, column, columns;
    bool pending;
};

static void paint_spaces(struct paint_cursor *cursor, int cells)
{
    if (cells <= 0) return;
    for (int i = 0; i < cells; ++i) fputc(' ', rl_outstream);
    if (cursor->pending) *cursor = (struct paint_cursor){cursor->row + 1, 0, cursor->columns, false};
    cursor->column += cells;
    cursor->pending = cursor->column >= cursor->columns;
}

static void paint_text(struct paint_cursor *cursor, const char *text, size_t size)
{
    fwrite(text, 1, size, rl_outstream);
    if (cursor->pending) *cursor = (struct paint_cursor){cursor->row + 1, 0, cursor->columns, false};
    cursor->column += binit_cells(text, size);
    cursor->pending = cursor->column >= cursor->columns;
}

static void paint_color(unsigned int *color, unsigned int wanted, bool styled_plain)
{
    if (wanted == *color) return;
    if ((*color || styled_plain) && (wanted || styled_plain) && (highlighting_extended || highlighting_errors || highlight_custom_styles))
        fputs("\033[0m", rl_outstream);
    *color = wanted;
    const char *style = highlight_overrides[wanted][0] ? highlight_overrides[wanted] : highlight_styles[wanted].sgr;
    fprintf(rl_outstream, "\033[%sm", style);
}

/* Ends the current color so padding and row ends stay unstyled. */
static void paint_plain(unsigned int *color, bool styled_plain)
{
    if (*color || styled_plain) fputs("\033[0m", rl_outstream);
    *color = 0;
    if (styled_plain) fprintf(rl_outstream, "\033[%sm", highlight_overrides[HL_PLAIN]);
}

/* Wrapped rows are rewritten as one run that the terminal wraps, as Readline wrote them: moving between
   them would end the terminal's soft wrap, and a copied command would then contain line breaks. Readline
   ends a row at a newline with a line feed, so the repaint moves down there, and it draws a tab as
   spaces. */
static bool paint_colors(const struct binit_layout *layout, int columns, int *row)
{
    uint8_t all[BINIT_HIGHLIGHT_LIMIT];
    char joined[BINIT_HIGHLIGHT_LIMIT];
    // A PS2 line is read after the lines entered before it, so an open quote or a heredoc body continues.
    size_t offset = get_current_prompt_level() == 2 ? entered_length : 0;
    if (offset > sizeof all || (size_t)rl_end > sizeof all - offset) return false;
    const char *text = rl_line_buffer;
    if (offset) {
        memcpy(joined, entered_lines, offset);
        memcpy(joined + offset, rl_line_buffer, (size_t)rl_end);
        text = joined;
    }
    size_t length = offset + (size_t)rl_end;
    uint8_t *colors = all + offset;
    if (highlighting_extended) {
        struct binit_highlight_tokens tokens;
        if (!binit_highlight_extended(text, length, offset + (size_t)rl_point, all, &tokens,
                                      highlight_alias_value)) return false;
        // Name and path checks read their words from the line being edited.
        size_t kept = 0;
        for (size_t i = 0; i < tokens.count; ++i) {
            if (tokens.items[i].start < offset) continue;
            tokens.items[kept] = tokens.items[i];
            tokens.items[kept].start = (uint16_t)(tokens.items[kept].start - offset);
            tokens.items[kept].end = (uint16_t)(tokens.items[kept].end - offset);
            ++kept;
        }
        tokens.count = kept;
        if (tokens.count) highlight_live(colors, &tokens);
    } else if (alias_context_unknown(text)) memset(colors, 0, (size_t)rl_end);
    else if (!binit_highlight(text, length, all)) return false;
    if (highlighting_errors) binit_highlight_errors(text, length, all);
    memcpy(painted_colors, colors, (size_t)rl_end);
    painted_length = (size_t)rl_end;
    move_to(row, 0, layout->column[0]);
    unsigned int color = 0;
    bool styled_plain = highlight_overrides[HL_PLAIN][0] != '\0';
    if (styled_plain) fprintf(rl_outstream, "\033[%sm", highlight_overrides[HL_PLAIN]);
    struct paint_cursor cursor = {0, layout->column[0], columns, false};
    for (int r = 0; r < layout->rows; ++r) {
        size_t start = layout->offset[r], end = r + 1 < layout->rows ? layout->offset[r + 1] : (size_t)rl_end;
        if (r > 0 && rl_line_buffer[start - 1] == '\n') {
            paint_plain(&color, styled_plain);
            fprintf(rl_outstream, "\r\033[%dB", r - cursor.row);
            cursor = (struct paint_cursor){r, 0, columns, false};
        } else if (r > 0) {
            // Readline pads a row with spaces when a wide character moves to the next one.
            if (!cursor.pending) {
                paint_plain(&color, styled_plain);
                paint_spaces(&cursor, columns - cursor.column);
            }
            // A tab that reached the margin continues at the start of this row.
            if (layout->column[r]) {
                paint_color(&color, colors[start - 1], styled_plain);
                paint_spaces(&cursor, layout->column[r]);
            }
        }
        for (size_t i = start; i < end;) {
            if (rl_line_buffer[i] == '\n') {++i; continue;}
            paint_color(&color, colors[i], styled_plain);
            if (rl_line_buffer[i] == '\t') {
                int at = cursor.pending ? 0 : cursor.column, cells = 8 - at % 8;
                paint_spaces(&cursor, cells < columns - at ? cells : columns - at);
                ++i;
                continue;
            }
            size_t next = i + 1u;
            while (next < end && colors[next] == color && rl_line_buffer[next] != '\n' && rl_line_buffer[next] != '\t') ++next;
            paint_text(&cursor, rl_line_buffer + i, next - i);
            i = next;
        }
    }
    fputs("\033[0m", rl_outstream);
    *row = cursor.row;
    return true;
}
#endif

/* Writes the suggestion after the input without using the last column, so it never wraps. */
static bool draw_ghost(const char *suffix, int available)
{
    size_t length = strnlen(suffix, 1025);
    int used;
    size_t size = binit_fit(suffix, length, available, &used);
    bool ellipsis = size < length && available > 0 && binit_cells("\xe2\x80\xa6", 3) == 1;
    if (ellipsis) size = binit_fit(suffix, length, available - 1, &used);
    if (!size && !ellipsis) return false;
    /* NO_COLOR removes colour only: the ghost stays dim so it never reads as typed text. */
    fprintf(rl_outstream, "%s%.*s%s\033[0m", panel_color() ? suggestion_style : "\033[2m", (int)size, suffix,
            ellipsis ? "\xe2\x80\xa6" : "");
    return true;
}

/* Back to a plain Readline line when the overlays can no longer be placed.  A forced update would
   print the first lines of a multi-line prompt again. */
static void reset_display(void)
{
    rl_clear_visible_line();
    fputs("\033[J", rl_outstream);
    rl_on_new_line();
    rl_redisplay();
    colors_painted = suggestion_visible = history_painted = false;
}

/* Readline 8.3 holds _rl_handling_signal at SIGWINCH while it runs a resize's forced update. The state
   bit alone is not enough: a second SIGWINCH during that update runs Readline's asynchronous handler,
   which clears RL_STATE_SIGHANDLER, and the update would then print the prompt at the cursor. The
   marker only counts while Readline waits for a key, where the deferred resize runs; a marker left set
   by a longjmp out of the handler must not turn the first redisplay of a new line into a resize.
   Readline 8.2 lacks the marker, but its asynchronous handler leaves the second signal pending. */
extern int volatile _rl_handling_signal __attribute__((weak));

static bool resizing(void)
{
    if (RL_ISSTATE(RL_STATE_SIGHANDLER)) return true;
    if (!RL_ISSTATE(RL_STATE_READCMD)) return false;
    return (&_rl_handling_signal ? _rl_handling_signal : rl_pending_signal()) == SIGWINCH;
}

/* Readline forces the update only when its screen size changed; an interrupt also redisplays from the
   signal handler (clearing a message) and must not be treated as a resize. */
static void prepare_resize(void)
{
    static int seen_rows, seen_columns;
    int rows, columns;
    rl_get_screen_size(&rows, &columns);
    bool resized = seen_columns && (rows != seen_rows || columns != seen_columns);
    seen_rows = rows;
    seen_columns = columns;
    if (!resized || !resizing() || !rl_outstream) return;
    // Return to the start of the prompt and clear below, as Readline's own resize handling does, so the
    // forced update replaces the old lines.  Terminals reflow wrapped input and the prompt's earlier lines,
    // so the new width places both: a first line wider than the new width now spans several rows.
    struct binit_layout layout;
    int lines = current_layout(&layout, &rows, &columns) ? layout.cursor.row : 0;
    int prompt_rows = binit_prompt_rows(rl_display_prompt ? rl_display_prompt : "", columns);
    if (prompt_rows >= 0) lines += prompt_rows;
    else for (const char *p = rl_display_prompt; p && *p; ++p) lines += *p == '\n';
    if (lines > 0) fprintf(rl_outstream, "\033[%dA", lines);
    fputs("\r\033[J", rl_outstream);
    // A foreign hook can redisplay while SIGWINCH is pending. Its ordinary update
    // still has the prior line cached even though we just erased it.
    rl_on_new_line();
    colors_painted = suggestion_visible = history_painted = false;
}

/* With a redisplay hook installed Readline changes two behaviors: a TERM assignment re-initializes it
   without terminal capabilities, and a resize gets a forced update from wherever the cursor is. */
static void prepare_redisplay(void)
{
    static char reinitialized[256];
    const char *term = get_string_value("TERM"), *up = rl_get_termcap("up");
    if ((!up || !*up) && term && *term && strcmp(term, "dumb") != 0 && strlen(term) < sizeof reinitialized &&
        strcmp(term, reinitialized) != 0) {
        snprintf(reinitialized, sizeof reinitialized, "%s", term);
        rl_voidfunc_t *custom = rl_redisplay_function;
        rl_redisplay_function = rl_redisplay;
        rl_reset_terminal(NULL);
        rl_redisplay_function = custom;
        up = rl_get_termcap("up");
        // Only cache failed resets: a later TERM assignment can drop capabilities again.
        if (up && *up) reinitialized[0] = '\0';
    }
    prepare_resize();
}

/* With `set -b` Bash prints a finished job's notice from its SIGCHLD handler, in the middle of the line being
   typed, and leaves the line broken. While the editor reads a line Binit holds that setting; while a job runs
   the idle poll prints its notice above the prompt and redraws the line, and any notice left is printed by
   Bash before the next prompt, as without `set -b`. */
extern int asynchronous_notification;
/* Bash 5.3 takes the job to report, -1 for all; 5.2 takes no argument and ignores it. Both print only while
   `interactive` is set, which it is not while Readline reads a line. */
extern void notify_and_cleanup(int);
extern int count_all_jobs(void);
static bool notices_held, notice_watch;

static void show_job_notices(void)
{
    if (!notices_held || !rl_outstream || active) return;
    // Only while a job lives, and once more after the last one ends, to print its notice.
    int living = count_all_jobs();
    if (!living && !notice_watch) return;
    notice_watch = living > 0;
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return;
    // A full pipe drops the rest of a notice instead of blocking the shell.
    fcntl(ends[1], F_SETFL, fcntl(ends[1], F_GETFL) | O_NONBLOCK);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    if (saved >= 0 && dup2(ends[1], STDERR_FILENO) >= 0) {
        int was_interactive = interactive;
        interactive = 1;
        notify_and_cleanup(-1);
        interactive = was_interactive;
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
    }
    if (saved >= 0) close(saved);
    close(ends[1]);
    char text[8192];
    size_t size = 0;
    ssize_t got;
    while (size < sizeof text && (got = read(ends[0], text + size, sizeof text - size)) > 0) size += (size_t)got;
    close(ends[0]);
    if (!size) return;
    rl_clear_visible_line();
    fwrite(text, 1, size, rl_outstream);
    fflush(rl_outstream);
    rl_on_new_line();
    rl_forced_update_display();
}

static void hold_job_notices(void)
{
    if (notices_held || !asynchronous_notification || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level) return;
    asynchronous_notification = 0;
    notices_held = true;
    // Bash restarts the key read after SIGCHLD, so no Readline hook runs then: with a job running, the
    // idle poll looks for its notice.
    notice_watch = count_all_jobs() > 0;
    if (notice_watch) {
        notice_poll = true;
        install_poll_hook();
    }
}

static void release_job_notices(void)
{
    if (!notices_held) return;
    notices_held = false;
    notice_watch = false;
    // `set -b` typed in a key binding while the line was read stays on; a `set +b` there is not seen.
    if (!asynchronous_notification) asynchronous_notification = 1;
    if (notice_poll) {
        notice_poll = false;
        if (!suggestion_poll && !highlighting_poll && !poll_explicit) remove_poll_hook();
    }
}

static void suggestion_redisplay(void)
{
    // rl_redisplay runs pending signals when it finishes, so a resize can force a nested update here.
    if (redisplay_running) {prepare_resize(); rl_redisplay(); return;}
    if (poll_removal_deferred && !poll_running) remove_poll_hook();
    history_scan_forget();
    line_snapshot_due = true;
    hold_job_notices();
    prepare_redisplay();
    redisplay_running = true;
    if (previous_redisplay && previous_redisplay != suggestion_redisplay) previous_redisplay();
    else rl_redisplay();
    redisplay_running = false;
#ifdef BINIT_HIGHLIGHT
    if (highlighting_extended) {
        highlight_wanted.size = 0;
        if (!rl_end) highlight_work_reset();
    }
#endif
    if (!interactive_shell || executing_builtin || running_trap || parse_and_execute_level || !overlay_prompt() || !rl_outstream) return;
    struct binit_layout layout;
    int rows, columns;
    if (!current_layout(&layout, &rows, &columns)) {
        history_matches = 0;
        if (colors_painted || suggestion_visible || history_painted) reset_display();
        return;
    }
    bool searching = RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH);
    const char *items[5] = {0};
    const char *suffix = searching ? NULL : history_suggestion();
    size_t matches = history_panel(items, &layout, rows, columns, searching);
    bool colors = false;
#ifdef BINIT_HIGHLIGHT
    colors = highlighting_enabled && !searching && rl_end > 0 && panel_color();
#endif
    if (!rl_end) colors_painted = false;
    if (!colors && !suffix && !matches && !suggestion_visible && !history_painted) return;
    int row = layout.cursor.row;
#ifdef BINIT_HIGHLIGHT
    if (colors && paint_colors(&layout, columns, &row)) colors_painted = true;
#endif
    move_to(&row, layout.end.row, layout.end.column);
    fputs(history_painted && !matches ? "\033[J" : "\033[K", rl_outstream);
    suggestion_visible = suffix && draw_ghost(suffix, columns - layout.end.column - 1);
    ghost_column = layout.end.column;
    ghost_on_blank_row = layout.end.column == 0 && layout.end.row > 0;
    if (matches) history_draw(items, matches, columns, &row);
    else history_painted = false;
    move_to(&row, layout.cursor.row, layout.cursor.column);
    fflush(rl_outstream);
}

static void install_editor_display(void)
{
    rl_voidfunc_t **display = editor_display_slot();
    previous_redisplay = *display;
    *display = suggestion_redisplay;
}

static void remove_editor_display(void)
{
    release_job_notices();
    rl_voidfunc_t **display = editor_display_slot();
    if (*display == suggestion_redisplay) *display = previous_redisplay;
    previous_redisplay = NULL;
}

/* Inserts the suggestion shown at the end of the input, whole or up to the end of its next word; otherwise
   the key keeps its meaning. */
static int accept_unit_or(enum suggestion_unit unit, rl_command_func_t *fallback, int count, int key)
{
    const char *suffix = suggestion_visible ? history_suggestion() : NULL;
    if (suffix) {
        if (unit == SUGGEST_FULL)
            return rl_insert_text(suffix) < 0 ? 1 : 0;
        char text[1025];
        size_t size = 0, length = strlen(suffix);
        bool saw_word = false;
        mbstate_t state = {0};
        while (size < length) {
            wchar_t decoded;
            size_t width = mbrtowc(&decoded, suffix + size, length - size, &state);
            if (!width || width > length - size) break;
            bool word = iswalnum((wint_t)decoded) != 0;
            if (saw_word && !word) break;
            size += width;
            if (unit == SUGGEST_CHARACTER) break;
            saw_word |= word;
        }
        memcpy(text, suffix, size);
        text[size] = '\0';
        return rl_insert_text(text) < 0 ? 1 : 0;
    }
    return fallback ? fallback(count, key) : 0;
}

static int accept_or(rl_command_func_t *fallback, int count, int key)
{
    return accept_unit_or(fallback == rl_end_of_line ? SUGGEST_FULL : suggestion_accept, fallback, count, key);
}

/* Alt-F, Ctrl-Right and Alt-Right take the suggestion one word at a time, as Right takes it whole. */
static int accept_word_or_forward_word(int count, int key) {return accept_unit_or(SUGGEST_WORD, rl_forward_word, count, key);}

static int accept_or_forward_char(int count, int key) {return accept_or(rl_forward_char, count, key);}
static int accept_or_end_of_line(int count, int key) {return accept_or(rl_end_of_line, count, key);}
static int accept_or_self_insert(int count, int key) {return accept_or(rl_insert, count, key);}

#define EMACS_KEYMAP 1u
#define VI_KEYMAP 2u
static const struct {
    const char *sequence;
    rl_command_func_t *original, *wrapper;
    unsigned int keymaps;
} accept_keys[] = {
    {"\006", rl_forward_char, accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[C", rl_forward_char, accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033OC", rl_forward_char, accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[F", rl_end_of_line, accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033OF", rl_end_of_line, accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[4~", rl_end_of_line, accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[8~", rl_end_of_line, accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\005", rl_end_of_line, accept_or_end_of_line, EMACS_KEYMAP},
    /* Stock vi-insert binds Ctrl-F to self-insert. */
    {"\006", rl_insert, accept_or_self_insert, VI_KEYMAP},
    /* Word keys: Escape-f stays a vi command, and an unbound key is taken only where nothing else uses it. */
    {"\033f", rl_forward_word, accept_word_or_forward_word, EMACS_KEYMAP},
    {"\033[1;5C", rl_forward_word, accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;5C", NULL, accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;3C", rl_forward_word, accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;3C", NULL, accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
};
static const char *const accept_keymaps[] = {"emacs-standard", "vi-insert"};
static bool accept_owned[2][sizeof accept_keys / sizeof *accept_keys];

static rl_command_func_t *bound_function(Keymap map, const char *sequence)
{
    int type;
    rl_command_func_t *function = rl_function_of_keyseq_len(sequence, strlen(sequence), map, &type);
    return type == ISFUNC ? function : NULL;
}

static void deprep_install(void);
static void deprep_release(void);

static void disable_suggestions(void)
{
    suggestions_enabled = false;
    suggestion_visible = false;
    if (suggestion_poll && !poll_explicit && !highlighting_poll && !notice_poll) remove_poll_hook();
    suggestion_poll = false;
    suggestion_preview_enabled = false;
    suggestion_preview_line[0] = suggestion_preview_value[0] = '\0';
    path_suggestion_reset();
    path_suggestion.enabled = false;
    if (!highlighting_enabled && !history_enabled) remove_editor_display();
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(accept_keymaps[i]);
        for (size_t j = 0; j < sizeof accept_keys / sizeof *accept_keys; ++j) {
            if (!accept_owned[i][j]) continue;
            accept_owned[i][j] = false;
            if (map && bound_function(map, accept_keys[j].sequence) == accept_keys[j].wrapper)
                rl_bind_keyseq_in_map(accept_keys[j].sequence, accept_keys[j].original, map);
        }
    }
    deprep_release();
}

static bool suggestion_options(void)
{
    const char *strategies = get_string_value("BINIT_SUGGESTION_STRATEGIES");
    const char *unit = get_string_value("BINIT_SUGGESTION_ACCEPT");
    const char *style = get_string_value("BINIT_SUGGESTION_STYLE");
    const char *limit = get_string_value("BINIT_SUGGESTION_LIMIT");
    const char *ignore = get_string_value("BINIT_SUGGESTION_IGNORE");
    const char *completion_ignore = get_string_value("BINIT_SUGGESTION_COMPLETION_IGNORE");
    if (!strategies) strategies = "history,path";
    if (!unit) unit = "full";
    if (!style) style = "dim-italic";
    if (!limit) limit = "4096";
    if (!ignore) ignore = "";
    if (!completion_ignore) completion_ignore = "";
    enum suggestion_strategy order[5];
    size_t count = 0;
    bool preview = false, path = false;
    for (const char *p = strategies; *p;) {
        size_t length = strcspn(p, ",");
        enum suggestion_strategy item;
        if (length == 7 && !strncmp(p, "history", length)) item = SUGGEST_HISTORY;
        else if (length == 8 && !strncmp(p, "previous", length)) item = SUGGEST_PREVIOUS;
        else if (length == 10 && !strncmp(p, "completion", length)) item = SUGGEST_COMPLETION;
        else if (length == 9 && !strncmp(p, "directory", length)) item = SUGGEST_DIRECTORY;
        else if (length == 4 && !strncmp(p, "path", length)) item = SUGGEST_PATH;
        else return false;
        if (count == 5 || (p[length] && !p[length + 1])) return false;
        for (size_t j = 0; j < count; ++j) if (order[j] == item) return false;
        order[count++] = item;
        preview |= item == SUGGEST_COMPLETION;
        path |= item == SUGGEST_PATH;
        p += length + (p[length] ? 1 : 0);
    }
    if (count == 0 || !*limit || strlen(limit) > 4 || strspn(limit, "0123456789") != strlen(limit) ||
        atoi(limit) < 1 || atoi(limit) > 4096 || strlen(ignore) >= sizeof suggestion_ignore ||
        strlen(completion_ignore) >= sizeof suggestion_completion_ignore) return false;
    enum suggestion_unit accept;
    if (!strcmp(unit, "full")) accept = SUGGEST_FULL;
    else if (!strcmp(unit, "word")) accept = SUGGEST_WORD;
    else if (!strcmp(unit, "character")) accept = SUGGEST_CHARACTER;
    else return false;
    const char *escape;
    if (!strcmp(style, "dim-italic")) escape = "\033[2;3m";
    else if (!strcmp(style, "dim")) escape = "\033[2m";
    else if (!strcmp(style, "italic")) escape = "\033[3m";
    else if (!strcmp(style, "plain")) escape = "\033[22m";
    else if (!strcmp(style, "bold")) escape = "\033[1m";
    else if (!strcmp(style, "underline")) escape = "\033[4m";
    else return false;
    memcpy(suggestion_strategies, order, count * sizeof *order);
    suggestion_strategy_count = count;
    suggestion_preview_enabled = preview;
    path_suggestion.enabled = path;
    suggestion_accept = accept;
    suggestion_style = escape;
    suggestion_limit = atoi(limit);
    memcpy(suggestion_ignore, ignore, strlen(ignore) + 1);
    memcpy(suggestion_completion_ignore, completion_ignore, strlen(completion_ignore) + 1);
    return true;
}

static void suggestion_update_poll(void)
{
    bool needed = suggestions_enabled &&
        ((suggestion_preview_enabled && binit_worker_has_provider()) || path_suggestion.enabled);
    if (needed) install_poll_hook();
    if (!needed && suggestion_poll && !poll_explicit && !highlighting_poll && !notice_poll) remove_poll_hook();
    suggestion_poll = needed;
}

static int enable_suggestions(void)
{
    if (suggestions_enabled) return EXECUTION_SUCCESS;
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    if (!suggestion_options()) {builtin_error("invalid BINIT_SUGGESTION configuration"); return EXECUTION_FAILURE;}
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(accept_keymaps[i]);
        if (!map) continue;
        for (size_t j = 0; j < sizeof accept_keys / sizeof *accept_keys; ++j) {
            int type;
            rl_command_func_t *current = rl_function_of_keyseq_len(accept_keys[j].sequence, strlen(accept_keys[j].sequence),
                                                                   map, &type);
            // A NULL original takes only a key that is truly unbound, never a macro or a prefix.
            if (!(accept_keys[j].keymaps & (1u << i)) || type != ISFUNC || current != accept_keys[j].original) continue;
            rl_bind_keyseq_in_map(accept_keys[j].sequence, accept_keys[j].wrapper, map);
            accept_owned[i][j] = true;
        }
    }
    if (!highlighting_enabled && !history_enabled) install_editor_display();
    suggestions_enabled = true;
    suggestion_update_poll();
    deprep_install();
    return EXECUTION_SUCCESS;
}

static int option(const char *name)
{
    const char *value = rl_variable_value(name);
    return value && strcmp(value, "on") == 0;
}

static long milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int timeline_clock(void)
{
    struct timespec now;
    char value[32];
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return EXECUTION_FAILURE;
    snprintf(value, sizeof value, "%jd", (intmax_t)now.tv_sec * 1000000 + now.tv_nsec / 1000);
    return bind_variable("__binit_log_time", value, 0) ? EXECUTION_SUCCESS : EXECUTION_FAILURE;
}

static void terminal_size(int *rows, int *columns)
{
    struct winsize size;
    rl_get_screen_size(rows, columns);
    if (ioctl(fileno(rl_instream), TIOCGWINSZ, &size) == 0 && size.ws_row && size.ws_col) {
        *rows = size.ws_row;
        *columns = size.ws_col;
    }
}

/* How long a bare Esc waits for the rest of a key sequence, like tmux's escape-time. Terminals write
 * a whole sequence at once, so the wait only matters for split transports; BINIT_ESCAPE_MS widens it. */
static int escape_time(void)
{
    const char *value = get_string_value("BINIT_ESCAPE_MS");
    intmax_t milliseconds_value;
    if (value && *value && legal_number(value, &milliseconds_value) && milliseconds_value >= 0 && milliseconds_value <= 1000)
        return (int)milliseconds_value;
    return 10;
}

static int timed_getc(FILE *stream)
{
    struct pollfd fd = {.fd = fileno(stream), .events = POLLIN};
    int timeout = active && active->escape_wait ? escape_time() : 50;
    if (active && active->input_deadline) {
        long now = milliseconds();
        if (!now || now >= active->input_deadline) return READERR;
        long remaining = active->input_deadline - now;
        if (remaining < timeout) timeout = (int)remaining;
    }
    int ready = poll(&fd, 1, timeout);
    if (ready <= 0) {
        if (active) active->interrupted = ready < 0 && errno == EINTR;
        return READERR;
    }
    rl_getc_func_t *reader = active ? active->input_getc : NULL;
    return reader ? reader(stream) : rl_getc(stream);
}

static int read_timed(struct context *ctx)
{
    ctx->input_getc = rl_getc_function;
    ctx->input_event = rl_event_hook;
    ctx->transient_input = true;
    ctx->interrupted = false;
    rl_getc_function = timed_getc;
    rl_event_hook = NULL;
    int key = rl_read_key();
    rl_getc_function = ctx->input_getc;
    rl_event_hook = ctx->input_event;
    ctx->transient_input = false;
    if ((ctx->interrupted || interrupt_state || terminating_signal) && rl_signal_event_hook) (*rl_signal_event_hook)();
    return key;
}

static bool position_reply(const char *text, size_t length, int *row, int *column)
{
    if (length < 6 || text[0] != 27 || text[1] != '[' || text[length - 1] != 'R') return false;
    int values[2] = {0};
    size_t i = 2;
    for (size_t field = 0; field < 2; ++field) {
        size_t digits = 0;
        while (i < length && text[i] >= '0' && text[i] <= '9') {
            if (++digits > 5) return false;
            values[field] = values[field] * 10 + text[i++] - '0';
        }
        if (digits == 0 || values[field] == 0 || values[field] > 65535) return false;
        if (i >= length || text[i] != (field == 0 ? ';' : 'R')) return false;
        ++i;
    }
    if (i != length) return false;
    *row = values[0];
    *column = values[1];
    return true;
}

static bool cursor_position(struct context *ctx, int *row, int *column)
{
    char reply[32] = {0};
    size_t length = 0;
    long now = milliseconds();
    if (!now) return false;
    ctx->input_deadline = now + 120;
    fputs("\033[6n", rl_outstream);
    fflush(rl_outstream);
    bool valid = false;
    while ((now = milliseconds()) > 0 && now < ctx->input_deadline && ctx->input_count + length < INPUT_LIMIT - 8) {
        int key = read_timed(ctx);
        if (key < 0) {
            if (key == READERR && !ctx->interrupted && !interrupt_state && !terminating_signal) continue;
            break;
        }
        if (key == 27 && length) {
            for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
            length = 0;
        }
        if (length == 0 && key != 27) ctx->input[ctx->input_count++] = key;
        else {
            reply[length++] = (char)key;
            if (position_reply(reply, length, row, column)) {valid = true; length = 0; break;}
            if (length == sizeof reply || (length == 2 && key != '[') ||
                (length > 2 && (key < '0' || key > '9') && key != ';')) {
                for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
                length = 0;
            }
        }
    }
    ctx->input_deadline = 0;
    for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
    return valid;
}

static void move_cursor(int row, int column)
{
    fprintf(rl_outstream, "\033[%d;%dH", row, column);
}

// Like Readline's printable_part: only filename completion shows the part after the last slash.
/* A candidate that is a whole path, such as a directory a jump command offers. */
static bool path_like(const struct context *ctx, const char *value)
{
    return !ctx->filenames && (value[0] == '/' || (value[0] == '~' && (value[1] == '/' || !value[1])));
}

static const char *label(const struct context *ctx, const char *value)
{
    if (!ctx->filenames) return value;
    const char *slash = strrchr(value, '/');
    return slash && slash[1] ? slash + 1 : value;
}

/* Puts back the line as typed after a substring fallback that inserted nothing. */
static void restore_typed_line(struct context *ctx)
{
    if (!ctx->typed_line) return;
    rl_replace_line(ctx->typed_line, 0);
    rl_point = ctx->typed_point;
    free(ctx->line);
    ctx->line = ctx->typed_line;
    ctx->point = ctx->typed_point;
    ctx->typed_line = NULL;
}

enum file_kind { KIND_FILE = 1, KIND_DIRECTORY, KIND_LINK, KIND_EXECUTABLE, KIND_OTHER, KIND_MISSING };

/* The type of a filename candidate, as Readline's own listing stats each match it shows. */
static enum file_kind file_kind(struct context *ctx, size_t index)
{
    if (!ctx->filenames) return KIND_FILE;
    if (!ctx->kinds) ctx->kinds = calloc(ctx->menu.total, 1);
    if (ctx->kinds && ctx->kinds[index]) return (enum file_kind)ctx->kinds[index];
    const char *value = ctx->menu.values[index];
    char *path = *value == '~' ? tilde_expand(value) : NULL;
    struct stat link, target;
    enum file_kind kind = KIND_MISSING;
    if (lstat(path ? path : value, &link) == 0) {
        bool resolved = stat(path ? path : value, &target) == 0;
        if (resolved && S_ISDIR(target.st_mode)) kind = KIND_DIRECTORY;
        else if (S_ISLNK(link.st_mode)) kind = KIND_LINK;
        else if (S_ISREG(link.st_mode) && (link.st_mode & 0111)) kind = KIND_EXECUTABLE;
        else if (S_ISREG(link.st_mode)) kind = KIND_FILE;
        else kind = KIND_OTHER;
    }
    free(path);
    if (ctx->kinds) ctx->kinds[index] = (unsigned char)kind;
    return kind;
}

/* The LS_COLORS entry for a key such as `di`, or for a file name's extension, copied into style.
   Values are checked to be plain SGR parameters before they reach the terminal. */
static bool ls_color(const char *key, const char *name, char *style, size_t size)
{
    const char *colors = get_string_value("LS_COLORS");
    if (!colors || !*colors) return false;
    const char *extension = name ? strrchr(name, '.') : NULL;
    size_t key_length = key ? strlen(key) : 0;
    for (const char *entry = colors; *entry;) {
        size_t length = strcspn(entry, ":");
        const char *equals = memchr(entry, '=', length);
        if (equals) {
            size_t name_length = (size_t)(equals - entry), value_length = length - name_length - 1u;
            bool wanted = (key && name_length == key_length && !memcmp(entry, key, key_length)) ||
                (extension && name_length > 1 && entry[0] == '*' && name_length - 1u == strlen(extension) &&
                 !strncasecmp(entry + 1, extension, name_length - 1u));
            if (wanted && value_length && value_length < size && strspn(equals + 1, "0123456789;") >= value_length) {
                memcpy(style, equals + 1, value_length);
                style[value_length] = '\0';
                return true;
            }
        }
        entry += length + (entry[length] ? 1 : 0);
    }
    return false;
}

static const char *kind_style(enum file_kind kind, const char *name, char *style, size_t size)
{
    static const char *const keys[] = {[KIND_DIRECTORY] = "di", [KIND_LINK] = "ln", [KIND_EXECUTABLE] = "ex"};
    static const char *const defaults[] = {[KIND_DIRECTORY] = "1;34", [KIND_LINK] = "1;36", [KIND_EXECUTABLE] = "1;32"};
    if (kind == KIND_FILE && ls_color(NULL, name, style, size)) return style;
    if (kind != KIND_DIRECTORY && kind != KIND_LINK && kind != KIND_EXECUTABLE) return NULL;
    if (ls_color(keys[kind], NULL, style, size)) return style;
    return defaults[kind];
}

static void clear_panel(struct context *ctx)
{
    if (!ctx->painted) return;
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)columns;
    for (int i = 1; i <= ctx->height && ctx->row + i <= rows; ++i) {
        move_cursor(ctx->row + i, 1);
        fputs("\033[0m\033[2K", rl_outstream);
    }
    move_cursor(ctx->row, ctx->column);
    fflush(rl_outstream);
    ctx->painted = false;
}

static bool panel_color(void)
{
    const char *no_color = get_string_value("NO_COLOR");
    const char *term = get_string_value("TERM");
    return !(no_color && *no_color) && !(term && strcmp(term, "dumb") == 0);
}

static void write_highlighted(const char *text, const char *query, enum binit_match match,
                              const char *base_sgr, bool color)
{
    if (!color) {
        fputs(text, rl_outstream);
        return;
    }
    unsigned char mask[2048];
    size_t length = strnlen(text, sizeof mask);
    bool has_match = query && *query && binit_match_mask(text, query, match, mask, length);
    if (!has_match) {
        if (base_sgr && *base_sgr) fprintf(rl_outstream, "\033[%sm%s\033[0m", base_sgr, text);
        else fputs(text, rl_outstream);
        return;
    }
    size_t i = 0;
    while (i < length) {
        unsigned char hit = mask[i];
        size_t next = i + 1;
        while (next < length && mask[next] == hit) ++next;
        if (hit) {
            fputs("\033[1;33m", rl_outstream);
            fwrite(text + i, 1, next - i, rl_outstream);
            fputs("\033[0m", rl_outstream);
        } else if (base_sgr && *base_sgr) {
            fprintf(rl_outstream, "\033[%sm", base_sgr);
            fwrite(text + i, 1, next - i, rl_outstream);
            fputs("\033[0m", rl_outstream);
        } else {
            fwrite(text + i, 1, next - i, rl_outstream);
        }
        i = next;
    }
    if (text[length]) fputs(text + length, rl_outstream);
}

static void paint_menu(struct context *ctx)
{
    char text[2048];
    bool color = panel_color();
    time_t now = ctx->history ? time(NULL) : 0;
    const char *home = ctx->history ? get_string_value("HOME") : NULL;
    size_t selected = ctx->menu.count ? ctx->menu.selected + 1 : 0;
    size_t page_size = (size_t)ctx->list_rows * (size_t)ctx->cells;
    size_t first = ctx->menu.count ? ctx->menu.selected / page_size * page_size : 0;
    for (int row = 0; row < ctx->list_rows; ++row) {
        move_cursor(ctx->row + 1 + row, 1);
        fputs("\033[2K", rl_outstream);
        if (row == 0 && ctx->menu.count == 0) {
            fputs(color ? "\033[2m  no matches\033[0m" : "  no matches", rl_outstream);
        }
        for (int column = 0; column < ctx->cells; ++column) {
            size_t item = first + (size_t)(row * ctx->cells + column);
            if (item >= ctx->menu.count) break;
            if (column) move_cursor(ctx->row + 1 + row, column * ctx->cell_width + 1);
            const char *value = ctx->menu.values[ctx->menu.visible[item]];
            bool chosen = item == ctx->menu.selected;
            if (ctx->history) {
                const struct history_context_entry *entry = history_context_for(value);
                time_t when = entry ? entry->time : history_time_for(value);
                char rel[32] = "", exit_buf[24] = "", dur_buf[32] = "";
                size_t rel_len = binit_relative_time(rel, sizeof rel, now, when);
                size_t exit_len = 0;
                int exit_cols = 0;
                if (entry && entry->status != 0) {
                    int n = snprintf(exit_buf, sizeof exit_buf, "%d", entry->status);
                    if (n > 0) {
                        exit_len = (size_t)n;
                        exit_cols = 2 + n; // "✗ " + digits
                    }
                }
                size_t dur_len = entry ? binit_duration_ms(dur_buf, sizeof dur_buf, entry->duration_ms) : 0;
                int meta_cols = 0;
                if (rel_len) meta_cols += (int)rel_len;
                if (exit_len) meta_cols += (meta_cols ? 2 : 0) + exit_cols;
                if (dur_len) meta_cols += (meta_cols ? 2 : 0) + (int)dur_len;
                bool show_meta = meta_cols > 0 && ctx->columns >= 44 && ctx->cell_width >= meta_cols + 20;
                int limit = show_meta ? ctx->cell_width - 3 - meta_cols - 2 : ctx->cell_width - 3;
                int width = binit_text(text, sizeof text, value, limit);
                if (chosen) fputs(color ? "\033[36m\xe2\x96\xb8\033[0m " : "\xe2\x96\xb8 ", rl_outstream);
                else fputs("  ", rl_outstream);
                write_highlighted(text, ctx->menu.query, ctx->menu.match, chosen ? "1" : NULL, color);
                if (show_meta) {
                    int pad = ctx->cell_width - 2 - width - meta_cols;
                    if (pad < 2) pad = 2;
                    fprintf(rl_outstream, "%*s", pad, "");
                    bool need_sep = false;
                    if (rel_len) {
                        if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", rel);
                        else fputs(rel, rl_outstream);
                        need_sep = true;
                    }
                    if (exit_len) {
                        if (need_sep) fputs("  ", rl_outstream);
                        if (color) fprintf(rl_outstream, "\033[31m\xe2\x9c\x97 %s\033[0m", exit_buf);
                        else fprintf(rl_outstream, "\xe2\x9c\x97 %s", exit_buf);
                        need_sep = true;
                    }
                    if (dur_len) {
                        if (need_sep) fputs("  ", rl_outstream);
                        if (color) fprintf(rl_outstream, "\033[33m%s\033[0m", dur_buf);
                        else fputs(dur_buf, rl_outstream);
                    }
                }
            } else {
                enum file_kind kind = file_kind(ctx, ctx->menu.visible[item]);
                bool slash = kind == KIND_DIRECTORY && value[0] && value[strlen(value) - 1] != '/';
                // A long path keeps its last components, which tell the candidates apart.
                if (path_like(ctx, value)) binit_short_path(text, sizeof text, value, NULL, ctx->cell_width - 3);
                else binit_text(text, sizeof text, label(ctx, value), ctx->cell_width - 3 - slash);
                if (chosen) fputs(color ? "\033[36m\xe2\x96\xb8\033[0m " : "\xe2\x96\xb8 ", rl_outstream);
                else fputs("  ", rl_outstream);
                char style[32];
                const char *typed = kind_style(kind, label(ctx, value), style, sizeof style);
                const char *description = ctx->descriptions ? ctx->descriptions[ctx->menu.visible[item]] : NULL;
                // A name wider than the description column pushes its own description right.
                int written = description ? binit_text(text, sizeof text, label(ctx, value), ctx->cell_width / 2) : 0;
                int name_width = written > ctx->description_column ? written : ctx->description_column;
                write_highlighted(text, ctx->menu.query, ctx->menu.match, chosen ? "1;36" : typed, color);
                if (slash) fputs(color && !chosen && typed ? "\033[2m/\033[0m" : "/", rl_outstream);
                if (description) {
                    char about[1024];
                    int room = ctx->cell_width - 3 - name_width - 2;
                    if (room > 8) {
                        binit_text(about, sizeof about, description, room);
                        fprintf(rl_outstream, "%*s", name_width - written + 2, "");
                        if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", about);
                        else fputs(about, rl_outstream);
                    }
                }
            }
        }
    }
    // State line: heading/word, scope, query with caret, position, optional directory and `? keys`.
    move_cursor(ctx->row + ctx->list_rows + 1, 1);
    fputs("\033[2K", rl_outstream);
    int limit = ctx->columns - 1;
    if (ctx->delete_pending) {
        binit_text(text, sizeof text, "delete entry? y delete  esc cancel", limit);
        if (color) fprintf(rl_outstream, "\033[33m%s\033[0m", text);
        else fputs(text, rl_outstream);
    } else {
        char query[sizeof ctx->menu.query * 6] = "";
        bool queried = ctx->history ? ctx->filtering : ctx->filtering || ctx->menu.query[0];
        static const char *const scopes[] = {"all", "directory", "session"};
        static const char *const narrow_scopes[] = {"all", "cwd", "shell"};
        bool narrow = ctx->history_cycling && ctx->columns < 44;
        const char *heading = narrow ? "" : "history";
        const char *scope = ctx->history_cycling ? (narrow ? narrow_scopes : scopes)[ctx->history_scope] : "";
        int query_width = ctx->columns / 2;
        if (ctx->history_cycling) {
            int head_w = *heading ? (int)strlen(heading) + 2 : 0;
            int scope_w = *scope ? (int)strlen(scope) + 2 : 0;
            int room = ctx->columns - head_w - scope_w - 13;
            if (room < query_width) query_width = room;
        }
        int qcols = queried ? binit_text(query, sizeof query, ctx->menu.query, query_width) : 0;
        char count_buf[48];
        int count_cols = snprintf(count_buf, sizeof count_buf, "%zu/%zu", selected, ctx->menu.count);
        if (count_cols < 0) count_cols = 0;
        int col = 0;
        if (ctx->history) {
            if (*heading && col + (int)strlen(heading) <= limit) {
                if (color) fprintf(rl_outstream, "\033[1;36m%s\033[0m", heading);
                else fputs(heading, rl_outstream);
                col += (int)strlen(heading);
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
            if (*scope && col + (int)strlen(scope) <= limit) {
                if (color) fprintf(rl_outstream, "\033[36m%s\033[0m", scope);
                else fputs(scope, rl_outstream);
                col += (int)strlen(scope);
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
            if (queried && col + qcols + 1 <= limit) {
                if (qcols > 0) {
                    if (color) fprintf(rl_outstream, "\033[1m%s\033[0m", query);
                    else fputs(query, rl_outstream);
                    col += qcols;
                }
                if (color) fputs("\033[36m\xe2\x96\x8f\033[0m", rl_outstream);
                else fputs("\xe2\x96\x8f", rl_outstream);
                col += 1;
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
        } else {
            char word_buf[128] = "";
            int word_cols = *ctx->word ? binit_text(word_buf, sizeof word_buf, ctx->word, limit / 2) : 0;
            if (word_cols > 0 && col + word_cols <= limit) {
                if (color) fprintf(rl_outstream, "\033[1;36m%s\033[0m", word_buf);
                else fputs(word_buf, rl_outstream);
                col += word_cols;
            }
            if (queried) {
                if (word_cols > 0 && col + 1 <= limit) {fputc(' ', rl_outstream); col += 1;}
                if (col + 1 + qcols <= limit) {
                    /* The filter in the match colour, so it reads as the source of the highlights. */
                    if (color) fprintf(rl_outstream, "\033[2m/\033[0;1;33m%s\033[0m", query);
                    else fprintf(rl_outstream, "/%s", query);
                    col += 1 + qcols;
                }
            }
            if ((word_cols > 0 || queried) && col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
        }
        if (col + count_cols <= limit) {
            if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", count_buf);
            else fputs(count_buf, rl_outstream);
            col += count_cols;
        }
        bool help = !(ctx->filtering && ctx->menu.query[0]) && !keys_shown;
        int help_reserve = help ? 8 : 0; // "  ? keys"
        size_t choice = binit_menu_choice(&ctx->menu);
        if (ctx->history && history_context_enabled && choice) {
            const struct history_context_entry *entry = history_context_for(ctx->menu.values[choice - 1]);
            if (entry && entry->directory && *entry->directory) {
                int avail = limit - col - 2 - help_reserve;
                if (avail >= 8) {
                    char dir_buf[256];
                    int dir_cols = binit_short_path(dir_buf, sizeof dir_buf, entry->directory, home, avail);
                    if (dir_cols > 0) {
                        if (color) fprintf(rl_outstream, "  \033[2m%s\033[0m", dir_buf);
                        else fprintf(rl_outstream, "  %s", dir_buf);
                        col += 2 + dir_cols;
                    }
                }
            }
        }
        if (help && col + 8 <= limit) {
            if (color) fputs("  \033[2m? keys\033[0m", rl_outstream);
            else fputs("  ? keys", rl_outstream);
        }
    }
    if (keys_shown) {
        // The longest line that fits; shorter lines keep the keys nobody can guess.
        static const char *const history_browse[] = {"jk move  / search  enter insert  esc close", "/ search  esc close"};
        static const char *const history_search[] = {"enter insert  esc browse", "esc browse"};
        static const char *const scoped_browse[] = {"ctrl-t scope  jk move  / search  enter insert  esc close", "ctrl-t scope  / search"};
        static const char *const scoped_search[] = {"ctrl-t scope  enter insert  esc browse", "ctrl-t scope"};
        static const char *const menu_browse[] = {"tab next  hjkl move  / filter  enter insert  esc close",
                                                  "tab next  / filter  esc close", "/ filter  esc close"};
        static const char *const menu_filter[] = {"enter insert  esc close", "esc close"};
        static const char *const glob_browse[] = {"tab next  hjkl move  * all  / filter  enter insert  esc close",
                                                  "* all  / filter  esc close", "* all  esc close"};
        const char *const *tiers = ctx->history_cycling ? (ctx->filtering ? scoped_search : scoped_browse) :
                                   ctx->history ? (ctx->filtering ? history_search : history_browse) :
                                   ctx->filtering ? menu_filter : ctx->glob ? glob_browse : menu_browse;
        size_t count = tiers == menu_browse || tiers == glob_browse ? 3 : 2;
        const char *keys = tiers[count - 1];
        for (size_t i = 0; i < count; ++i)
            if (strlen(tiers[i]) <= (size_t)ctx->columns - 1) {keys = tiers[i]; break;}
        binit_text(text, sizeof text, keys, ctx->columns - 1);
        move_cursor(ctx->row + ctx->list_rows + 2, 1);
        if (color) fprintf(rl_outstream, "\033[2K\033[2m%s\033[0m", text);
        else fprintf(rl_outstream, "\033[2K%s", text);
    }
    move_cursor(ctx->row, ctx->column);
    fflush(rl_outstream);
}

static int menu_event(void)
{
    if (active) {
        int rows, columns;
        terminal_size(&rows, &columns);
        if (rows != active->rows || columns != active->columns) {
            active->resized = true;
        }
    }
    return 0;
}

static int input_key(struct context *ctx, bool timed)
{
    if (ctx->input_index < ctx->input_count) return ctx->input[ctx->input_index++];
    for (;;) {
        int key = read_timed(ctx);
        if (key != READERR || timed) return key;
        menu_event();
        if (ctx->resized || !(ctx->history ? history_enabled : enabled)) return 27;
    }
}

static int read_key(struct context *ctx)
{
    int key = input_key(ctx, false);
    ctx->sequence_length = 0;
    if (key != 27) return key;
    if (ctx->resized) return key;
    ctx->sequence[ctx->sequence_length++] = 27;
    for (size_t i = 1; i < sizeof ctx->sequence; ++i) {
        // Only the byte after Esc is ambiguous; later sequence bytes keep the normal wait.
        ctx->escape_wait = i == 1;
        int next = input_key(ctx, true);
        ctx->escape_wait = false;
        if (next < 0) {
            ctx->bare_escape = ctx->sequence_length == 1;
            return ctx->bare_escape ? 27 : KEY_REPLAY;
        }
        ctx->sequence[ctx->sequence_length++] = (char)next;
        if (i == 1 && next != '[' && next != 'O') return KEY_REPLAY;
        if (i < 2 || next < '@' || next > '~') continue;
        if (i == 2) {
            if (next == 'A') return KEY_UP;
            if (next == 'B') return KEY_DOWN;
            if (next == 'C') return KEY_RIGHT;
            if (next == 'D') return KEY_LEFT;
            if (next == 'Z') return KEY_BACKWARD;
            if (next == 'H') return KEY_HOME;
            if (next == 'F') return KEY_END;
        }
        if (i == 3 && next == '~') {
            if (ctx->sequence[2] == '1' || ctx->sequence[2] == '7') return KEY_HOME;
            if (ctx->sequence[2] == '4' || ctx->sequence[2] == '8') return KEY_END;
            if (ctx->sequence[2] == '5') return KEY_PAGE_UP;
            if (ctx->sequence[2] == '6') return KEY_PAGE_DOWN;
        }
        return KEY_REPLAY;
    }
    return KEY_REPLAY;
}

static void replay_input(struct context *ctx, const char *prefix, size_t length)
{
    size_t remaining = ctx->input_count - ctx->input_index;
    char *macro = xmalloc(length + remaining + 1);
    size_t used = 0;
    for (size_t i = 0; i < length; ++i) if (prefix[i]) macro[used++] = prefix[i];
    for (size_t i = ctx->input_index; i < ctx->input_count; ++i) {
        if (ctx->input[i] > 0 && ctx->input[i] <= 255) macro[used++] = (char)ctx->input[i];
    }
    macro[used] = '\0';
    ctx->input_index = ctx->input_count;
    if (used) rl_push_macro_input(macro);
    else free(macro);
}

static void reserve_panel(struct context *ctx)
{
    ctx->height = ctx->list_rows + 1 + keys_shown;
    int scroll = ctx->row + ctx->height - ctx->rows;
    if (scroll > 0) {
        move_cursor(ctx->rows, 1);
        for (int i = 0; i < scroll; ++i) fputc('\n', rl_outstream);
        ctx->row -= scroll;
    }
    ctx->painted = true;
}

static int picker(struct context *ctx)
{
    rl_point = rl_end;
    if (rl_redisplay_function == suggestion_redisplay) suggestion_redisplay();
    else rl_redisplay();
    terminal_size(&ctx->rows, &ctx->columns);
    if ((!ctx->menu.total && !ctx->history_cycling) || ctx->rows < 4 || ctx->columns < 20 ||
        !cursor_position(ctx, &ctx->row, &ctx->column) ||
        ctx->row > ctx->rows || ctx->column > ctx->columns) {
        if (!ctx->history) terminal_support = -1;
        return -1;
    }
    if (!ctx->history) terminal_support = 1;
    char text[2048];
    int longest = 0;
    size_t widths[61] = {0};
    for (size_t i = 0; !ctx->history && i < ctx->menu.total; ++i) {
        const char *value = ctx->menu.values[i];
        int width = binit_text(text, sizeof text, label(ctx, value), path_like(ctx, value) || ctx->descriptions ? 60 : 32) +
                    ctx->filenames;
        if (width > longest) longest = width;
        ++widths[width < 60 ? width : 60];
    }
    // Descriptions line up after the name width that nine in ten candidates fit.
    int typical = 0;
    for (size_t seen = 0; typical < 60 && (seen += widths[typical]) * 10u < ctx->menu.total * 9u;) ++typical;
    int cell = ctx->history || ctx->descriptions ? ctx->columns - 2 : longest + 3;
    if (cell < 12) cell = 12;
    ctx->cells = (ctx->columns - 2) / cell;
    if (ctx->cells < 1) ctx->cells = 1;
    if (ctx->cells > 4) ctx->cells = 4;
    if (!ctx->history && (size_t)ctx->cells > ctx->menu.total) ctx->cells = (int)ctx->menu.total;
    if (ctx->cells < 1) return -1;
    ctx->cell_width = (ctx->columns - 2) / ctx->cells < cell ? (ctx->columns - 2) / ctx->cells : cell;
    ctx->description_column = typical < ctx->cell_width / 3 ? typical : ctx->cell_width / 3;
    int rows = ctx->history_cycling ? 5 : (int)((ctx->menu.total + (size_t)ctx->cells - 1) / (size_t)ctx->cells);
    if (rows > (ctx->history ? 5 : ctx->descriptions ? 8 : 6)) rows = ctx->history ? 5 : ctx->descriptions ? 8 : 6;
    if (rows > ctx->rows / 3) rows = ctx->rows / 3;
    if (rows < 1) rows = 1;
    ctx->list_rows = rows;
    reserve_panel(ctx);
    int choice = 0;
    while (ctx->history ? history_enabled : enabled) {
        paint_menu(ctx);
        int key = read_key(ctx);
        if (ctx->resized) break;
        if (ctx->delete_pending) {
            ctx->delete_pending = false;
            if (key == 'y') {
                delete_history_line(ctx);
                break;
            }
            if (key < 0 || key == 3 || key == 7) break;
            continue;
        }
        if (key == '\r' || key == '\n') {
            choice = (int)binit_menu_choice(&ctx->menu);
            if (choice) break;
            continue;
        }
        if (key == 27 && ctx->history && ctx->filtering) {ctx->filtering = false; continue;}
        if (key == 27 || key == 7 || key == 4 || key < 0) break;
        if (key == 3) {raise(SIGINT); rl_check_signals(); if (rl_signal_event_hook) (*rl_signal_event_hook)(); break;}
        if (key == KEY_REPLAY) {replay_input(ctx, ctx->sequence, ctx->sequence_length); break;}
        if (key == '\t' || key == 14) binit_menu_move(&ctx->menu, 1);
        else if (key == KEY_BACKWARD || key == 16) binit_menu_move(&ctx->menu, -1);
        else if (key == KEY_UP || (!ctx->filtering && key == 'k')) binit_menu_grid_move(&ctx->menu, 0, -1, (size_t)ctx->cells);
        else if (key == KEY_DOWN || (!ctx->filtering && key == 'j')) binit_menu_grid_move(&ctx->menu, 0, 1, (size_t)ctx->cells);
        else if (key == KEY_LEFT || (!ctx->filtering && key == 'h')) binit_menu_grid_move(&ctx->menu, -1, 0, (size_t)ctx->cells);
        else if (key == KEY_RIGHT || (!ctx->filtering && key == 'l')) binit_menu_grid_move(&ctx->menu, 1, 0, (size_t)ctx->cells);
        else if (key == KEY_HOME) ctx->menu.selected = 0;
        else if (key == KEY_END && ctx->menu.count) ctx->menu.selected = ctx->menu.count - 1;
        else if (key == KEY_PAGE_UP) binit_menu_move(&ctx->menu, -(ptrdiff_t)ctx->list_rows * ctx->cells);
        else if (key == KEY_PAGE_DOWN) binit_menu_move(&ctx->menu, (ptrdiff_t)ctx->list_rows * ctx->cells);
        else if (key == '?' && !(ctx->filtering && ctx->menu.query[0])) {
            // While a query is typed, `?` is text to match; otherwise it shows or hides the keys.
            clear_panel(ctx);
            keys_shown = !keys_shown;
            reserve_panel(ctx);
        } else if (key == 20 && ctx->history_cycling) {
            ctx->history_scope = (ctx->history_scope + 1) % (HISTORY_SESSION + 1);
            refresh_history_results(ctx, true);
        } else if (!ctx->filtering && key == '/') ctx->filtering = true;
        else if (ctx->glob && !ctx->filtering && key == '*') {
            ctx->insert_all = true;
            break;
        }
        else if (ctx->history && history_delete_enabled && !ctx->filtering && key == 'x' && ctx->menu.count)
            select_history_delete(ctx);
        else if (ctx->filtering && (key == 127 || key == 8)) {
            binit_menu_backspace(&ctx->menu);
            refresh_history_results(ctx, false);
        } else if (ctx->filtering && key == 21) {
            binit_menu_clear(&ctx->menu);
            refresh_history_results(ctx, false);
        } else if (key >= 32 && key <= 255 && key != 127 && (ctx->filtering || !ctx->history)) {
            ctx->filtering = true;
            if (binit_menu_append(&ctx->menu, (unsigned char)key)) refresh_history_results(ctx, false);
        } else if (ctx->history && key >= 32 && key <= 255 && key != 127) {
            continue;
        } else {
            char byte = (char)key;
            replay_input(ctx, &byte, 1);
            break;
        }
    }
    rl_event_hook = ctx->event;
    if (ctx->resized) {
        int row, column;
        if (cursor_position(ctx, &row, &column)) {
            terminal_size(&ctx->rows, &ctx->columns);
            if (row < ctx->rows) {move_cursor(row + 1, 1); fputs("\033[J", rl_outstream);}
            ctx->row = row;
            ctx->column = column;
            ctx->painted = false;
        }
    }
    clear_panel(ctx);
    replay_input(ctx, "", 0);
    return choice;
}

static struct history_context_entry *history_context_slot(int offset)
{
    return &history_context[((unsigned int)history_base + (unsigned int)offset) % 1000u];
}

static const struct history_context_entry *history_context_at(HIST_ENTRY *current, int offset)
{
    const struct history_context_entry *entry = history_context_slot(offset);
    return history_context_enabled && entry->entry == current && entry->line &&
        entry->time == history_get_time(current) && !strcmp(entry->line, current->line) ? entry : NULL;
}

static const struct history_context_entry *history_context_for(const char *line)
{
    HIST_ENTRY **entries = history_list();
    if (history_context_enabled && entries)
        for (int j = history_length - 1, lower = history_length > 1000 ? history_length - 1000 : 0; j >= lower; --j)
            if (entries[j]->line == line) return history_context_at(entries[j], j);
    return NULL;
}

static time_t history_time_for(const char *line)
{
    HIST_ENTRY **entries = history_list();
    if (!entries) return 0;
    int lower = history_length > 1000 ? history_length - 1000 : 0;
    for (int j = history_length - 1; j >= lower; --j)
        if (entries[j]->line == line) return history_get_time(entries[j]);
    return 0;
}

extern int bash_delete_histent(int);

static void select_history_delete(struct context *ctx)
{
    size_t choice = binit_menu_choice(&ctx->menu);
    HIST_ENTRY **entries = history_list();
    if (!choice || !entries) return;
    const char *line = ctx->menu.values[choice - 1];
    for (int i = history_length - 1; i >= 0; --i) {
        if (entries[i]->line != line) continue;
        free(ctx->delete_text);
        ctx->delete_text = strdup(line);
        ctx->delete_entry = entries[i];
        ctx->delete_time = history_get_time(entries[i]);
        ctx->delete_pending = ctx->delete_text != NULL;
        return;
    }
}

static void delete_history_line(const struct context *ctx)
{
    HIST_ENTRY **entries = history_list();
    if (!entries) return;
    for (int i = history_length - 1; i >= 0; --i)
        if (entries[i] == ctx->delete_entry && history_get_time(entries[i]) == ctx->delete_time &&
            strcmp(entries[i]->line, ctx->delete_text) == 0) {
            if (bash_delete_histent(i) && history_context_enabled) {
                /* An older deletion shifts the entire ring. Carry the newest slot
                   around the wrap before discarding any context at the deletion. */
                struct history_context_entry carry = {0};
                int first = history_length - 1000 > i ? history_length - 1000 : i;
                for (int j = history_length; j >= first; --j) {
                    struct history_context_entry *slot = history_context_slot(j);
                    struct history_context_entry saved = *slot;
                    *slot = carry;
                    carry = saved;
                }
                free(carry.line);
                free(carry.directory);
            }
            return;
        }
}

static void clear_history_context(void)
{
    for (size_t i = 0; i < sizeof history_context / sizeof *history_context; ++i) {
        free(history_context[i].line);
        free(history_context[i].directory);
        history_context[i] = (struct history_context_entry){0};
    }
    free(history_last_directory);
    history_last_directory = NULL;
    history_last_entry = NULL;
}

static void history_record(const char *status, const char *cwd, long duration_ms)
{
    if (!history_context_enabled || strlen(cwd) > 4096) return;
    HIST_ENTRY **entries = history_list();
    HIST_ENTRY *current = entries && history_length > 0 ? entries[history_length - 1] : NULL;
    if (history_last_directory && current && current != history_last_entry && current->line &&
        strnlen(current->line, 4097) <= 4096) {
        struct history_context_entry *entry = history_context_slot(history_length - 1);
        free(entry->line);
        free(entry->directory);
        *entry = (struct history_context_entry){current, strdup(current->line), strdup(history_last_directory),
                                               history_get_time(current), atoi(status), duration_ms};
        if (!entry->directory) {free(entry->line); entry->line = NULL;}
    }
    history_last_entry = current;
    if (!history_last_directory || strcmp(history_last_directory, cwd) != 0) {
        free(history_last_directory);
        history_last_directory = strdup(cwd);
    }
}

static void record_prompt_history(void)
{
    long duration_ms = 0;
    if (history_command_started > 0) {
        long now = milliseconds();
        if (now > history_command_started) duration_ms = now - history_command_started;
        history_command_started = 0;
    }
    if (!history_input_enabled) return;
    const char *cwd = get_string_value("PWD");
    const char *status = get_string_value("BINIT_LAST_STATUS");
    if (cwd && status && *status && strlen(status) <= 3 && strspn(status, "0123456789") == strlen(status))
        history_record(status, cwd, duration_ms);
}

static void history_input_hook_update(bool enable)
{
    history_input_enabled = enable;
    if (enable) install_pre_input_hook();
    else remove_unused_pre_input_hook();
}

static bool parse_history_scope(const char *name, enum history_scope *scope)
{
    if (!name || strcmp(name, "all") == 0) *scope = HISTORY_ALL;
    else if (strcmp(name, "directory") == 0) *scope = HISTORY_DIRECTORY;
    else if (strcmp(name, "session") == 0) *scope = HISTORY_SESSION;
    else return false;
    return true;
}

static bool history_options(void)
{
    const char *method = get_string_value("BINIT_HISTORY_MATCH");
    const char *context = get_string_value("BINIT_HISTORY_CONTEXT");
    const char *delete = get_string_value("BINIT_HISTORY_DELETE");
    enum binit_match match = BINIT_LITERAL;
    enum history_scope scope;
    if (method && strcmp(method, "literal") != 0) {
        if (strcmp(method, "words") == 0) match = BINIT_WORDS;
        else if (strcmp(method, "fuzzy") == 0) match = BINIT_FUZZY;
        else {builtin_error("BINIT_HISTORY_MATCH must be literal, words or fuzzy"); return false;}
    }
    if (!parse_history_scope(get_string_value("BINIT_HISTORY_SCOPE"), &scope)) {
        builtin_error("BINIT_HISTORY_SCOPE must be all, directory or session");
        return false;
    }
    if (scope != HISTORY_ALL && (!context || strcmp(context, "1") != 0)) {
        builtin_error("history scope requires BINIT_HISTORY_CONTEXT=1");
        return false;
    }
    history_method = match;
    history_scope = scope;
    history_context_enabled = context && strcmp(context, "1") == 0;
    history_delete_enabled = delete && strcmp(delete, "1") == 0;
    return true;
}

#define HISTORY_RESULTS 1000

static size_t history_collect(const char **items, size_t limit, const char *query,
                              enum history_scope scope, bool picker_search)
{
    HIST_ENTRY **entries = history_list();
    if (!entries) return 0;
    bool full_search = picker_search && scope == HISTORY_ALL;
    int lower = !full_search && history_length > HISTORY_RESULTS ? history_length - HISTORY_RESULTS : 0;
    /* At most 1,000 distinct results (five during live redisplay). Index plus
       one leaves zero available for an empty bucket. */
    uint16_t slots[2048];
    size_t mask = limit <= 5 ? 15 : 2047;
    memset(slots, 0, (mask + 1) * sizeof *slots);
    size_t count = 0;
    const char *cwd = scope == HISTORY_DIRECTORY ? get_string_value("PWD") : NULL;
    for (int i = history_length - 1; i >= lower && count < limit; --i) {
        const char *line = entries[i]->line;
        if (!line || !*line) continue;
        size_t length = strnlen(line, 4097);
        if (length > 4096) continue;
        if (!picker_search && history_method == BINIT_LITERAL ? !strcasestr(line, query) :
            !binit_query_matches(line, query, history_method)) continue;
        if (binit_cells(line, length) < 0) continue;
        if (scope != HISTORY_ALL) {
            const struct history_context_entry *entry = history_context_at(entries[i], i);
            if (!entry || (scope == HISTORY_DIRECTORY && (!cwd || strcmp(entry->directory, cwd) != 0))) continue;
        }
        uint64_t hash = UINT64_C(14695981039346656037);
        for (size_t j = 0; j < length; ++j) hash = (hash ^ (unsigned char)line[j]) * UINT64_C(1099511628211);
        size_t slot = hash & mask;
        while (slots[slot] && strcmp(items[slots[slot] - 1], line) != 0)
            slot = (slot + 1) & mask;
        if (!slots[slot]) {
            items[count++] = line;
            slots[slot] = (uint16_t)count;
        }
    }
    return count;
}

static void refresh_history_results(struct context *ctx, bool scope_changed)
{
    if (!ctx->history_items) return;
    struct binit_menu *menu = &ctx->menu;
    /* Filtering a complete result set can only narrow it while this query
       prefix remains. A broader query may need entries outside that set. */
    if (!scope_changed && !ctx->history_truncated &&
        strncmp(menu->query, ctx->history_basis, strlen(ctx->history_basis)) == 0) return;
    size_t choice = binit_menu_choice(menu);
    const char *selected = choice ? menu->values[choice - 1] : NULL;
    bool full_search = ctx->history_scope == HISTORY_ALL;
    size_t count = history_collect(ctx->history_items, HISTORY_RESULTS, menu->query, ctx->history_scope, true);
    memcpy(ctx->history_basis, menu->query, sizeof ctx->history_basis);
    ctx->history_truncated = full_search && count == HISTORY_RESULTS && history_length > HISTORY_RESULTS;
    menu->total = menu->count = count;
    menu->selected = 0;
    for (size_t i = 0; i < count; ++i) {
        menu->visible[i] = i;
        if (ctx->history_items[i] == selected) menu->selected = i;
    }
}

static int history_action(WORD_LIST *args)
{
    if (!args || !args->next || !args->next->next) return EX_USAGE;
    const char *action = args->word->word;
    const char *first = args->next->word->word;
    const char *second = args->next->next->word->word;
    if (args->next->next->next) return EX_USAGE;
    if (strcmp(action, "record") == 0) {
        if (strlen(first) > 3 || !*first || strspn(first, "0123456789") != strlen(first) || atoi(first) > 255)
            return EX_USAGE;
        history_record(first, second, 0);
        return EXECUTION_SUCCESS;
    }
    enum history_scope scope;
    if (strcmp(action, "list") != 0 || !parse_history_scope(second, &scope) || strlen(first) >= BINIT_QUERY_SIZE)
        return EX_USAGE;
    const char *items[HISTORY_RESULTS];
    size_t count = history_collect(items, HISTORY_RESULTS, first, scope, scope == HISTORY_ALL);
    for (size_t i = 0; i < count; ++i) {
        const struct history_context_entry *entry = history_context_for(items[i]);
        if (history_context_enabled) {
            if (entry) {
                char path[4097];
                binit_text(path, sizeof path, entry->directory, 4096);
                printf("%jd\t%d\t%s\t", (intmax_t)entry->time, entry->status, path);
            } else {
                fputs("-\t-\t-\t", stdout);
            }
        }
        puts(items[i]);
    }
    return count ? EXECUTION_SUCCESS : EXECUTION_FAILURE;
}

/* Erases the panel and the suggestion below and after the input, leaving the cursor where it was. */
static void history_clear(void)
{
    if (!history_painted || !rl_outstream) return;
    struct binit_layout layout;
    int rows, columns;
    if (!RL_ISSTATE(RL_STATE_DONE) && current_layout(&layout, &rows, &columns)) {
        int row = layout.cursor.row;
        move_to(&row, layout.end.row, layout.end.column);
        fputs("\033[J", rl_outstream);
        move_to(&row, layout.cursor.row, layout.cursor.column);
        fflush(rl_outstream);
        suggestion_visible = false;
    }
    history_painted = false;
}

/* Number of history rows to show below the input; 0 leaves Tab to completion. */
static size_t history_panel(const char **items, const struct binit_layout *layout, int rows, int columns, bool searching)
{
    history_matches = 0;
    // A continuation line is colored with the lines before it, but history holds whole commands.
    if (!history_enabled || !history_live || active || searching || get_current_prompt_level() != 1 || !rl_instream ||
        !isatty(fileno(rl_outstream)) || !isatty(fileno(rl_instream)) || rl_executing_macro) return 0;
    bool can_focus = false;
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = history_tabs[i].map;
        if (history_tabs[i].owned && map == rl_get_keymap() && map['\t'].type == ISFUNC && map['\t'].function == history_tab)
            can_focus = true;
    }
    if (!can_focus) return 0;
    if (strcmp(history_line, rl_line_buffer) != 0) {
        memcpy(history_line, rl_line_buffer, (size_t)rl_end + 1);
        history_dismissed = false;
    }
    if (!rl_end || history_dismissed || rows < 5 || columns < 20) return 0;
    size_t count = history_collect(items, 5, rl_line_buffer, history_scope, false);
    if (layout->end.row + 2 + (int)count > rows) return 0;
    history_matches = count;
    return count;
}

/* Draws below the input; \r\n scrolls the screen when the input is on the bottom row. */
static void history_draw(const char **items, size_t count, int columns, int *row)
{
    char text[4097];
    bool color = panel_color();
    binit_text(text, sizeof text, "history", columns - 1);
    if (color) fprintf(rl_outstream, "\r\n\033[2K\033[1;36m%s\033[0m", text);
    else fprintf(rl_outstream, "\r\n\033[2K%s", text);
    for (size_t i = 0; i < count; ++i) {
        binit_text(text, sizeof text, items[i], columns - 3);
        fputs("\r\n\033[2K  ", rl_outstream);
        write_highlighted(text, rl_line_buffer, history_method, NULL, color);
    }
    if (history_painted) fputs("\033[J", rl_outstream);
    *row += (int)count + 1;
    history_painted = true;
}

static int history_pick(bool search)
{
    if (!history_enabled || !interactive_shell || executing_builtin || running_trap || parse_and_execute_level ||
        get_current_prompt_level() != 1 || active || !rl_line_buffer || rl_end > 4096) return 0;
    const char *items[HISTORY_RESULTS];
    bool full_search = search && history_scope == HISTORY_ALL;
    bool history_cycling = search && history_context_enabled;
    size_t count = history_collect(items, HISTORY_RESULTS, search ? "" : rl_line_buffer, history_scope, search);
    if (!count && !history_cycling) return 0;
    history_clear();
    struct context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return 0;
    ctx->line = strdup(rl_line_buffer);
    if (!ctx->line || binit_menu_init(&ctx->menu, items, count) != 0) {free(ctx->line); free(ctx); return 0;}
    ctx->point = rl_point;
    ctx->mark = rl_mark;
    ctx->display = rl_completion_display_matches_hook;
    ctx->last = rl_last_func;
    ctx->event = rl_event_hook;
    ctx->query_items = rl_completion_query_items;
    ctx->show_all = option("show-all-if-ambiguous");
    ctx->prefix_first = option("menu-complete-display-prefix");
    ctx->history = true;
    ctx->history_scope = history_scope;
    ctx->history_cycling = history_cycling;
    ctx->history_truncated = full_search && count == HISTORY_RESULTS && history_length > HISTORY_RESULTS;
    if (history_cycling && count < HISTORY_RESULTS) {
        size_t *visible = realloc(ctx->menu.visible, HISTORY_RESULTS * sizeof *visible);
        if (!visible) {binit_menu_free(&ctx->menu); free(ctx->line); free(ctx); return 0;}
        ctx->menu.visible = visible;
    }
    if (history_cycling || ctx->history_truncated) {
        ctx->history_items = items;
    }
    ctx->menu.match = history_method;
    ctx->filtering = search;
    active = ctx;
    begin_unwind_frame("binit-history");
    add_unwind_protect(completion_cleanup, ctx);
    int selected = picker(ctx);
    if (selected < 0) replay_input(ctx, NULL, 0);
    rl_point = ctx->point;
    rl_mark = ctx->mark;
    if (selected > 0 && (size_t)selected <= ctx->menu.total) {
        rl_replace_line(items[(size_t)selected - 1], 0);
        rl_point = rl_end;
    }
    history_dismissed = true;
    snprintf(history_line, sizeof history_line, "%s", rl_line_buffer);
    run_unwind_frame("binit-history");
    rl_redisplay();
    return selected < 0 ? 0 : 1;
}

static int delegate_binding(struct binding *owned, size_t count, int n, int key, rl_command_func_t *fallback)
{
    for (size_t i = 0; i < count; ++i)
        if (owned[i].owned && owned[i].map == rl_get_keymap() && owned[i].previous)
            return owned[i].previous(n, key);
    return fallback(n, key);
}

static int history_tab(int n, int key)
{
    if (!history_dismissed && history_matches && history_pick(false)) return 0;
    return delegate_binding(history_tabs, 2, n, key, rl_complete);
}

static int binit_history_search(int n, int key)
{
    if (history_pick(true)) return 0;
    return delegate_binding(history_searches, 2, n, key, rl_reverse_search_history);
}

/* Runs after Readline has left the input: with RL_STATE_DONE the cursor is at column 0 of the row below
   the last input row (on the blank wrap row itself when the input ends at the right margin); after ^C
   it is on the last input row, where the ghost starts. */
static void record_entered_line(void)
{
    if (!interactive_shell || executing_builtin || running_trap || parse_and_execute_level || !rl_line_buffer) return;
    if (get_current_prompt_level() == 1) {
        entered_length = 0;
        entered_known = true;
    }
    size_t length = rl_end > 0 ? (size_t)rl_end : 0;
    if (!entered_known || length + 1u > sizeof entered_lines - entered_length) {
        entered_known = false;
        return;
    }
    memcpy(entered_lines + entered_length, rl_line_buffer, length);
    entered_length += length;
    entered_lines[entered_length++] = '\n';
}

/* PS1 lines get the overlays; a PS2 line only when the lines before it are known. */
static bool overlay_prompt(void)
{
    int level = get_current_prompt_level();
    return level == 1 || (level == 2 && entered_known && entered_length > 0);
}

/* What the editor showed for the last two lines that were accepted or interrupted. binit report prints
   the one before its own command line, so a line that looked wrong can be described after Ctrl-C. */
/* Bash's trap strings, indexed by signal; the DEBUG trap follows the signals. Bash clears it inside
   a function, so the shell side of binit editor report cannot read it. */
extern char *trap_list[];

struct line_snapshot {
    bool taken, interrupted;
    char line[4097], prompt[1024], ghost[1025], debug_trap[512];
    size_t end, point;
    int level, rows, columns;
    const char *keymap, *layout, *ghost_problem;
    bool colored;
    uint8_t colors[4096];
};
static struct line_snapshot line_snapshots[2];
static size_t line_snapshot_latest;

static void take_line_snapshot(bool interrupted)
{
    if (!line_snapshot_due || !rl_line_buffer || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level) return;
    line_snapshot_due = false;
    line_snapshot_latest ^= 1u;
    struct line_snapshot *snapshot = &line_snapshots[line_snapshot_latest];
    size_t end = rl_end > 0 ? (size_t)rl_end : 0;
    if (end >= sizeof snapshot->line) end = sizeof snapshot->line - 1;
    snapshot->taken = true;
    snapshot->interrupted = interrupted;
    memcpy(snapshot->line, rl_line_buffer, end);
    snapshot->line[end] = '\0';
    snapshot->end = end;
    snapshot->point = rl_point > 0 ? (size_t)rl_point : 0;
    snprintf(snapshot->prompt, sizeof snapshot->prompt, "%s", rl_display_prompt ? rl_display_prompt : "");
    snapshot->level = get_current_prompt_level();
    const char *debug = trap_list[NSIG];
    // Bash keeps SIG_DFL and SIG_IGN, not strings, for a default or ignored trap.
    snprintf(snapshot->debug_trap, sizeof snapshot->debug_trap, "%s",
             (uintptr_t)debug <= 1u ? (debug ? "ignored" : "none") : debug);
    rl_get_screen_size(&snapshot->rows, &snapshot->columns);
    Keymap map = rl_get_keymap();
    snapshot->keymap = rl_editing_mode == 1 ? "emacs" : map == vi_movement_keymap ? "vi-command" : "vi-insert";
    struct binit_layout layout;
    int rows, columns;
    snapshot->layout = current_layout(&layout, &rows, &columns) ? "" : layout_problem;
    const char *suffix = history_suggestion();
    snprintf(snapshot->ghost, sizeof snapshot->ghost, "%s", suffix ? suffix : "");
    snapshot->ghost_problem = suffix ? suggestion_visible ? "" : "found-but-not-drawn" : suggestion_problem();
    snapshot->colored = colors_painted && painted_length == end;
    if (snapshot->colored) memcpy(snapshot->colors, painted_colors, end);
}

static void history_deprep(void)
{
    if (history_deprep_running) {
        if (history_base_deprep && history_base_deprep != history_deprep) history_base_deprep();
        return;
    }
    history_deprep_running = true;
    release_job_notices();
#ifdef BINIT_HIGHLIGHT
    local_unmatched[0] = '\0';
#endif
    shared_history.due = true;
    if (rl_outstream) {
        take_line_snapshot(RL_ISSTATE(RL_STATE_SIGHANDLER) != 0);
        if (RL_ISSTATE(RL_STATE_SIGHANDLER)) {
            // After ^C the column is unknown, so the one place that saves and restores the cursor is here.
            if (suggestion_visible) fputs("\033[J", rl_outstream);
            else if (history_painted) fputs("\0337\r\n\033[J\0338", rl_outstream);
        } else if (RL_ISSTATE(RL_STATE_DONE)) {
            record_entered_line();
            if (history_context_enabled) history_command_started = milliseconds();
            if (suggestion_visible && !ghost_on_blank_row) fprintf(rl_outstream, "\033[A\033[%dG\033[K\033[B\r", ghost_column + 1);
            if (history_painted || (suggestion_visible && ghost_on_blank_row)) fputs("\033[J", rl_outstream);
        }
        fflush(rl_outstream);
    }
    colors_painted = suggestion_visible = history_painted = false;
    history_dismissed = false;
    history_line[0] = '\0';
    suggestion_preview_line[0] = suggestion_preview_value[0] = '\0';
    poll_running = false;
    if (history_previous_deprep && history_previous_deprep != history_deprep) history_previous_deprep();
    history_deprep_running = false;
    if (wait_edit_armed) finish_wait_edit();
}

static void deprep_install(void)
{
    if (history_deprep_active) return;
    if (!history_deprep_detached) history_base_deprep = rl_deprep_term_function;
    // A foreign hook that unwound itself can leave this hook installed while it was detached.
    history_previous_deprep = rl_deprep_term_function == history_deprep ? history_base_deprep : rl_deprep_term_function;
    rl_deprep_term_function = history_deprep;
    history_deprep_detached = false;
    history_deprep_active = true;
}

static void deprep_release(void)
{
    if (!history_deprep_active || suggestions_enabled || history_enabled || highlighting_enabled || wait_edit_armed) return;
    if (rl_deprep_term_function == history_deprep) {
        rl_deprep_term_function = history_previous_deprep;
        history_previous_deprep = NULL;
        history_deprep_detached = false;
    } else {
        history_deprep_detached = true;
    }
    history_deprep_active = false;
}

static void history_bind(struct binding *binding, Keymap map, int key, rl_command_func_t *current, rl_command_func_t *replacement)
{
    *binding = (struct binding){map, current, true};
    rl_bind_key_in_map(key, replacement, map);
}

static void history_unbind(struct binding *binding, int key, rl_command_func_t *replacement)
{
    if (binding->owned && binding->map[key].type == ISFUNC && binding->map[key].function == replacement)
        rl_bind_key_in_map(key, binding->previous, binding->map);
    binding->owned = false;
}

static void disable_history(void);

static int enable_history(bool live)
{
    if (history_enabled && history_live == live) return EXECUTION_SUCCESS;
    if (history_enabled) disable_history();
    if (!suggestions_enabled) {
        if (enable_suggestions() != EXECUTION_SUCCESS) return EXECUTION_FAILURE;
        history_owns_suggestions = true;
    }
    const char *names[] = {"emacs-standard", "vi-insert"};
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        if (!map) continue;
        rl_command_func_t *tab = map['\t'].function;
        if (live && map['\t'].type == ISFUNC && (tab == native_complete || tab == rl_complete || tab == rl_menu_complete || tab == rl_backward_menu_complete))
            history_bind(&history_tabs[i], map, '\t', tab, history_tab);
        if (map[18].type == ISFUNC && map[18].function == rl_reverse_search_history)
            history_bind(&history_searches[i], map, 18, map[18].function, binit_history_search);
    }
    history_enabled = true;
    history_live = live;
    return EXECUTION_SUCCESS;
}

static void disable_history(void)
{
    history_input_hook_update(false);
    history_clear();
    history_enabled = false;
    history_live = false;
    history_matches = 0;
    history_line[0] = '\0';
    for (size_t i = 0; i < 2; ++i) {
        history_unbind(&history_tabs[i], '\t', history_tab);
        history_unbind(&history_searches[i], 18, binit_history_search);
    }
    if (history_owns_suggestions) {history_owns_suggestions = false; disable_suggestions();}
    else if (!suggestions_enabled && !highlighting_enabled) remove_editor_display();
    deprep_release();
}

/* Kitty and several other terminals send Ctrl-H for Ctrl-Backspace. Binit takes Ctrl-H while it still deletes
   one character and the terminal's erase key is known to be another byte, so Backspace keeps its meaning.
   Readline's vi insert mode inserts Ctrl-L as text; Binit makes it clear the screen, as in Emacs mode, while
   it still has that default. */
static int enable_keys(void)
{
    if (keys_enabled) return EXECUTION_SUCCESS;
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    struct termios settings;
    bool erase_known_other = rl_instream && tcgetattr(fileno(rl_instream), &settings) == 0 && settings.c_cc[VERASE] != '\b';
    const char *names[] = {"emacs-standard", "vi-insert"};
    for (size_t i = 0; i < 2 && erase_known_other; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        if (map && map['\b'].type == ISFUNC && map['\b'].function == rl_rubout)
            history_bind(&word_keys[i], map, '\b', rl_rubout, rl_backward_kill_word);
    }
    Keymap insert = rl_get_keymap_by_name("vi-insert");
    if (insert && insert[CTRL('L')].type == ISFUNC && insert[CTRL('L')].function == rl_insert)
        history_bind(&clear_key, insert, CTRL('L'), rl_insert, rl_clear_screen);
    keys_enabled = true;
    return EXECUTION_SUCCESS;
}

static void disable_keys(void)
{
    for (size_t i = 0; i < 2; ++i) history_unbind(&word_keys[i], '\b', rl_backward_kill_word);
    history_unbind(&clear_key, CTRL('L'), rl_clear_screen);
    keys_enabled = false;
}

/* Replaces the command name that ends at `end` with its abbreviation, as fish does: `gco` becomes
   `git checkout`. Only an unquoted word in command position expands, and one undo restores it. */
static bool expand_abbreviation(int end)
{
    const char *line = rl_line_buffer;
    // Only the first line of a command at the top-level prompt: a continuation, a here-document
    // body or `read -e` input is text, not a command.
    if (!line || end < 1 || end > rl_end || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1) return false;
    int begin = end;
    while (begin > 0 && !strchr(" \t\n;|&()<>'\"`$\\{}=", line[begin - 1])) --begin;
    if (begin == end || end - begin > 64) return false;
    int before = begin;
    while (before > 0 && (line[before - 1] == ' ' || line[before - 1] == '\t')) --before;
    if (before > 0) {
        char separator = line[before - 1], previous = before > 1 ? line[before - 2] : '\0';
        int escapes = 0;
        while (before - 2 - escapes >= 0 && line[before - 2 - escapes] == '\\') ++escapes;
        // Not after `>&` or `<&`, which take a descriptor or file, nor inside `((` arithmetic.
        if (!strchr(";|&(\n", separator) || escapes % 2 || (separator == '&' && strchr("<>", previous)) ||
            (separator == '(' && previous == '('))
            return false;
    }
    bool single = false, twin = false;
    for (int i = 0; i < begin; ++i) {
        if (line[i] == '\\' && !single) ++i;
        else if (line[i] == '\'' && !twin) single = !single;
        else if (line[i] == '"' && !single) twin = !twin;
    }
    if (single || twin) return false;
    char word[65];
    memcpy(word, line + begin, (size_t)(end - begin));
    word[end - begin] = '\0';
    const char *value = abbreviation_value(word);
    if (!value) return false;
    rl_begin_undo_group();
    rl_delete_text(begin, end);
    rl_point = begin;
    rl_insert_text(value);
    rl_end_undo_group();
    return true;
}

/* Space expands the word it ends; a numeric argument inserts spaces as usual. */
static int abbreviation_space(int count, int key)
{
    if (count == 1 && !rl_explicit_arg && (!rl_line_buffer[rl_point] || strchr(" \t;|&)", rl_line_buffer[rl_point])))
        expand_abbreviation(rl_point);
    return rl_insert(count, key);
}

/* Enter expands the last word when it is a command name, so `gst` runs and is saved as `git status`. */
static int abbreviation_accept(int count, int key)
{
    if (expand_abbreviation(rl_end)) rl_redisplay();
    return rl_newline(count, key);
}

static int enable_abbreviations(void)
{
    if (abbreviations_enabled) return EXECUTION_SUCCESS;
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    static const char *const names[] = {"emacs-standard", "vi-insert", "vi-command"};
    static const int keys[] = {' ', '\r', '\n'};
    size_t taken = 0;
    for (size_t i = 0; i < 3; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        for (size_t j = 0; map && j < 3; ++j) {
            // vi-command keeps Space as a motion; a key bound to anything else stays as it is.
            rl_command_func_t *original = keys[j] == ' ' ? rl_insert : rl_newline;
            if ((i == 2 && keys[j] == ' ') || map[keys[j]].type != ISFUNC || map[keys[j]].function != original) continue;
            history_bind(&abbreviation_keys[i][j], map, keys[j], original,
                         keys[j] == ' ' ? abbreviation_space : abbreviation_accept);
            ++taken;
        }
    }
    if (!taken) {
        builtin_error("abbreviations: the space and return keys have custom bindings");
        return EXECUTION_FAILURE;
    }
    abbreviations_enabled = true;
    return EXECUTION_SUCCESS;
}

static void disable_abbreviations(void)
{
    static const int keys[] = {' ', '\r', '\n'};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j)
            history_unbind(&abbreviation_keys[i][j], keys[j], keys[j] == ' ' ? abbreviation_space : abbreviation_accept);
    abbreviations_enabled = false;
}

/* Whether the character at `index` ends a word for completion. A quoted or escaped separator belongs
   to the word, as Bash reads `my\ dir/a.txt` as one word. */
static bool word_break(char *line, int index)
{
    const char *breaks = rl_completer_word_break_characters ? rl_completer_word_break_characters : " \t\n";
    return line[index] && strchr(breaks, line[index]) && !(rl_char_is_quoted_p && rl_char_is_quoted_p(line, index));
}

static int word_start(char *line, int point)
{
    while (point > 0 && !word_break(line, point - 1)) --point;
    return point;
}

static int word_end(char *line, int point)
{
    while (line[point] && !word_break(line, point)) ++point;
    return point;
}

static void capture(char **matches, int count, int width)
{
    (void)width;
    if (active && count > 1 && count <= BINIT_MENU_LIMIT) {
        active->captured = binit_menu_init(&active->menu, (const char *const *)(matches + 1), (size_t)count) == 0;
        active->filenames = rl_filename_completion_desired != 0;
        // The word as typed names what is being completed; Readline's common prefix can be longer.
        // Readline has already inserted the common prefix, so read the line saved before completion.
        int start = word_start(active->line, active->point);
        char typed[sizeof active->word];
        snprintf(typed, sizeof typed, "%.*s", active->point - start, active->line + start);
        snprintf(active->word, sizeof active->word, "%s", label(active, typed));
        for (size_t end = strlen(active->word); end && active->word[end - 1] == ' '; --end) active->word[end - 1] = 0;
        active->oversized = !active->captured;
    } else if (active && count > BINIT_MENU_LIMIT) {
        active->oversized = true;
    }
}

static void completion_cleanup(void *data)
{
    struct context *ctx = data;
    if (ctx->transient_input) {
        rl_getc_function = ctx->input_getc;
        rl_event_hook = ctx->input_event;
    }
    clear_panel(ctx);
    rl_completion_display_matches_hook = ctx->display;
    rl_completion_query_items = ctx->query_items;
    rl_variable_bind("show-all-if-ambiguous", ctx->show_all ? "on" : "off");
    rl_variable_bind("menu-complete-display-prefix", ctx->prefix_first ? "on" : "off");
    if (ctx->bell_style[0]) rl_variable_bind("bell-style", ctx->bell_style);
    rl_last_func = ctx->last;
    rl_event_hook = ctx->event;
    if (ctx->undo) rl_end_undo_group();
    binit_menu_free(&ctx->menu);
    free(ctx->kinds);
    free(ctx->typed_line);
    if (ctx->glob_matches) strvec_dispose(ctx->glob_matches);
    if (ctx->option_values) strvec_dispose(ctx->option_values);
    for (size_t i = 0; ctx->descriptions && i < ctx->description_count; ++i) free((void *)ctx->descriptions[i]);
    free((void *)ctx->descriptions);
    free(ctx->delete_text);
    free(ctx->line);
    free(ctx);
    active = NULL;
}

/* Bytes of a possible late paste header, drawn on the line while they wait and removed before they go
 * to Readline. The drawing keeps its own undo list, so undo never sees it. */
struct held_text {
    int start;
    int length;
    UNDO_LIST *undo;
};

static void drop_held_text(void *data)
{
    struct held_text *held = data;
    if (held->length) {
        rl_delete_text(held->start, held->start + held->length);
        rl_point = held->start;
        held->length = 0;
    }
    rl_free_undo_list();
    rl_undo_list = held->undo;
}

/* readline.h exports rl_insert_mode; its values live in Readline's private rldefs.h. */
#ifndef RL_IM_INSERT
#define RL_IM_INSERT 1
#endif

static bool inserts_itself(int key)
{
    char sequence[2] = {(char)key, '\0'};
    int type = 0;
    return rl_insert_mode == RL_IM_INSERT &&
           rl_function_of_keyseq(sequence, rl_get_keymap(), &type) == rl_insert && type == ISFUNC;
}

static bool resume_after_escape(void)
{
    // Retain a possible paste header across reads, however late its bytes arrive, so a delayed paste
    // cannot run as typed lines. Held bytes that would insert themselves are shown meanwhile; all held
    // bytes are then replayed through Readline so custom bindings, overwrite mode, and undo keep
    // their meaning.
    static const char header[] = "[200~";
    char buffered[sizeof header + 1];
    int next = rl_read_key();
    size_t length = 0;
    if (next == '[') {
        struct held_text held = {rl_point, 0, rl_undo_list};
        bool shown = true;
        rl_undo_list = NULL;
        begin_unwind_frame("binit-held");
        add_unwind_protect(drop_held_text, &held);
        for (size_t i = 0; i < sizeof header - 1; ++i) {
            buffered[length++] = (char)next;
            shown = shown && inserts_itself(next);
            if (shown) {
                char text[2] = {(char)next, '\0'};
                rl_insert_text(text);
                ++held.length;
                rl_redisplay();
            }
            if (i + 1 == sizeof header - 1) break;
            next = rl_read_key();
            if (next != header[i + 1]) break;
        }
        run_unwind_frame("binit-held");
        if (length == sizeof header - 1) {
            char *paste = xmalloc(sizeof header + 1);
            paste[0] = 27;
            memcpy(paste + 1, header, sizeof header);
            rl_push_macro_input(paste);
            return false;
        }
    }
    if (next == '\t' && length == 0) return true;
    if (next > 0 && next <= 255) buffered[length++] = (char)next;
    if (length) {
        char *input = xmalloc(length + 1);
        memcpy(input, buffered, length);
        input[length] = '\0';
        rl_push_macro_input(input);
    }
    return false;
}

/* When nothing begins with the typed word, completes an empty word in its place and opens the menu
   filtered by what was typed: as a substring, then as letters in order. A directory part stays, so
   `src/pars` lists `src/` filtered by `pars`. The typed line returns if that finds nothing too. */
static void retry_by_substring(struct context *ctx, int key)
{
    int start = word_start(ctx->line, ctx->point), cut;
    cut = start;
    for (int i = start; i < ctx->point; ++i)
        if (ctx->line[i] == '/') cut = i + 1;
    char query[BINIT_QUERY_SIZE];
    size_t used = 0;
    for (int i = cut; i < ctx->point && used + 1 < sizeof query; ++i) {
        char c = ctx->line[i];
        if (c == '\\' && i + 1 < ctx->point) c = ctx->line[++i];
        else if (c == '\'' || c == '"') continue;
        if (strchr("*?[$`", c)) return;
        query[used++] = c;
    }
    query[used] = '\0';
    size_t length = strlen(ctx->line);
    char *line = used ? malloc(length + 1u) : NULL;
    if (!line) return;
    memcpy(line, ctx->line, (size_t)cut);
    memcpy(line + cut, ctx->line + ctx->point, length - (size_t)ctx->point + 1u);
    ctx->typed_line = ctx->line;
    ctx->typed_point = ctx->point;
    ctx->line = line;
    ctx->point = cut;
    rl_replace_line(line, 0);
    rl_point = cut;
    rl_last_func = NULL;
    rl_begin_undo_group();
    ctx->undo = true;
    rl_menu_complete(0, key);
    rl_end_undo_group();
    ctx->undo = false;
    if (ctx->captured) {
        static const enum binit_match modes[] = {BINIT_LITERAL, BINIT_FUZZY};
        for (size_t mode = 0; mode < sizeof modes / sizeof *modes; ++mode) {
            ctx->menu.match = modes[mode];
            binit_menu_clear(&ctx->menu);
            for (const char *p = query; *p; ++p) binit_menu_append(&ctx->menu, (unsigned char)*p);
            if (ctx->menu.count) break;
        }
        if (ctx->menu.count) {
            ctx->filtering = true;
            return;
        }
        binit_menu_free(&ctx->menu);
        ctx->captured = false;
    }
    rl_do_undo();
    restore_typed_line(ctx);
}

extern char **shell_glob_filename(const char *, int);
extern char *glob_error_return;
extern int unquoted_glob_pattern_p(char *);
extern int disallow_filename_globbing;

/* Replaces the text from start to end with the files, each quoted as one word, as one undo step. */
static void insert_files(int start, int end, char *const *files, size_t count)
{
    rl_begin_undo_group();
    rl_delete_text(start, end);
    rl_point = start;
    for (size_t i = 0; i < count; ++i) {
        char *quoted = sh_backslash_quote(files[i], NULL, 0);
        if (i) rl_insert_text(" ");
        rl_insert_text(quoted ? quoted : files[i]);
        free(quoted);
    }
    rl_end_undo_group();
}

/* Tab on a word holding an unquoted pattern, such as `*.txt`, lists the files Bash would expand it to,
   following nocaseglob, dotglob, extglob and globstar. Enter puts the chosen file in place of the
   pattern and `*` puts all of them. Returns false when the word is no pattern or matches nothing. */
static bool glob_menu(struct context *ctx)
{
    if (disallow_filename_globbing) return false;
    int start = word_start(ctx->line, ctx->point), end = word_end(ctx->line, ctx->point);
    if (end == start || end - start > 4095) return false;
    char word[4096];
    memcpy(word, ctx->line + start, (size_t)(end - start));
    word[end - start] = '\0';
    if (strpbrk(word, "'\"$`") || !unquoted_glob_pattern_p(word)) return false;
    // fzf's completion opens its own finder for a word ending with its trigger, `**` by default.
    if (find_function("_fzf_complete")) {
        const char *trigger = get_string_value("FZF_COMPLETION_TRIGGER");
        if (!trigger) trigger = "**";
        size_t length = strlen(trigger), typed = strlen(word);
        if (typed >= length && strcmp(word + typed - length, trigger) == 0) return false;
    }
    // As Bash's glob-complete-word does, a pattern that matches nothing is tried again with `*` after it.
    char **matches = NULL;
    size_t count = 0;
    for (int attempt = 0; attempt < 2 && !count; ++attempt) {
        char pattern[4097];
        snprintf(pattern, sizeof pattern, "%s%s", word, attempt ? "*" : "");
        char *expanded = pattern[0] == '~' ? tilde_expand(pattern) : NULL;
        if (matches) strvec_dispose(matches);
        matches = shell_glob_filename(expanded ? expanded : pattern, 0);
        free(expanded);
        // Bash answers a pattern that matches nothing with its error marker as well.
        if (matches == &glob_error_return) matches = NULL;
        while (matches && matches[count]) ++count;
    }
    if (!count || count > BINIT_MENU_LIMIT) {
        if (matches) strvec_dispose(matches);
        return false;
    }
    ctx->glob_matches = matches;
    if (count == 1) {
        insert_files(start, end, matches, 1);
        return true;
    }
    if (binit_menu_init(&ctx->menu, (const char *const *)matches, count) != 0) return false;
    ctx->filenames = ctx->glob = ctx->captured = true;
    size_t shown = strlen(word) < sizeof ctx->word - 1u ? strlen(word) : sizeof ctx->word - 1u;
    while (shown && shown < strlen(word) && ((unsigned char)word[shown] & 0xc0u) == 0x80u) --shown;
    memcpy(ctx->word, word, shown);
    ctx->word[shown] = '\0';
    int selected = enabled ? picker(ctx) : 0;
    rl_point = ctx->point;
    if (ctx->insert_all) {
        insert_files(start, end, matches, count);
    } else if (selected > 0) {
        insert_files(start, end, matches + selected - 1, 1);
    }
    return true;
}

/* Options read from manual pages, as `option<TAB>description` lines, kept for the shell's lifetime. */
#define OPTION_CACHE 32
static struct {
    char key[300];
    char *list;
} option_cache[OPTION_CACHE];
static size_t option_cache_next;

static long option_milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)now.tv_sec * 1000L + now.tv_nsec / 1000000L;
}

static bool option_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("._+-", c);
}

/* The command that the word at point belongs to. Precommands such as sudo and leading assignments
   are skipped with the values of their options, and aliases are read through, so `s ls -` with
   `alias s='sudo '` finds ls. */
struct command_words {
    bool command_position; // the word at point is the command name itself
    char base[96];         // the command's name without its directory, or empty when unusable
    char first[2][96];     // the first two arguments after the command that are not options
    size_t arguments;      // arguments after the command that are not options
};

#define COMMAND_WORDS 24

static bool command_words(const struct context *ctx, int start, struct command_words *found)
{
    memset(found, 0, sizeof *found);
    int from = start;
    while (from > 0 && !strchr(";|&(\n", ctx->line[from - 1])) --from;
    char words[COMMAND_WORDS][96];
    size_t count = 0;
    for (int i = from; i < start;) {
        while (i < start && (ctx->line[i] == ' ' || ctx->line[i] == '\t')) ++i;
        int begin = i;
        while (i < start && ctx->line[i] != ' ' && ctx->line[i] != '\t') ++i;
        if (i == begin) break;
        size_t length = (size_t)(i - begin);
        if (length >= sizeof words[0] || count == COMMAND_WORDS) return false;
        memcpy(words[count], ctx->line + begin, length);
        words[count][length] = '\0';
        ++count;
    }
    // The options of each precommand that take the next word as their value.
    static const struct {const char *name, *valued;} precommands[] = {
        {"builtin", ""}, {"command", ""}, {"doas", "uC"}, {"env", "CSu"}, {"exec", "a"},
        {"nice", "n"}, {"nohup", ""}, {"sudo", "CDghpRrTtUu"}, {"time", ""}};
    const char *valued = NULL;
    size_t at = 0, literal = COMMAND_WORDS;
    for (int expansions = 0; at < count;) {
        const char *word = words[at];
        if (word[0] == '-') {
            // `-u root` gives root to the option; `-uroot` and long options keep their value.
            if (valued && word[1] && !word[2] && strchr(valued, word[1])) ++at;
            ++at;
            continue;
        }
        if (strchr(word, '=') && word[0] != '=') {++at; continue;}
        bool skipped = false;
        for (size_t i = 0; !skipped && i < sizeof precommands / sizeof *precommands; ++i)
            if (!strcmp(word, precommands[i].name)) {valued = precommands[i].valued; skipped = true;}
        if (skipped) {++at; continue;}
        // Bash does not expand an alias again inside its own value, as in alias ls='ls -F'.
        const alias_t *alias = expand_aliases && expansions < 4 && at != literal ? find_alias((char *)word) : NULL;
        if (!alias) break;
        // Splice the alias's words in place of its name and read on.
        char spliced[COMMAND_WORDS][96];
        size_t used = 0;
        for (const char *p = alias->value; *p && used < COMMAND_WORDS;) {
            p += strspn(p, " \t");
            size_t length = strcspn(p, " \t;|&");
            if (!length) break;
            if (length >= sizeof spliced[0]) return false;
            memcpy(spliced[used], p, length);
            spliced[used++][length] = '\0';
            p += length;
            if (*p && strchr(";|&", *p)) return false; // a pipeline or list in an alias leaves the command unknown
        }
        if (!used || count - 1u + used > COMMAND_WORDS) break;
        if (!strcmp(spliced[0], word)) literal = at;
        memmove(words[at + used], words[at + 1], (count - at - 1u) * sizeof words[0]);
        memcpy(words[at], spliced, used * sizeof words[0]);
        count += used - 1u;
        ++expansions;
    }
    if (at >= count) {
        found->command_position = true;
        return true;
    }
    const char *command = words[at];
    const char *base = strrchr(command, '/');
    base = base ? base + 1 : command;
    for (const char *p = base; *p; ++p) if (!option_name_char(*p)) return true;
    if (!*base || *base == '-') return true;
    snprintf(found->base, sizeof found->base, "%s", base);
    for (size_t i = at + 1; i < count; ++i) {
        if (words[i][0] == '-') continue;
        if (found->arguments < 2) snprintf(found->first[found->arguments], sizeof found->first[0], "%s", words[i]);
        ++found->arguments;
    }
    return true;
}

/* The manual pages to read for the options of the command at point: `git-commit` then `git` for
   `git commit --a`. An earlier argument may be an option's value, as `repo` is in `git -C repo
   commit`, so the first two arguments each name a page to try. */
static size_t option_pages(const struct context *ctx, int start, char pages[3][96])
{
    struct command_words words;
    if (!command_words(ctx, start, &words) || !words.base[0]) return 0;
    size_t pages_found = 0;
    for (size_t i = 0; i < 2 && i < words.arguments; ++i) {
        const char *first = words.first[i];
        bool plain = *first != '\0';
        for (const char *p = first; *p; ++p) plain &= (*p >= 'a' && *p <= 'z') || *p == '-';
        size_t head = strlen(words.base), tail = strlen(first);
        if (plain && head + tail + 2u <= sizeof pages[0]) {
            memcpy(pages[pages_found], words.base, head);
            pages[pages_found][head] = '-';
            memcpy(pages[pages_found] + head + 1u, first, tail + 1u);
            ++pages_found;
        }
    }
    snprintf(pages[pages_found++], sizeof pages[0], "%s", words.base);
    return pages_found;
}

/* Sends one request to the path worker and waits for the whole reply, which comes back NUL-terminated
   in memory the caller frees. Waiting ends at the first key, which then reaches the line as usual, or
   after a second and a half. */
static char *worker_reply(const char *const *fields, size_t count, size_t required)
{
    const char *manager = get_string_value("__binit_manager");
    if (!manager || manager[0] != '/') return NULL;
    char frame[2u + 16384u];
    size_t size = 2;
    for (size_t i = 0; i < count; ++i) {
        size_t length = strlen(fields[i]) + 1u;
        if (length > sizeof frame - size) {
            // Names past the frame's room are left out; the required fields come first.
            if (i < required) return NULL;
            break;
        }
        memcpy(frame + size, fields[i], length);
        size += length;
    }
    frame[0] = (char)((size - 2u) & 255u);
    frame[1] = (char)((size - 2u) >> 8u);
    if (binit_path_worker_start(BINIT_PATH_OPTIONS, manager, frame, size) < 0) return NULL;
    char *reply = malloc(65537u);
    if (!reply) {
        binit_path_worker_close(BINIT_PATH_OPTIONS);
        return NULL;
    }
    size_t length = 0;
    int status = 0;
    long deadline = option_milliseconds() + 1500L;
    while (reply && !status) {
        status = binit_path_worker_take(BINIT_PATH_OPTIONS, reply, 65536u, &length);
        if (status) break;
        struct pollfd events[] = {{.fd = fileno(rl_instream), .events = POLLIN},
                                  {.fd = binit_path_worker_fd(BINIT_PATH_OPTIONS), .events = POLLIN}};
        long left = deadline - option_milliseconds();
        if (left <= 0 || rl_pending_input || poll(events, 2, (int)(left < 50 ? left : 50)) < 0 || events[0].revents) {
            binit_path_worker_close(BINIT_PATH_OPTIONS);
            free(reply);
            return NULL;
        }
    }
    if (!reply || status < 0) {
        free(reply);
        return NULL;
    }
    reply[length] = '\0';
    if (strlen(reply) != length) {
        free(reply);
        return NULL;
    }
    return reply;
}

/* Reads the options of the command at point from its manual page in the path worker. */
static const char *command_options(const struct context *ctx, int start)
{
    char pages[3][96];
    size_t count = option_pages(ctx, start, pages);
    if (!count) return NULL;
    char key[sizeof option_cache[0].key];
    snprintf(key, sizeof key, "%.95s|%.95s|%.95s", pages[0], count > 1 ? pages[1] : "", count > 2 ? pages[2] : "");
    for (size_t i = 0; i < OPTION_CACHE; ++i)
        if (option_cache[i].list && !strcmp(option_cache[i].key, key)) return option_cache[i].list;
    const char *path = get_string_value("PATH"), *home = get_string_value("HOME");
    const char *fields[] = {"O", path ? path : "", home ? home : "", pages[0], pages[1], pages[2]};
    char *reply = worker_reply(fields, 3u + count, 3u + count);
    // An answer starts with "O\n"; a lookup that timed out says nothing and is asked again later.
    if (reply && strncmp(reply, "O\n", 2) != 0) {
        free(reply);
        reply = NULL;
    }
    if (!reply) return NULL;
    memmove(reply, reply + 2, strlen(reply + 2) + 1u);
    size_t slot = option_cache_next++ % OPTION_CACHE;
    free(option_cache[slot].list);
    snprintf(option_cache[slot].key, sizeof option_cache[slot].key, "%s", key);
    option_cache[slot].list = reply;
    return reply;
}

/* The description of one option in a list, or NULL. `--color=` reads as `--color`. */
static const char *listed_text(const char *list, const char *name, size_t length, char *text, size_t size);

static const char *option_description(const char *list, const char *option, char *text, size_t size)
{
    return listed_text(list, option, strcspn(option, "=[ "), text, size);
}

/* The command line of a process, with its arguments joined by spaces, read from /proc. */
static char *process_command(const char *pid)
{
    char path[64], text[256];
    snprintf(path, sizeof path, "/proc/%s/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t length = fd < 0 ? -1 : read(fd, text, sizeof text - 1u);
    if (fd >= 0) close(fd);
    if (length <= 0) {
        // A kernel thread has no command line; its name is in comm.
        snprintf(path, sizeof path, "/proc/%s/comm", pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        length = fd < 0 ? -1 : read(fd, text + 1, sizeof text - 3u);
        if (fd >= 0) close(fd);
        if (length <= 0) return NULL;
        if (text[length] == '\n') --length;
        text[0] = '[';
        text[length + 1] = ']';
        length += 2;
    }
    while (length > 0 && text[length - 1] == '\0') --length;
    for (ssize_t i = 0; i < length; ++i)
        if ((unsigned char)text[i] < 32u) text[i] = ' ';
    text[length] = '\0';
    return strdup(text);
}

/* Commands whose numeric candidates are process IDs. */
static bool takes_processes(const char *command)
{
    static const char *const names[] = {"gdb", "ionice", "kill", "lsof", "ltrace", "perf", "pmap", "prlimit",
                                        "pstree", "pwdx", "renice", "reptyr", "strace", "taskset", "wait"};
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (!strcmp(command, names[i])) return true;
    return false;
}

/* Shows each process ID candidate of kill and similar commands with the process's command line. */
static void describe_processes(struct context *ctx)
{
    // Job specs such as %1 may sit among the IDs; they keep no description.
    for (size_t i = 0; i < ctx->menu.total; ++i) {
        const char *value = ctx->menu.values[i];
        if (*value != '%' && (!*value || strlen(value) > 10 || strspn(value, "0123456789") != strlen(value))) return;
    }
    const char **descriptions = calloc(ctx->menu.total, sizeof *descriptions);
    if (!descriptions) return;
    for (size_t i = 0; i < ctx->menu.total; ++i)
        if (*ctx->menu.values[i] != '%') descriptions[i] = process_command(ctx->menu.values[i]);
    ctx->descriptions = descriptions;
    ctx->description_count = ctx->menu.total;
    ctx->menu.notes = descriptions;
}

/* The text after `name<TAB>` on the line of a `name<TAB>text` list that names it, or NULL. */
static const char *listed_text(const char *list, const char *name, size_t length, char *text, size_t size)
{
    for (const char *line = list; *line;) {
        const char *tab = strchr(line, '\t'), *end = strchr(line, '\n');
        if (!tab || !end || tab > end) break;
        if ((size_t)(tab - line) == length && !memcmp(line, name, length) && end > tab + 1) {
            size_t copy = (size_t)(end - tab - 1);
            if (copy >= size) copy = size - 1u;
            memcpy(text, tab + 1, copy);
            text[copy] = '\0';
            return text;
        }
        line = end + 1;
    }
    return NULL;
}

/* Summaries already looked up, by page name; an empty text records a name without a page, and a
   `command-` key records a command none of whose arguments has a page of its own. */
static HASH_TABLE *summary_cache;
static char summary_missing[] = "";

static void free_summary(void *text)
{
    if (text != summary_missing) free(text);
}

static const char *cached_summary(const char *name)
{
    BUCKET_CONTENTS *item = summary_cache ? hash_search(name, summary_cache, 0) : NULL;
    return item ? item->data : NULL;
}

static void cache_summary(const char *name, const char *text)
{
    if (!summary_cache || HASH_ENTRIES(summary_cache) >= 8192) {
        if (summary_cache) hash_flush(summary_cache, free_summary);
        else summary_cache = hash_create(1024);
        if (!summary_cache) return;
    }
    if (hash_search(name, summary_cache, 0)) return;
    char *copy = text && *text ? strdup(text) : summary_missing;
    char *key = strdup(name);
    BUCKET_CONTENTS *item = key && copy ? hash_insert(key, summary_cache, HASH_NOSRCH) : NULL;
    if (item) item->data = copy;
    else {
        free(key);
        free_summary(copy);
    }
}

/* Gives command names, or the subcommands of `command`, the summary line of their manual page:
   `git-commit(1)` describes `commit` after `git`. Names are looked up once per shell. */
static void describe_summaries(struct context *ctx, const char *command)
{
    size_t total = ctx->menu.total, prefix = command ? strlen(command) + 1u : 0;
    char family[100] = "";
    if (command) {
        snprintf(family, sizeof family, "%.96s-", command);
        if (cached_summary(family)) return;
    }
    const char **fields = calloc(total + 3u, sizeof *fields);
    char **names = calloc(total, sizeof *names);
    const char *path = get_string_value("PATH"), *home = get_string_value("HOME");
    // The worker reads at most 16 KiB per request and answers at most 1,024 names.
    size_t count = 3, room = 16384u - 2u - (path ? strlen(path) : 0) - 1u - (home ? strlen(home) : 0) - 1u;
    if (!fields || !names || room > 16384u) total = 0;
    for (size_t i = 0; i < total; ++i) {
        const char *value = ctx->menu.values[i];
        // Git's completion ends each subcommand with the space it inserts.
        size_t length = strlen(value);
        while (length && value[length - 1] == ' ') --length;
        if (!length || length > 64 || value[0] == '-' || strspn(value, "abcdefghijklmnopqrstuvwxyz"
                                                                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != length)
            continue;
        if (!(names[i] = malloc(prefix + length + 1u))) continue;
        if (command) {
            memcpy(names[i], command, prefix - 1u);
            names[i][prefix - 1u] = '-';
        }
        memcpy(names[i] + prefix, value, length);
        names[i][prefix + length] = '\0';
        if (cached_summary(names[i]) || count - 3u >= 1024u || prefix + length + 1u > room) continue;
        room -= prefix + length + 1u;
        fields[count++] = names[i];
    }
    if (count > 3) {
        fields[0] = "W";
        fields[1] = path ? path : "";
        fields[2] = home ? home : "";
        char *reply = worker_reply(fields, count, 4);
        // An answer starts with "W\n". A key press, a timeout or a failure leaves the names unknown, to
        // be asked again.
        const char *list = reply && !strncmp(reply, "W\n", 2) ? reply + 2 : NULL;
        size_t answered = 0;
        for (size_t i = 3; list && i < count; ++i) {
            char text[256];
            const char *summary = listed_text(list, fields[i], strlen(fields[i]), text, sizeof text);
            answered += summary != NULL;
            cache_summary(fields[i], summary);
        }
        if (list && command && !answered) cache_summary(family, NULL);
        free(reply);
    }
    const char **descriptions = calloc(ctx->menu.total, sizeof *descriptions);
    size_t found = 0;
    for (size_t i = 0; descriptions && i < total; ++i) {
        const char *summary = names[i] ? cached_summary(names[i]) : NULL;
        if (summary && *summary && (descriptions[i] = strdup(summary))) ++found;
    }
    for (size_t i = 0; names && i < total; ++i) free(names[i]);
    free(names);
    free(fields);
    if (!found) {
        free(descriptions);
        return;
    }
    ctx->descriptions = descriptions;
    ctx->description_count = ctx->menu.total;
    ctx->menu.notes = descriptions;
}

/* Gives each captured candidate the description that fits it: an option its manual entry, a process
   ID its command line, and a command or subcommand the summary of its manual page. */
static void describe_candidates(struct context *ctx)
{
    int start = word_start(ctx->line, ctx->point);
    struct command_words words;
    if (!ctx->menu.total || !command_words(ctx, start, &words)) return;
    if (ctx->line[start] != '-') {
        // Bash completes command names as filenames; a name with a directory has no summary.
        if (takes_processes(words.base)) describe_processes(ctx);
        else if (words.command_position) describe_summaries(ctx, NULL);
        else if (words.base[0] && !words.arguments && !ctx->filenames) describe_summaries(ctx, words.base);
        return;
    }
    const char *list = command_options(ctx, start);
    if (!list || !*list) return;
    const char **descriptions = calloc(ctx->menu.total, sizeof *descriptions);
    if (!descriptions) return;
    size_t found = 0;
    for (size_t i = 0; i < ctx->menu.total; ++i) {
        char text[256];
        const char *description = option_description(list, ctx->menu.values[i], text, sizeof text);
        if (description && (descriptions[i] = strdup(description))) ++found;
    }
    if (!found) {
        free(descriptions);
        return;
    }
    ctx->descriptions = descriptions;
    ctx->description_count = ctx->menu.total;
    ctx->menu.notes = descriptions;
}

/* When Bash's completion offers nothing for a word starting with `-`, offers the options of the
   command's manual page that begin with it. */
static bool options_menu(struct context *ctx)
{
    int start = word_start(ctx->line, ctx->point), end = word_end(ctx->line, ctx->point);
    if (ctx->line[start] != '-') return false;
    const char *list = command_options(ctx, start);
    if (!list || !*list) return false;
    size_t typed = (size_t)(ctx->point - start), count = 0, capacity = 64;
    char **values = calloc(capacity + 1u, sizeof *values);
    for (const char *line = list; values && *line;) {
        const char *tab = strchr(line, '\t'), *stop = strchr(line, '\n');
        if (!tab || !stop || tab > stop) break;
        size_t length = (size_t)(tab - line);
        if (length >= typed && !strncmp(line, ctx->line + start, typed) && count < BINIT_MENU_LIMIT) {
            if (count == capacity) {
                char **grown = realloc(values, (capacity * 2u + 1u) * sizeof *values);
                if (!grown) break;
                values = grown;
                capacity *= 2u;
            }
            values[count] = strndup(line, length);
            if (values[count]) values[++count] = NULL;
        }
        line = stop + 1;
    }
    if (!values || !count) {
        if (values) strvec_dispose(values);
        return false;
    }
    ctx->option_values = values;
    if (count == 1) {
        rl_begin_undo_group();
        rl_delete_text(start, end);
        rl_point = start;
        rl_insert_text(values[0]);
        rl_insert_text(" ");
        rl_end_undo_group();
        return true;
    }
    if (binit_menu_init(&ctx->menu, (const char *const *)values, count) != 0) return false;
    ctx->captured = true;
    snprintf(ctx->word, sizeof ctx->word, "%.*s", (int)(typed < sizeof ctx->word - 1u ? typed : sizeof ctx->word - 1u),
             ctx->line + start);
    ctx->descriptions = calloc(count, sizeof *ctx->descriptions);
    if (ctx->descriptions) ctx->description_count = count;
    for (size_t i = 0; ctx->descriptions && i < count; ++i) {
        char text[256];
        const char *description = option_description(list, values[i], text, sizeof text);
        ctx->descriptions[i] = description ? strdup(description) : NULL;
    }
    ctx->menu.notes = ctx->descriptions;
    int selected = enabled ? picker(ctx) : 0;
    rl_point = ctx->point;
    if (selected > 0) {
        rl_begin_undo_group();
        rl_delete_text(start, end);
        rl_point = start;
        rl_insert_text(values[selected - 1]);
        rl_insert_text(" ");
        rl_end_undo_group();
    }
    return true;
}

static int native_complete(int count, int key)
{
restart:;
    const char *term = get_string_value("TERM");
    if (!enabled || active || rl_executing_macro || terminal_support < 0 || !term || strcmp(term, "dumb") == 0 ||
        !rl_instream || !rl_outstream || !isatty(fileno(rl_instream)) || !isatty(fileno(rl_outstream))) {
        return rl_complete(count, key);
    }
    struct context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return rl_complete(count, key);
    ctx->line = strdup(rl_line_buffer ? rl_line_buffer : "");
    if (!ctx->line) {free(ctx); return rl_complete(count, key);}
    ctx->point = rl_point;
    ctx->mark = rl_mark;
    ctx->display = rl_completion_display_matches_hook;
    ctx->last = rl_last_func;
    ctx->event = rl_event_hook;
    ctx->query_items = rl_completion_query_items;
    ctx->show_all = option("show-all-if-ambiguous");
    ctx->prefix_first = option("menu-complete-display-prefix");
    active = ctx;
    begin_unwind_frame("binit-completion");
    add_unwind_protect(completion_cleanup, ctx);
    if (glob_menu(ctx)) {
        bool resume = ctx->bare_escape && !ctx->resized;
        replay_input(ctx, NULL, 0);
        run_unwind_frame("binit-completion");
        if (resume) {
            rl_redisplay();
            if (resume_after_escape()) {count = 1; key = '\t'; goto restart;}
        }
        return 0;
    }
    rl_completion_display_matches_hook = capture;
    rl_completion_query_items = 0;
    rl_variable_bind("show-all-if-ambiguous", "on");
    rl_variable_bind("menu-complete-display-prefix", "off");
    rl_last_func = NULL;
    rl_begin_undo_group();
    ctx->undo = true;
    const char *bell = rl_variable_value("bell-style");
    snprintf(ctx->bell_style, sizeof ctx->bell_style, "%s", bell ? bell : "audible");
    rl_variable_bind("bell-style", "none");
    rl_menu_complete(0, key);
    rl_end_undo_group();
    ctx->undo = false;
    bool retried = false;
    if (!ctx->captured && !ctx->oversized && strcmp(ctx->line, rl_line_buffer) == 0) {
        rl_do_undo();
        retried = true;
        rl_variable_bind("bell-style", ctx->bell_style);
        rl_completion_display_matches_hook = ctx->display;
        if (options_menu(ctx)) {
            rl_completion_query_items = ctx->query_items;
            rl_variable_bind("show-all-if-ambiguous", ctx->show_all ? "on" : "off");
            rl_variable_bind("menu-complete-display-prefix", ctx->prefix_first ? "on" : "off");
            bool resume = ctx->bare_escape && !ctx->resized;
            replay_input(ctx, NULL, 0);
            run_unwind_frame("binit-completion");
            if (resume) {
                rl_redisplay();
                if (resume_after_escape()) {count = 1; key = '\t'; goto restart;}
            }
            return 0;
        }
        rl_completion_display_matches_hook = capture;
        rl_variable_bind("bell-style", "none");
        retry_by_substring(ctx, key);
        if (!ctx->captured && !ctx->oversized && strcmp(ctx->line, rl_line_buffer) == 0) {
            rl_variable_bind("bell-style", ctx->bell_style);
            rl_ding();
        }
    }
    rl_variable_bind("bell-style", ctx->bell_style);
    rl_completion_display_matches_hook = ctx->display;
    rl_completion_query_items = ctx->query_items;
    rl_variable_bind("show-all-if-ambiguous", ctx->show_all ? "on" : "off");
    rl_variable_bind("menu-complete-display-prefix", ctx->prefix_first ? "on" : "off");
    if (ctx->oversized) {
        rl_do_undo();
        restore_typed_line(ctx);
        rl_replace_line(ctx->line, 0);
        rl_point = ctx->point;
        rl_mark = ctx->mark;
        run_unwind_frame("binit-completion");
        return rl_complete(count, key);
    }
    if (ctx->captured) {
        rl_do_undo();
        rl_replace_line(ctx->line, 0);
        rl_point = ctx->point;
        rl_mark = ctx->mark;
        if (!ctx->typed_line) describe_candidates(ctx);
        int selected = enabled ? picker(ctx) : 0;
        rl_point = ctx->point;
        rl_mark = ctx->mark;
        if (selected <= 0) restore_typed_line(ctx);
        if (selected < 0) {
            replay_input(ctx, NULL, 0);
            run_unwind_frame("binit-completion");
            return rl_complete(count, key);
        }
        if (selected != 0) {
            rl_begin_undo_group();
            ctx->undo = true;
            rl_last_func = rl_menu_complete;
            rl_menu_complete(selected, key);
            rl_end_undo_group();
            ctx->undo = false;
        }
    } else if (!retried && strcmp(ctx->line, rl_line_buffer) == 0) rl_do_undo();
    bool resume = ctx->bare_escape && !ctx->resized;
    replay_input(ctx, NULL, 0);
    run_unwind_frame("binit-completion");
    if (resume) {
        rl_redisplay();
        if (resume_after_escape()) {count = 1; key = '\t'; goto restart;}
    }
    return 0;
}

static void restore_readline_signals(void *ignored)
{
    (void)ignored;
    rl_set_signals();
}

static void restore_wait_parser(void *state)
{
    restore_parser_state(state);
}

static void restore_wait_line(void *state)
{
    restore_input_line_state(state);
}

enum wait_redraw { WAIT_REDRAW_NONE, WAIT_REDRAW_EVENT, WAIT_REDRAW_ALWAYS };

/*
 * Readline calls the pre-input hook after the prompt is drawn and before it
 * reads a key. The dispatch runs only for the top-level command reader: `read
 * -e` has a builtin running, `bind -x` and nested evaluation raise the parse
 * level, and a trap sets running_trap. Bash itself does not use this hook.
 */
static void run_wait_dispatch(const char *command, enum wait_redraw redraw, bool preserve_line)
{
    sh_parser_state_t state;
    sh_input_line_state_t line;
    int status = last_command_exit_value;
    char *last = get_string_value("_");
    char *saved = last ? strdup(last) : NULL;
    begin_unwind_frame("binit-wait");
    save_parser_state(&state);
    rl_clear_signals();
    add_unwind_protect(free, saved);
    add_unwind_protect(restore_wait_parser, &state);
    if (preserve_line) {
        save_input_line_state(&line);
        add_unwind_protect(restore_wait_line, &line);
    }
    add_unwind_protect(restore_readline_signals, NULL);
#ifdef SEVAL_NOTIFY
    int flags = SEVAL_NOTIFY | SEVAL_NOHIST;
#elif defined SEVAL_NOOPTIMIZE
    /* Bash 5.2 uses this combination for Readline's bind -x callbacks. */
    int flags = SEVAL_NONINT | SEVAL_NOHIST | SEVAL_NOOPTIMIZE;
#else
    /* Early Bash 5.2 releases predate SEVAL_NOOPTIMIZE; their bind -x callbacks run without it. */
    int flags = SEVAL_NONINT | SEVAL_NOHIST;
#endif
    parse_and_execute(savestring(command), "binit_wait", flags);
    rl_set_signals();
    if (preserve_line) restore_input_line_state(&line);
    restore_parser_state(&state);
    discard_unwind_frame("binit-wait");
    if (saved) {
        SHELL_VAR *lastarg = bind_variable("_", saved, 0);
        if (lastarg) VUNSETATTR(lastarg, att_exported);
    }
    free(saved);
    last_command_exit_value = status;
    const char *changed = redraw == WAIT_REDRAW_EVENT ? get_string_value("__binit_event_changed") : NULL;
    if (redraw == WAIT_REDRAW_ALWAYS || (changed && strcmp(changed, "1") == 0)) {
        /* Output may have moved the cursor; forced redisplay assumes a fresh line. */
        rl_clear_visible_line();
        rl_forced_update_display();
    }
}

static bool wait_at_prompt(void)
{
    return interactive_shell && !executing_builtin && !running_trap &&
           !parse_and_execute_level && get_current_prompt_level() == 1;
}

static void stop_wait_edit(void)
{
    wait_edit_armed = false;
    /* Preserve a predecessor while a foreign hook may still delegate to us. */
    if (rl_redisplay_function == wait_edit_display) {
        rl_redisplay_function = wait_previous_display;
        wait_previous_display = NULL;
    }
    deprep_release();
    remove_unused_pre_input_hook();
}

static bool can_edit_during_wait(void)
{
    return !wait_previous_display && rl_redisplay_function && rl_deprep_term_function &&
           (!history_deprep_active || rl_deprep_term_function == history_deprep);
}

static void wait_edit_display(void)
{
    if (wait_previous_display) wait_previous_display();
    if (!wait_edit_armed || !wait_at_prompt() ||
        RL_ISSTATE(RL_STATE_SIGHANDLER | RL_STATE_CALLBACK | RL_STATE_DONE |
                   RL_STATE_DISPATCHING | RL_STATE_COMPLETING)) return;
    stop_wait_edit();
    run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_ALWAYS, true);
}

static void finish_wait_edit(void)
{
    if (!wait_at_prompt()) return;
    bool accepted = rl_done && RL_ISSTATE(RL_STATE_DONE) &&
                    !RL_ISSTATE(RL_STATE_EOF | RL_STATE_SIGHANDLER | RL_STATE_CALLBACK);
    stop_wait_edit();
    /* A key binding can accept a line without calling redisplay again. */
    if (accepted) run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_NONE, true);
}

static int pre_input_hook(void)
{
    if (previous_pre_input && previous_pre_input != pre_input_hook) previous_pre_input();
    if (!wait_at_prompt()) return 0;
    if (wait_edit_armed) stop_wait_edit();
    // Ctrl-C can leave key-read flags set after Bash has unwound the previous input loop.
    if (poll_removal_deferred && !poll_running) detach_poll_hook();
    else remove_unused_pre_input_hook();
    record_prompt_history();
    if (!wait_enabled) return 0;
    SHELL_VAR *pending = find_variable("__binit_wait_pending");
    if (!pending || !value_cell(pending) || strcmp(value_cell(pending), "1") != 0) return 0;
    const char *edit = get_string_value("BINIT_WAIT_EDIT");
    bool allow_edit = edit && strcmp(edit, "1") == 0 && can_edit_during_wait();
    run_wait_dispatch(allow_edit ? "__binit_wait_dispatch edit" : "__binit_wait_dispatch",
                      WAIT_REDRAW_ALWAYS, false);
    const char *yielded = allow_edit ? get_string_value("__binit_wait_yielded") : NULL;
    if (!yielded || strcmp(yielded, "1") != 0) return 0;
    if (!can_edit_during_wait()) {
        run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_ALWAYS, false);
        return 0;
    }
    wait_edit_armed = true;
    wait_previous_display = rl_redisplay_function;
    rl_redisplay_function = wait_edit_display;
    deprep_install();
    return 0;
}

static void install_pre_input_hook(void)
{
    if (!pre_input_installed) {
        previous_pre_input = rl_pre_input_hook;
        rl_pre_input_hook = pre_input_hook;
        pre_input_installed = true;
    }
}

static void remove_unused_pre_input_hook(void)
{
    // A later hook may still call ours. Keep the predecessor until we own the slot again.
    if (wait_enabled || wait_edit_armed || history_input_enabled || poll_removal_deferred ||
        rl_pre_input_hook != pre_input_hook) return;
    rl_pre_input_hook = previous_pre_input;
    pre_input_installed = false;
    previous_pre_input = NULL;
}

static int enable_wait(void)
{
    wait_enabled = true;
    install_pre_input_hook();
    return EXECUTION_SUCCESS;
}

static void remove_wait_hook(void)
{
    /* An armed batch still has to finish before the current command. */
    wait_enabled = false;
    remove_unused_pre_input_hook();
}

/* Readline 8.3 before its patch 1 (still the copy bundled with Bash 5.3) reports "nothing to read" when
 * select finds input while an event hook is installed, so the hook runs forever and typed keys are never
 * read. rl_read_key checks its own buffer before each hook call, so moving ready input there unblocks it.
 * A fixed Readline calls the hook only when no input is ready, and this finds nothing. */
static bool pump_ready_input(void)
{
    if (rl_readline_version != 0x0803 || !rl_instream) return false;
    int saved_errno = errno;
    bool transferred = false;
    struct pollfd fd = {.fd = fileno(rl_instream), .events = POLLIN};
    unsigned char byte;
    if (poll(&fd, 1, 0) > 0) {
        ssize_t count = read(fd.fd, &byte, 1);
        if (count == 1) {
            binit_prompt_worker_input();
            rl_stuff_char(byte);
            transferred = true;
        }
        else if (count == 0) rl_stuff_char(EOF);
    }
    errno = saved_errno;
    return transferred;
}

static void refresh_completion_suggestion(void)
{
    if (!suggestion_preview_enabled || !suggestion_eligible() ||
        RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH | RL_STATE_COMPLETING) ||
        rl_get_keymap() == vi_movement_keymap ||
        (suggestion_completion_ignore[0] && fnmatch(suggestion_completion_ignore, rl_line_buffer, 0) == 0)) return;
    const char *cwd = get_string_value("PWD");
    if (!cwd || strnlen(cwd, sizeof suggestion_preview_directory) >= sizeof suggestion_preview_directory ||
        (strcmp(suggestion_preview_directory, cwd) == 0 && strcmp(suggestion_preview_line, rl_line_buffer) == 0)) return;
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum suggestion_strategy strategy = suggestion_strategies[i];
        if (strategy == SUGGEST_COMPLETION) break;
        if (history_prefix(strategy == SUGGEST_PREVIOUS, strategy == SUGGEST_DIRECTORY)) return;
    }
    memcpy(suggestion_preview_line, rl_line_buffer, (size_t)rl_end + 1);
    memcpy(suggestion_preview_directory, cwd, strlen(cwd) + 1);
    suggestion_preview_value[0] = '\0';
    if (binit_worker_preview(suggestion_preview_value) && rl_redisplay_function == suggestion_redisplay)
        suggestion_redisplay();
}

/* Commands whose next word is another command, for the command suggestion after them. */
static bool runs_next_word(const char *word, size_t length)
{
    static const char *const names[] = {"!", "builtin", "command", "do", "doas", "else", "env", "exec", "if",
                                        "nice", "nohup", "sudo", "then", "time", "until", "watch", "while", "xargs"};
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (strlen(names[i]) == length && !memcmp(names[i], word, length)) return true;
    return false;
}

/* The unquoted word that ends the line, and whether it stands where a command is named: first on the
   line, after a separator, or after a command such as sudo that runs the next word. */
static bool suggestion_word(const char *line, size_t end, size_t *start, bool *command)
{
    size_t i = end;
    while (i > 0) {
        if (strchr(" \t\n;|&(<>=", line[i - 1])) {
            size_t slashes = 0;
            while (i - 1 > slashes && line[i - 2 - slashes] == '\\') ++slashes;
            if (!(slashes % 2)) break;
        }
        --i;
    }
    if (i == end || line[i] == '-' || (line[i] == '~' && (i + 1 == end || line[i + 1] != '/')) ||
        (i > 0 && line[i - 1] == '=')) return false;
    for (size_t j = i; j < end; ++j)
        if (strchr("'\"$`*?[{!", line[j]) || (unsigned char)line[j] < ' ') return false;
    size_t before = i;
    while (before > 0 && (line[before - 1] == ' ' || line[before - 1] == '\t')) --before;
    *start = i;
    *command = before == 0 || strchr(";|&(\n", line[before - 1]);
    if (!*command && before == i) return false;
    if (!*command) {
        size_t word = before;
        while (word > 0 && !strchr(" \t\n;|&(", line[word - 1])) --word;
        *command = runs_next_word(line + word, before - word);
    }
    return true;
}

static void path_suggestion_reset(void)
{
    binit_path_worker_close(BINIT_PATH_SUGGESTION);
    path_suggestion.pending = false;
    path_suggestion.line[0] = path_suggestion.directory[0] = path_suggestion.value[0] = '\0';
    fast_poll_suggestion = false;
    update_fast_poll();
}

static void take_path_suggestion(void)
{
    if (!path_suggestion.pending) return;
    char reply[1025];
    size_t length = 0;
    int status = binit_path_worker_take(BINIT_PATH_SUGGESTION, reply, sizeof reply - 1u, &length);
    if (!status) return;
    path_suggestion.pending = false;
    fast_poll_suggestion = false;
    update_fast_poll();
    const char *cwd = get_string_value("PWD");
    if (status < 0 || !length || !cwd || strcmp(path_suggestion.directory, cwd) != 0 ||
        strcmp(path_suggestion.line, rl_line_buffer) != 0) return;
    reply[length] = '\0';
    if (strlen(reply) != length || binit_cells(reply, length) < 0) return;
    memcpy(path_suggestion.value, reply, length + 1u);
    if (rl_redisplay_function == suggestion_redisplay) suggestion_redisplay();
}

/* Asks the path worker for the rest of the last word once the editor is idle. Typing cancels the
   request and the next idle moment asks about the new line. */
static void refresh_path_suggestion(void)
{
    take_path_suggestion();
    if (!path_suggestion.enabled || path_suggestion.pending || !suggestion_eligible() ||
        RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH | RL_STATE_COMPLETING) ||
        rl_get_keymap() == vi_movement_keymap) return;
    const char *cwd = get_string_value("PWD"), *manager = get_string_value("__binit_manager");
    if (!cwd || !manager || manager[0] != '/' || strnlen(cwd, sizeof path_suggestion.directory) >= sizeof path_suggestion.directory ||
        (strcmp(path_suggestion.directory, cwd) == 0 && strcmp(path_suggestion.line, rl_line_buffer) == 0)) return;
    memcpy(path_suggestion.line, rl_line_buffer, (size_t)rl_end + 1);
    memcpy(path_suggestion.directory, cwd, strlen(cwd) + 1);
    path_suggestion.value[0] = '\0';
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum suggestion_strategy strategy = suggestion_strategies[i];
        if (strategy == SUGGEST_PATH) break;
        if (strategy != SUGGEST_COMPLETION && history_prefix(strategy == SUGGEST_PREVIOUS, strategy == SUGGEST_DIRECTORY))
            return;
    }
    size_t start;
    bool command;
    if (!suggestion_word(rl_line_buffer, (size_t)rl_end, &start, &command)) return;
    static char frame[2u + 16384u];
    const char *path = get_string_value("PATH"), *home = get_string_value("HOME");
    const char *fields[] = {"S", path ? path : "", home ? home : ""};
    size_t size = 2;
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
        size_t length = strlen(fields[i]) + 1u;
        if (length > sizeof frame - size) return;
        memcpy(frame + size, fields[i], length);
        size += length;
    }
    size_t length = (size_t)rl_end - start;
    if (length + 2u > sizeof frame - size) return;
    frame[size++] = command ? 'x' : 'f';
    memcpy(frame + size, rl_line_buffer + start, length);
    size += length;
    frame[size++] = '\0';
    frame[0] = (char)((size - 2u) & 255u);
    frame[1] = (char)((size - 2u) >> 8u);
    if (binit_path_worker_start(BINIT_PATH_SUGGESTION, manager, frame, size) < 0) return;
    path_suggestion.pending = true;
    fast_poll_suggestion = true;
    update_fast_poll();
}

#ifdef BINIT_HIGHLIGHT
static void refresh_highlighting(void)
{
    if (!highlighting_poll || active) return;
    if (highlight_pending.size) {
        char result[BINIT_HIGHLIGHT_TOKENS];
        size_t length = 0;
        int status = binit_path_worker_take(BINIT_PATH_HIGHLIGHT, result, highlight_pending.count, &length);
        if (!status) return;
        if (length != highlight_pending.count) status = -1;
        if (same_highlight_request(&highlight_wanted, &highlight_pending)) {
            highlight_resolved = highlight_pending;
            if (status < 0) memset(highlight_result, '?', highlight_pending.count);
            else {
                memcpy(highlight_result, result, highlight_pending.count);
                if (rl_redisplay_function == suggestion_redisplay) suggestion_redisplay();
            }
        }
        highlight_pending.size = 0;
    }
    if (!highlight_wanted.size || same_highlight_request(&highlight_wanted, &highlight_resolved)) {
        if (!suggestion_poll && !poll_explicit && !notice_poll) remove_poll_hook();
        set_highlighting_poll(false);
        return;
    }
    const char *manager = get_string_value("__binit_manager");
    if (binit_path_worker_start(BINIT_PATH_HIGHLIGHT, manager, highlight_wanted.frame, highlight_wanted.size) < 0) {
        highlight_resolved = highlight_wanted;
        memset(highlight_result, '?', highlight_wanted.count);
    } else {
        highlight_pending = highlight_wanted;
    }
}
#endif

static int poll_hook(void)
{
    /* The polling reader can return from its interrupted select without calling
       the signal hook that Bash normally reaches through rl_getc. */
    if ((interrupt_state || terminating_signal) && rl_signal_event_hook) {
        binit_prompt_worker_input();
        poll_running = false;
        (*rl_signal_event_hook)();
    }
    show_job_notices();
    bool input = pump_ready_input();
    if (poll_running || poll_removal_deferred) return 0;
    poll_running = true;
    if (previous_event_hook && previous_event_hook != poll_hook) previous_event_hook();
    if (!input) {
#ifdef BINIT_HIGHLIGHT
        refresh_highlighting();
#endif
        refresh_completion_suggestion();
        if (suggestions_enabled) refresh_path_suggestion();
    }
    poll_running = false;
    if (!poll_installed || poll_removal_deferred || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1 || rl_end != 0) return 0;
    SHELL_VAR *pending = find_variable("__binit_dispatch_pending");
    if (!pending || !value_cell(pending) || strcmp(value_cell(pending), "1") != 0) return 0;
    int saved_errno = errno;
    long now = milliseconds();
    errno = saved_errno;
    if (now <= 0 || (last_poll > 0 && now >= last_poll && now - last_poll < 250)) return 0;
    last_poll = now;
    run_wait_dispatch("__binit_event_dispatch", WAIT_REDRAW_EVENT, false);
    return 0;
}

static void install_poll_hook(void)
{
    poll_removal_deferred = false;
    remove_unused_pre_input_hook();
    if (!poll_installed) {
        previous_event_hook = rl_event_hook;
        rl_event_hook = poll_hook;
        last_poll = 0;
        poll_installed = true;
    }
}

static int enable_poll(void)
{
    poll_explicit = true;
    install_poll_hook();
    return EXECUTION_SUCCESS;
}

static void detach_poll_hook(void)
{
    poll_removal_deferred = false;
    remove_unused_pre_input_hook();
    if (poll_installed && rl_event_hook == poll_hook) rl_event_hook = previous_event_hook;
    poll_installed = false;
    last_poll = 0;
    previous_event_hook = NULL;
}

static void remove_poll_hook(void)
{
    /* Readline's key loop checks the hook, handles pending signals, then calls the hook without checking
       again, and a key read must leave that loop with a key in hand. While the hook runs, a key is read
       or dispatched, or a signal is pending or handled (Ctrl-C repaints the line), removal waits for a
       safe repaint or the next prompt's pre-input hook. Readline brackets each key read with READCMD,
       MOREINPUT or DISPATCHING. Its SIGWINCH handler can clear SIGHANDLER before the read ends. */
    bool in_key_loop = poll_running ||
        RL_ISSTATE(RL_STATE_READCMD | RL_STATE_MOREINPUT | RL_STATE_DISPATCHING | RL_STATE_SIGHANDLER) ||
        rl_pending_signal() || (&_rl_handling_signal && _rl_handling_signal);
    if (in_key_loop && rl_event_hook == poll_hook && !previous_event_hook) {
        poll_removal_deferred = true;
        install_pre_input_hook();
        return;
    }
    detach_poll_hook();
}

static void disable_menu(void)
{
    enabled = false;
    remove_wait_hook();
    for (size_t i = 0; i < 2; ++i) {
        struct binding *binding = &bindings[i];
        if (binding->owned && binding->map['\t'].type == ISFUNC && binding->map['\t'].function == native_complete) {
            rl_bind_key_in_map('\t', binding->previous, binding->map);
        } else if (binding->owned && history_tabs[i].owned && history_tabs[i].map == binding->map &&
                   history_tabs[i].previous == native_complete) {
            history_tabs[i].previous = binding->previous;
        }
        binding->owned = false;
    }
    if (function_entry) function_entry->function = rl_complete;
}

static int enable_menu(void)
{
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || rl_readline_version < 0x0802) return EXECUTION_FAILURE;
    const char *term = get_string_value("TERM");
    if (!term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    const char *names[] = {"emacs-standard", "vi-insert"};
    bool available = false;
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        if (!map || map['\t'].type != ISFUNC) continue;
        rl_command_func_t *previous = map['\t'].function;
        bool wrapped = previous == history_tab && history_tabs[i].owned && history_tabs[i].map == map;
        if (wrapped) previous = history_tabs[i].previous;
        if (previous != rl_complete && previous != rl_menu_complete && previous != rl_backward_menu_complete && previous != native_complete) continue;
        if (previous != native_complete) bindings[i] = (struct binding){map, previous, true};
        if (wrapped) history_tabs[i].previous = native_complete;
        else rl_bind_key_in_map('\t', native_complete, map);
        available = true;
    }
    if (!available) return EXECUTION_FAILURE;
    if (!function_entry) {
        for (size_t i = 0; funmap && funmap[i]; ++i) {
            if (strcmp(funmap[i]->name, "binit-complete") == 0) {function_entry = funmap[i]; break;}
        }
        if (!function_entry) {
            char *name = strdup("binit-complete");
            if (!name) {disable_menu(); return EXECUTION_FAILURE;}
            rl_add_funmap_entry(name, native_complete);
            for (size_t i = 0; funmap && funmap[i]; ++i) {
                if (funmap[i]->name == name) {function_entry = funmap[i]; break;}
            }
        }
    }
    if (function_entry) function_entry->function = native_complete;
    terminal_support = 0;
    enabled = true;
    return EXECUTION_SUCCESS;
}

/* A value quoted on one line, with control characters and quotes escaped. */
static void report_quoted(const char *text, size_t length)
{
    putchar('\'');
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '\'') printf("\\%c", c);
        else if (c < 0x20 || c == 0x7f) printf("\\x%02x", c);
        else putchar(c);
    }
    puts("'");
}

static void report_text(const char *name, const char *text, size_t length)
{
    printf("%-14s", name);
    report_quoted(text, length);
}

static const char *binding_name(rl_command_func_t *function)
{
    if (!function) return "unbound";
    if (function == native_complete) return "binit-complete";
    if (function == history_tab) return "binit-history-or-complete";
    if (function == accept_or_forward_char || function == accept_or_self_insert || function == accept_or_end_of_line)
        return "binit-accept-suggestion";
    if (function == accept_word_or_forward_word) return "binit-accept-word";
    if (function == binit_history_search) return "binit-history-search";
    static char name[64];
    const char **names = rl_funmap_names();
    const char *found = "shell-command-or-other";
    for (size_t i = 0; names && names[i]; ++i)
        if (rl_named_function(names[i]) == function) {
            snprintf(name, sizeof name, "%s", names[i]);
            found = name;
            break;
        }
    free(names);
    return found;
}

/* The state behind the line before this command, and the settings that shape it. */
static void print_editor_report(void)
{
    static const char *variables[] = {"editing-mode", "show-mode-in-prompt", "horizontal-scroll-mode",
        "mark-modified-lines", "completion-ignore-case", "show-all-if-ambiguous", "menu-complete-display-prefix",
        "enable-bracketed-paste", "bind-tty-special-chars", "keyseq-timeout", "colored-stats"};
    static const struct {const char *name, *sequence;} keys[] = {{"tab", "\t"}, {"enter", "\r"}, {"space", " "},
        {"right", "\033[C"}, {"end", "\033[F"}, {"ctrl-f", "\006"}, {"ctrl-e", "\005"}, {"ctrl-r", "\022"},
        {"up", "\033[A"}, {"ctrl-right", "\033[1;5C"}};
    // The report describes the line before its own command; run from a key or a hook, it has none.
    const struct line_snapshot *snapshot = &line_snapshots[line_snapshot_latest];
    if (snapshot->taken && strstr(snapshot->line, "editor report")) snapshot = &line_snapshots[line_snapshot_latest ^ 1u];
    printf("%-14s%s\n%-14s%s\n", "suggestions", suggestions_enabled ? "on" : "off",
           "highlighting", highlighting_enabled ? "on" : "off");
    if (!snapshot->taken) {
        printf("%-14s%s\n", "line", history_deprep_active ? "none recorded" : "none recorded, suggestions and highlighting are off");
    } else {
        report_text("line", snapshot->line, snapshot->end);
        printf("%-14s%zu of %zu\n", "cursor", snapshot->point, snapshot->end);
        printf("%-14s%s\n", "ended", snapshot->interrupted ? "ctrl-c" : "enter");
        report_text("prompt", snapshot->prompt, strlen(snapshot->prompt));
        printf("%-14s%s\n", "prompt-line", snapshot->level == 2 ? "PS2" : "PS1");
        report_text("debug-trap", snapshot->debug_trap, strlen(snapshot->debug_trap));
        printf("%-14s%d columns, %d rows\n", "screen", snapshot->columns, snapshot->rows);
        printf("%-14s%s\n", "keymap", snapshot->keymap);
        printf("%-14s%s\n", "layout", snapshot->layout[0] ? snapshot->layout : "ok");
        if (snapshot->ghost[0]) report_text("suggestion", snapshot->ghost, strlen(snapshot->ghost));
        if (snapshot->ghost_problem[0])
            printf("%-14s%s%s\n", snapshot->ghost[0] ? "" : "suggestion", snapshot->ghost[0] ? "" : "none: ",
                   snapshot->ghost_problem);
#ifdef BINIT_HIGHLIGHT
        if (!snapshot->colored) printf("%-14snone\n", "colors");
        for (size_t start = 0, i = 1; snapshot->colored && start < snapshot->end; ++i) {
            if (i < snapshot->end && snapshot->colors[i] == snapshot->colors[start]) continue;
            uint8_t color = snapshot->colors[start];
            char label[64];
            snprintf(label, sizeof label, "%s", color < HL_COLOR_COUNT ? highlight_styles[color].name : "unknown");
            printf("%-14s%zu-%zu %-11s", start ? "" : "colors", start, i, label);
            report_quoted(snapshot->line + start, i - start);
            start = i;
        }
#endif
    }
    for (size_t i = 0; i < sizeof variables / sizeof *variables; ++i) {
        const char *value = rl_variable_value(variables[i]);
        printf("%-14s%s %s\n", i ? "" : "readline", variables[i], value ? value : "unset");
    }
    Keymap map = rl_get_keymap_by_name(rl_editing_mode == 1 ? "emacs-standard" : "vi-insert");
    for (size_t i = 0; map && i < sizeof keys / sizeof *keys; ++i)
        printf("%-14s%-11s%s\n", i ? "" : "keys", keys[i].name, binding_name(bound_function(map, keys[i].sequence)));
}

EXPORT int binit_complete_builtin(WORD_LIST *arguments)
{
    const char *action = arguments ? arguments->word->word : "status";
    if (strcmp(action, "request") == 0) return binit_worker_request(arguments->next);
    if (strcmp(action, "history") == 0) return history_action(arguments->next);
    if (strcmp(action, "prompt-worker") == 0) return binit_prompt_worker(arguments->next);
    if (strcmp(action, "effects") == 0) return binit_effects(arguments->next);
    if (strcmp(action, "clock") == 0) return arguments->next ? EX_USAGE : timeline_clock();
    if (strcmp(action, "editor") == 0) {
        WORD_LIST *feature = arguments->next;
        WORD_LIST *setting = feature ? feature->next : NULL;
        if (feature && !setting && strcmp(feature->word->word, "report") == 0) {
            print_editor_report();
            return EXECUTION_SUCCESS;
        }
        if (feature && !setting && strcmp(feature->word->word, "status") == 0) {
            // A table of state, as ps and git config print theirs: names and values, nothing about Binit itself.
            const char *menu = enabled ? terminal_support < 0 ? "unavailable" : "on" : "off";
            printf("%-14s%s\n%-14s%s\n%-14s%s\n", "menu", menu, "suggestions", suggestions_enabled ? "on" : "off",
                   "history", history_enabled ? history_live ? "live" : "search" : "off");
#ifdef BINIT_HIGHLIGHT
            printf("%-14s%s\n", "highlighting", highlighting_enabled ? "on" : "off");
#else
            printf("%-14s%s\n", "highlighting", "not built");
#endif
            // Shown once declared, as most shells have no abbreviation table.
            if (abbreviations_enabled) printf("%-14s%s\n", "abbreviations", "on");
            Keymap map = rl_get_keymap_by_name(rl_editing_mode == 1 ? "emacs-standard" : "vi-insert");
            if (map) {
                // One key per row under the value column, so narrow terminals never split a key.
#define KEY_ROW "\n              "
                char keys[256] = "";
                rl_command_func_t *tab = bound_function(map, "\t");
                strcat(keys, tab == native_complete || tab == rl_complete || tab == rl_menu_complete || tab == rl_backward_menu_complete ?
                       "tab complete" : tab == history_tab ? "tab history or complete" : "tab custom");
                if (suggestions_enabled && bound_function(map, "\033[C") == accept_or_forward_char)
                    strcat(keys, KEY_ROW "right accept");
                rl_command_func_t *forward = bound_function(map, "\006");
                if (suggestions_enabled && (forward == accept_or_forward_char || forward == accept_or_self_insert))
                    strcat(keys, KEY_ROW "ctrl-f accept");
                if (history_enabled && bound_function(map, "\022") == binit_history_search)
                    strcat(keys, KEY_ROW "ctrl-r history");
                for (size_t i = 0; i < 2; ++i)
                    if (word_keys[i].owned && word_keys[i].map == map && bound_function(map, "\b") == rl_backward_kill_word) {
                        strcat(keys, KEY_ROW "ctrl-backspace word");
                        break;
                    }
                if (clear_key.owned && clear_key.map == map && bound_function(map, "\014") == rl_clear_screen)
                    strcat(keys, KEY_ROW "ctrl-l clear");
                printf("%-14s%s\n", "keys", keys);
#undef KEY_ROW
            }
            return EXECUTION_SUCCESS;
        }
        if (!feature || !setting || setting->next) return EX_USAGE;
        if (strcmp(feature->word->word, "history") == 0) {
            if (strcmp(setting->word->word, "on") == 0) {
                const char *mode = get_string_value("BINIT_HISTORY_MODE");
                if (mode && strcmp(mode, "search") != 0 && strcmp(mode, "live") != 0) {
                    builtin_error("BINIT_HISTORY_MODE must be search or live");
                    return EXECUTION_FAILURE;
                }
                if (!history_options()) return EXECUTION_FAILURE;
                int result = enable_history(mode && strcmp(mode, "live") == 0);
                if (result == EXECUTION_SUCCESS) history_input_hook_update(history_context_enabled);
                return result;
            }
            if (strcmp(setting->word->word, "live") == 0) {
                if (!history_options()) return EXECUTION_FAILURE;
                int result = enable_history(true);
                if (result == EXECUTION_SUCCESS) history_input_hook_update(history_context_enabled);
                return result;
            }
            if (strcmp(setting->word->word, "off") == 0) {disable_history(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "abbreviations") == 0) {
            if (strcmp(setting->word->word, "on") == 0) return enable_abbreviations();
            // auto turns them on only for a shell that declared the BINIT_ABBREVIATIONS table.
            if (strcmp(setting->word->word, "auto") == 0) {
                SHELL_VAR *table = find_variable("BINIT_ABBREVIATIONS");
                return table && assoc_p(table) ? enable_abbreviations() : EXECUTION_SUCCESS;
            }
            if (strcmp(setting->word->word, "off") == 0) {disable_abbreviations(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "keys") == 0) {
            if (strcmp(setting->word->word, "on") == 0) return enable_keys();
            if (strcmp(setting->word->word, "off") == 0) {disable_keys(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "suggestions") == 0) {
            if (strcmp(setting->word->word, "providers") == 0) {suggestion_update_poll(); return EXECUTION_SUCCESS;}
            if (strcmp(setting->word->word, "on") == 0) {history_owns_suggestions = false; return enable_suggestions();}
            if (strcmp(setting->word->word, "off") == 0) {history_owns_suggestions = false; disable_suggestions(); return EXECUTION_SUCCESS;}
        }
        if (strcmp(feature->word->word, "highlighting") == 0) {
#ifdef BINIT_HIGHLIGHT
            if (strcmp(setting->word->word, "on") == 0) {
                const char *term = get_string_value("TERM");
                if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
                if (!highlight_options()) return EXECUTION_FAILURE;
                highlight_work_reset();
                if (!highlighting_enabled && !suggestions_enabled && !history_enabled) install_editor_display();
                highlighting_enabled = true;
                deprep_install();
                return EXECUTION_SUCCESS;
            }
            if (strcmp(setting->word->word, "off") == 0) {
                highlighting_enabled = false;
                highlighting_extended = false;
                highlight_work_reset();
                binit_highlight_clear();
                if (!suggestions_enabled && !history_enabled) remove_editor_display();
                deprep_release();
                return EXECUTION_SUCCESS;
            }
#else
            // A plugin asks for this at every start, so the line names Binit, not the builtin.
            fputs("binit: highlighting: not built\n", stderr);
            return EXECUTION_FAILURE;
#endif
        }
        return EX_USAGE;
    }
    if (arguments && arguments->next) return EX_USAGE;
    if (strcmp(action, "on") == 0) return enable_menu();
    if (strcmp(action, "wait") == 0) return enable_wait();
    if (strcmp(action, "poll") == 0) return enable_poll();
    if (strcmp(action, "poll-off") == 0) {
        poll_explicit = false;
        if (!suggestion_poll && !highlighting_poll && !notice_poll) remove_poll_hook();
        return EXECUTION_SUCCESS;
    }
    if (strcmp(action, "off") == 0) {disable_menu(); return EXECUTION_SUCCESS;}
    if (strcmp(action, "status") != 0) return EX_USAGE;
    printf("%-14s%s\n", "menu", enabled ? terminal_support < 0 ? "unavailable" : "on" : "off");
    return EXECUTION_SUCCESS;
}

EXPORT int binit_complete_builtin_load(char *name)
{
    (void)name;
    /* Parser structs and Readline callbacks cross the host's internal ABI. */
    if (strcmp(dist_version, DISTVERSION) != 0 || rl_readline_version != RL_READLINE_VERSION) {
        builtin_error("native module requires Bash %s and Readline %d.%d", DISTVERSION, RL_VERSION_MAJOR, RL_VERSION_MINOR);
        return 0;
    }
    Dl_info info;
    if (dladdr(&binit_complete_struct, &info) == 0) return 0;
    /* Readline can retain user-created callback bindings after builtin removal. */
    void *handle = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
    if (!handle) return 0;
    dlclose(handle);
    return 1;
}

EXPORT void binit_complete_builtin_unload(char *name)
{
    (void)name;
    remove_wait_hook();
    disable_keys();
    disable_history();
    clear_history_context();
    disable_suggestions();
    binit_prompt_worker_close();
    remove_poll_hook();
    poll_explicit = false;
#ifdef BINIT_HIGHLIGHT
    highlighting_enabled = false;
    highlighting_extended = false;
    highlight_work_reset();
    binit_highlight_clear();
    remove_editor_display();
#endif
    disable_menu();
}

static char *documentation[] = {
    "Control Binit's completion menu in the current shell.",
    "Bash completion providers supply candidates; enter inserts, esc closes.", NULL
};
EXPORT struct builtin binit_complete_struct = {
    "binit_complete", binit_complete_builtin, BUILTIN_ENABLED,
    documentation, "binit_complete [on|off|wait|status]", NULL
};
