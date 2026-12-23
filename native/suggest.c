#include "editor_internal.h"

static bool suggestions_enabled;
static enum binit_suggestion_strategy suggestion_strategies[5] = {SUGGEST_HISTORY};
static size_t suggestion_strategy_count = 1;
static enum binit_suggestion_unit suggestion_accept;
static int suggestion_limit = 4096;
static const char *suggestion_style = "\033[2;3m";
static char suggestion_style_buf[32];
static char suggestion_ignore[1025], suggestion_completion_ignore[1025];
static char suggestion_preview_line[4097], suggestion_preview_value[1025];
static char suggestion_preview_directory[4097];
static bool suggestion_preview_enabled;
static bool suggestion_poll;

static struct {
    char line[4097], directory[4097], value[1025];
    char quote;
    bool enabled, pending;
} path_suggestion;

static struct {
    char prefix[4097];
    size_t length;
    int newest;
    int history_length;
    HIST_ENTRY **entries;
    uint64_t last_line;
} prefix_scan = {.newest = -2};

static struct {
    char **lines;
    size_t count, capacity;
    off_t offset;
    dev_t device;
    ino_t inode;
    bool started, due, missing;
    char path[4096];
    char unmatched[4097];
    size_t unmatched_count;
} shared_history = {.due = true};

enum { SHARED_HISTORY_LIMIT = 100000, SHARED_READ_LIMIT = 1 << 20 };

bool binit_ed_suggestions_enabled(void) { return suggestions_enabled; }
bool binit_ed_suggestion_poll(void) { return suggestion_poll; }
const char *binit_ed_suggestion_style(void) { return suggestion_style; }

bool binit_ed_line_measurable(const char *text, size_t size)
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

bool binit_ed_suggestion_eligible(void)
{
    if (!suggestions_enabled || binit_ed_active || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1 ||
        rl_point != rl_end || rl_end <= 0 || rl_end > suggestion_limit || !rl_line_buffer) return false;
    return binit_ed_line_measurable(rl_line_buffer, (size_t)rl_end);
}

static uint64_t history_line_hash(HIST_ENTRY **entries)
{
    uint64_t hash = 1469598103934665603u;
    const char *line = history_length > 0 && entries[history_length - 1]->line ? entries[history_length - 1]->line : "";
    for (const unsigned char *p = (const unsigned char *)line; *p; ++p) hash = (hash ^ *p) * 1099511628211u;
    return hash;
}

void binit_ed_history_scan_forget(void)
{
    if (where_history() != history_length) prefix_scan.newest = -2;
}

void binit_ed_shared_history_mark_due(void)
{
    shared_history.due = true;
}

static void shared_history_refresh(void);

size_t binit_ed_shared_history_lines(const char *const **lines)
{
    shared_history_refresh();
    if (lines) *lines = (const char *const *)shared_history.lines;
    return shared_history.count;
}

static int history_scan_start(HIST_ENTRY **entries, uint64_t last_line)
{
    size_t length = (size_t)rl_end;
    if (prefix_scan.newest != -2 && where_history() == history_length && prefix_scan.history_length == history_length &&
        prefix_scan.entries == entries && prefix_scan.last_line == last_line &&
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
            const struct binit_history_context_entry *entry = binit_ed_history_context_at(entries[i], i);
            if (!entry || !cwd || strcmp(entry->directory, cwd) != 0) continue;
        }
        const char *suffix = line + rl_end;
        size_t size = strnlen(suffix, 1025);
        if (size > 1024 || binit_cells(suffix, size) < 0) continue;
        if (suggestion_ignore[0] && fnmatch(suggestion_ignore, line, 0) == 0) continue;
        if (!previous) return suffix;
        if (!fallback) fallback = suffix;
        if (last && i > 0 && i < history_length - 1 && entries[i - 1]->line &&
            strcmp(entries[i - 1]->line, last) == 0) return suffix;
    }
    return fallback;
}

static void shared_history_forget(void)
{
    for (size_t i = 0; i < shared_history.count; ++i) free(shared_history.lines[i]);
    shared_history.count = 0;
    shared_history.unmatched[0] = '\0';
}

static void shared_history_add(const char *line, size_t length)
{
    if (!length || length > 4096 || (line[0] == '#' && length > 1 && strspn(line + 1, "0123456789") == length - 1)) return;
    if (shared_history.count == SHARED_HISTORY_LIMIT) {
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
        shared_history.offset = from + (off_t)consumed;
    }
    free(text);
}

static const char *shared_prefix(void)
{
    shared_history_refresh();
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

static const char *history_prefix(bool previous, bool directory)
{
    if (previous || directory) return memory_prefix(previous, directory, 0);
    int unsaved = history_lines_this_session > 0 ? history_lines_this_session : 0;
    int lowest = unsaved < history_length ? history_length - unsaved : 0;
    const char *suffix = lowest < history_length ? memory_prefix(false, false, lowest) : NULL;
    if (!suffix) suffix = shared_prefix();
    return suffix ? suffix : memory_prefix(false, false, 0);
}

const char *binit_ed_history_suggestion(void)
{
    if (!binit_ed_suggestion_eligible()) {
        if (suggestions_enabled && !shared_history.started && !rl_end && interactive_shell && !executing_builtin &&
            !running_trap && !parse_and_execute_level && get_current_prompt_level() == 1) {
            shared_history_refresh();
            shared_history.due = true;
        }
        return NULL;
    }
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum binit_suggestion_strategy strategy = suggestion_strategies[i];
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

const char *binit_ed_suggestion_problem(void)
{
    if (!suggestions_enabled) return "suggestions-off";
    if (get_current_prompt_level() != 1) return "continuation-line";
    if (rl_end <= 0) return "empty-line";
    if (rl_point != rl_end) return "cursor-not-at-end";
    if (rl_end > suggestion_limit) return "line-over-BINIT_SUGGESTION_LIMIT";
    if (!binit_ed_line_measurable(rl_line_buffer, (size_t)rl_end)) return "line-has-control-characters";
    return "no-match";
}

static int accept_unit_or(enum binit_suggestion_unit unit, rl_command_func_t *fallback, int count, int key)
{
    const char *suffix = binit_ed_suggestion_visible() ? binit_ed_history_suggestion() : NULL;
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

int binit_ed_accept_word_or_forward_word(int count, int key) { return accept_unit_or(SUGGEST_WORD, rl_forward_word, count, key); }
int binit_ed_accept_or_forward_char(int count, int key) { return accept_or(rl_forward_char, count, key); }
int binit_ed_accept_or_end_of_line(int count, int key) { return accept_or(rl_end_of_line, count, key); }
int binit_ed_accept_or_self_insert(int count, int key) { return accept_or(rl_insert, count, key); }

#define EMACS_KEYMAP 1u
#define VI_KEYMAP 2u
static const struct {
    const char *sequence;
    rl_command_func_t *original, *wrapper;
    unsigned int keymaps;
} accept_keys[] = {
    {"\006", rl_forward_char, binit_ed_accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[C", rl_forward_char, binit_ed_accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033OC", rl_forward_char, binit_ed_accept_or_forward_char, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[F", rl_end_of_line, binit_ed_accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033OF", rl_end_of_line, binit_ed_accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[4~", rl_end_of_line, binit_ed_accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[8~", rl_end_of_line, binit_ed_accept_or_end_of_line, EMACS_KEYMAP | VI_KEYMAP},
    {"\005", rl_end_of_line, binit_ed_accept_or_end_of_line, EMACS_KEYMAP},
    {"\006", rl_insert, binit_ed_accept_or_self_insert, VI_KEYMAP},
    {"\033f", rl_forward_word, binit_ed_accept_word_or_forward_word, EMACS_KEYMAP},
    {"\033[1;5C", rl_forward_word, binit_ed_accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;5C", NULL, binit_ed_accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;3C", rl_forward_word, binit_ed_accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
    {"\033[1;3C", NULL, binit_ed_accept_word_or_forward_word, EMACS_KEYMAP | VI_KEYMAP},
};
static const char *const accept_keymaps[] = {"emacs-standard", "vi-insert"};
static bool accept_owned[2][sizeof accept_keys / sizeof *accept_keys];

void binit_ed_path_suggestion_reset(void)
{
    binit_path_worker_close(BINIT_PATH_SUGGESTION);
    path_suggestion.pending = false;
    path_suggestion.line[0] = path_suggestion.directory[0] = path_suggestion.value[0] = '\0';
    binit_ed_set_fast_poll_suggestion(false);
}

void binit_ed_suggestion_line_end(void)
{
    suggestion_preview_line[0] = suggestion_preview_value[0] = '\0';
}

void binit_ed_disable_suggestions(void)
{
    suggestions_enabled = false;
    binit_ed_set_suggestion_visible(false);
    bool was_poll = suggestion_poll;
    suggestion_poll = false;
    if (was_poll) binit_ed_maybe_remove_poll_hook();
    suggestion_preview_enabled = false;
    suggestion_preview_line[0] = suggestion_preview_value[0] = '\0';
    binit_ed_path_suggestion_reset();
    path_suggestion.enabled = false;
    if (!binit_ed_highlighting_enabled() && !binit_ed_history_enabled()) binit_ed_remove_editor_display();
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(accept_keymaps[i]);
        for (size_t j = 0; j < sizeof accept_keys / sizeof *accept_keys; ++j) {
            if (!accept_owned[i][j]) continue;
            accept_owned[i][j] = false;
            if (map && binit_ed_bound_function(map, accept_keys[j].sequence) == accept_keys[j].wrapper)
                rl_bind_keyseq_in_map(accept_keys[j].sequence, accept_keys[j].original, map);
        }
    }
    binit_ed_deprep_release();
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
    enum binit_suggestion_strategy order[5];
    size_t count = 0;
    bool preview = false, path = false;
    for (const char *p = strategies; *p;) {
        size_t length = strcspn(p, ",");
        enum binit_suggestion_strategy item;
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
    enum binit_suggestion_unit accept;
    if (!strcmp(unit, "full")) accept = SUGGEST_FULL;
    else if (!strcmp(unit, "word")) accept = SUGGEST_WORD;
    else if (!strcmp(unit, "character")) accept = SUGGEST_CHARACTER;
    else return false;
    const char *escape = NULL;
    if (!strcmp(style, "dim-italic")) escape = "\033[2;3m";
    else if (!strcmp(style, "dim")) escape = "\033[2m";
    else if (!strcmp(style, "italic")) escape = "\033[3m";
    else if (!strcmp(style, "plain")) escape = "\033[22m";
    else if (!strcmp(style, "bold")) escape = "\033[1m";
    else if (!strcmp(style, "underline")) escape = "\033[4m";
    else {
        size_t slen = strlen(style);
        bool ok = slen > 0 && slen < 24u && style[0] != ';' && style[slen - 1] != ';';
        for (size_t i = 0; ok && i < slen; ++i)
            if ((style[i] < '0' || style[i] > '9') && (style[i] != ';' || style[i - 1] == ';')) ok = false;
        if (!ok) return false;
        snprintf(suggestion_style_buf, sizeof suggestion_style_buf, "\033[%sm", style);
        escape = suggestion_style_buf;
    }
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

void binit_ed_suggestion_update_poll(void)
{
    bool needed = suggestions_enabled &&
        ((suggestion_preview_enabled && binit_worker_has_provider()) || path_suggestion.enabled);
    bool was_poll = suggestion_poll;
    suggestion_poll = needed;
    if (needed) binit_ed_install_poll_hook();
    else if (was_poll) binit_ed_maybe_remove_poll_hook();
}

int binit_ed_enable_suggestions(void)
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
            if (!(accept_keys[j].keymaps & (1u << i)) || type != ISFUNC || current != accept_keys[j].original) continue;
            rl_bind_keyseq_in_map(accept_keys[j].sequence, accept_keys[j].wrapper, map);
            accept_owned[i][j] = true;
        }
    }
    if (!binit_ed_highlighting_enabled() && !binit_ed_history_enabled()) binit_ed_install_editor_display();
    suggestions_enabled = true;
    binit_ed_suggestion_update_poll();
    binit_ed_deprep_install();
    return EXECUTION_SUCCESS;
}

void binit_ed_refresh_completion_suggestion(void)
{
    if (!suggestion_preview_enabled || !binit_ed_suggestion_eligible() ||
        RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH | RL_STATE_COMPLETING) ||
        rl_get_keymap() == vi_movement_keymap ||
        (suggestion_completion_ignore[0] && fnmatch(suggestion_completion_ignore, rl_line_buffer, 0) == 0)) return;
    const char *cwd = get_string_value("PWD");
    if (!cwd || strnlen(cwd, sizeof suggestion_preview_directory) >= sizeof suggestion_preview_directory ||
        (strcmp(suggestion_preview_directory, cwd) == 0 && strcmp(suggestion_preview_line, rl_line_buffer) == 0)) return;
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum binit_suggestion_strategy strategy = suggestion_strategies[i];
        if (strategy == SUGGEST_COMPLETION) break;
        if (strategy == SUGGEST_PATH) continue;
        if (history_prefix(strategy == SUGGEST_PREVIOUS, strategy == SUGGEST_DIRECTORY)) return;
    }
    memcpy(suggestion_preview_line, rl_line_buffer, (size_t)rl_end + 1);
    memcpy(suggestion_preview_directory, cwd, strlen(cwd) + 1);
    suggestion_preview_value[0] = '\0';
    if (binit_worker_preview(suggestion_preview_value) && rl_redisplay_function == binit_ed_redisplay)
        binit_ed_redisplay();
}

static bool is_directory_command(const char *command)
{
    static const char *const defaults[] = {"cd", "pushd", "rmdir", "z", "j"};
    for (size_t i = 0; i < sizeof defaults / sizeof *defaults; ++i)
        if (strcmp(command, defaults[i]) == 0) return true;
    const char *extra = get_string_value("BINIT_DIR_COMMANDS");
    if (extra && *extra) {
        size_t len = strlen(command);
        for (const char *p = extra; *p;) {
            while (*p == ' ' || *p == '\t' || *p == ',') ++p;
            if (!*p) break;
            const char *end = p;
            while (*end && *end != ' ' && *end != '\t' && *end != ',') ++end;
            if ((size_t)(end - p) == len && memcmp(p, command, len) == 0) return true;
            p = end;
        }
    }
    return false;
}

static bool suggestion_word(const char *line, size_t end, size_t *start, char *kind, char *quote)
{
    struct binit_command_context cmd;
    if (!binit_analyze_command(line, end, end, binit_ed_alias_lookup, binit_ed_extra_precommands(), &cmd) ||
        cmd.in_arithmetic || cmd.word_start >= end)
        return false;
    size_t i = cmd.word_start;
    *quote = 0;
    if (cmd.in_quote) {
        if (cmd.command_position || (line[i] != '"' && line[i] != '\'')) return false;
        *quote = line[i];
        ++i;
        /* A quoted tilde is a file name, which the helper would read as the home directory. */
        if (i >= end || line[i] == '~') return false;
        for (size_t j = i; j < end; ++j) {
            if ((unsigned char)line[j] < ' ' || line[j] == *quote) return false;
            if (strchr(*quote == '"' ? "$`\\" : "\\", line[j])) return false;
        }
        *start = i;
        *kind = is_directory_command(cmd.command) ? 'd' : 'f';
        return true;
    }
    if (line[i] == '-') {
        const char *eq = memchr(line + i, '=', end - i);
        if (!eq || (size_t)(eq - line) + 1u >= end) return false;
        i = (size_t)(eq - line) + 1u;
    }
    if (line[i] == '~' && (i + 1 == end || line[i + 1] != '/')) return false;
    if (cmd.command_position && binit_assignment_name(line + i, end - i)) return false;
    for (size_t j = i; j < end; ++j)
        if (strchr("'\"$`*?[{!=", line[j]) || (unsigned char)line[j] < ' ') return false;
    *start = i;
    *kind = cmd.command_position ? 'x' : (is_directory_command(cmd.command) ? 'd' : 'f');
    return true;
}

/* The helper escapes names for an unquoted word. Inside quotes a backslash would become part of
   the name, so the plain name is shown, unless the quotes give one of its characters a meaning. */
static bool unescape_for_quote(char *text, size_t *length, char quote)
{
    size_t used = 0;
    for (size_t i = 0; i < *length; ++i) {
        if (text[i] == '\\' && i + 1u < *length) ++i;
        if (strchr(quote == '"' ? "\"$`\\!" : "'", text[i])) return false;
        text[used++] = text[i];
    }
    *length = used;
    return true;
}

static void take_path_suggestion(void)
{
    if (!path_suggestion.pending) return;
    char reply[1025];
    size_t length = 0;
    int status = binit_path_worker_take(BINIT_PATH_SUGGESTION, reply, sizeof reply - 2u, &length);
    if (!status) return;
    path_suggestion.pending = false;
    binit_ed_set_fast_poll_suggestion(false);
    const char *cwd = get_string_value("PWD");
    if (status < 0 || !length || !cwd || strcmp(path_suggestion.directory, cwd) != 0 ||
        strcmp(path_suggestion.line, rl_line_buffer) != 0) return;
    if (path_suggestion.quote && !unescape_for_quote(reply, &length, path_suggestion.quote)) return;
    if (path_suggestion.quote && reply[length - 1] != '/' && length + 1u < sizeof reply) {
        reply[length++] = path_suggestion.quote;
    }
    reply[length] = '\0';
    if (strlen(reply) != length || binit_cells(reply, length) < 0) return;
    memcpy(path_suggestion.value, reply, length + 1u);
    if (rl_redisplay_function == binit_ed_redisplay) binit_ed_redisplay();
}

static void dispatch_path_suggestion(void)
{
    if (!path_suggestion.enabled || path_suggestion.pending || !binit_ed_suggestion_eligible() ||
        RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH | RL_STATE_COMPLETING) ||
        rl_get_keymap() == vi_movement_keymap) return;
    const char *cwd = get_string_value("PWD"), *manager = get_string_value("__binit_manager");
    if (!cwd || !manager || manager[0] != '/' || strnlen(cwd, sizeof path_suggestion.directory) >= sizeof path_suggestion.directory ||
        (strcmp(path_suggestion.directory, cwd) == 0 && strcmp(path_suggestion.line, rl_line_buffer) == 0)) return;
    memcpy(path_suggestion.line, rl_line_buffer, (size_t)rl_end + 1);
    memcpy(path_suggestion.directory, cwd, strlen(cwd) + 1);
    path_suggestion.value[0] = '\0';
    path_suggestion.quote = 0;
    for (size_t i = 0; i < suggestion_strategy_count; ++i) {
        enum binit_suggestion_strategy strategy = suggestion_strategies[i];
        if (strategy == SUGGEST_PATH) break;
        if (strategy != SUGGEST_COMPLETION && history_prefix(strategy == SUGGEST_PREVIOUS, strategy == SUGGEST_DIRECTORY))
            return;
    }
    size_t start;
    char kind, quote;
    if (!suggestion_word(rl_line_buffer, (size_t)rl_end, &start, &kind, &quote)) return;
    path_suggestion.quote = quote;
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
    frame[size++] = kind;
    memcpy(frame + size, rl_line_buffer + start, length);
    size += length;
    frame[size++] = '\0';
    frame[0] = (char)((size - 2u) & 255u);
    frame[1] = (char)((size - 2u) >> 8u);
    if (binit_path_worker_start(BINIT_PATH_SUGGESTION, manager, frame, size) < 0) return;
    path_suggestion.pending = true;
    binit_ed_set_fast_poll_suggestion(true);
}

void binit_ed_refresh_path_suggestion(void)
{
    take_path_suggestion();
    dispatch_path_suggestion();
}

/* Sends the lookup as soon as the edit is drawn; the idle hook delivers the reply. */
void binit_ed_dispatch_path_suggestion(void)
{
    if (!path_suggestion.enabled || path_suggestion.pending || binit_ed_active || binit_ed_input_waiting()) return;
    dispatch_path_suggestion();
}
