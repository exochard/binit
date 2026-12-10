#include "editor_internal.h"

static struct binit_binding bindings[2];
static FUNMAP *function_entry;
static bool enabled;
static int terminal_support;

bool binit_ed_menu_enabled(void) { return enabled; }
int binit_ed_terminal_support(void) { return terminal_support; }
void binit_ed_set_terminal_support(int support) { terminal_support = support; }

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
    if (binit_ed_active && count > 1 && count <= BINIT_MENU_LIMIT) {
        binit_ed_active->captured = binit_menu_init(&binit_ed_active->menu, (const char *const *)(matches + 1), (size_t)count) == 0;
        binit_ed_active->filenames = rl_filename_completion_desired != 0;
        int start = word_start(binit_ed_active->line, binit_ed_active->point);
        char typed[sizeof binit_ed_active->word];
        snprintf(typed, sizeof typed, "%.*s", binit_ed_active->point - start, binit_ed_active->line + start);
        snprintf(binit_ed_active->word, sizeof binit_ed_active->word, "%s", binit_ed_label(binit_ed_active, typed));
        for (size_t end = strlen(binit_ed_active->word); end && binit_ed_active->word[end - 1] == ' '; --end)
            binit_ed_active->word[end - 1] = 0;
        binit_ed_active->oversized = !binit_ed_active->captured;
    } else if (binit_ed_active && count > BINIT_MENU_LIMIT) {
        binit_ed_active->oversized = true;
    }
}

void binit_ed_completion_cleanup(void *data)
{
    struct binit_context *ctx = data;
    if (ctx->transient_input) {
        rl_getc_function = ctx->input_getc;
        rl_event_hook = ctx->input_event;
    }
    binit_ed_clear_panel(ctx);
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
    binit_ed_active = NULL;
}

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

static void retry_by_substring(struct binit_context *ctx, int key)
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
    binit_ed_restore_typed_line(ctx);
}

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

static bool ends_with(const char *text, size_t text_len, const char *suffix, size_t suffix_len)
{
    return suffix_len > 0 && text_len >= suffix_len && memcmp(text + text_len - suffix_len, suffix, suffix_len) == 0;
}

/* Yield glob expansion to external fuzzy/custom completion triggers.
   Honors BINIT_COMPLETION_TRIGGERS ("func:trigger,trigger2,...") and auto-detects
   _fzf_complete / FZF_COMPLETION_TRIGGER (default "**") for backward compatibility. */
static bool matches_completion_trigger(const char *word)
{
    size_t typed = strlen(word);
    const char *spec = get_string_value("BINIT_COMPLETION_TRIGGERS");
    if (spec && *spec) {
        for (const char *p = spec; *p;) {
            const char *comma = strchr(p, ',');
            const char *end = comma ? comma : p + strlen(p);
            const char *colon = memchr(p, ':', (size_t)(end - p));
            if (colon) {
                size_t fn_len = (size_t)(colon - p);
                const char *trig = colon + 1;
                size_t trig_len = (size_t)(end - trig);
                if (fn_len > 0 && fn_len < 128 && ends_with(word, typed, trig, trig_len)) {
                    char fn[128];
                    memcpy(fn, p, fn_len);
                    fn[fn_len] = '\0';
                    if (find_function(fn)) return true;
                }
            } else if (ends_with(word, typed, p, (size_t)(end - p))) {
                return true;
            }
            p = comma ? comma + 1 : end;
        }
    }
    if (find_function("_fzf_complete")) {
        const char *trigger = get_string_value("FZF_COMPLETION_TRIGGER");
        if (!trigger) trigger = "**";
        if (ends_with(word, typed, trigger, strlen(trigger))) return true;
    }
    return false;
}

static bool glob_menu(struct binit_context *ctx)
{
    if (disallow_filename_globbing) return false;
    int start = word_start(ctx->line, ctx->point), end = word_end(ctx->line, ctx->point);
    if (end == start || end - start > 4095) return false;
    char word[4096];
    memcpy(word, ctx->line + start, (size_t)(end - start));
    word[end - start] = '\0';
    if (strpbrk(word, "'\"$`") || !unquoted_glob_pattern_p(word)) return false;
    if (matches_completion_trigger(word)) return false;
    char **matches = NULL;
    size_t count = 0;
    for (int attempt = 0; attempt < 2 && !count; ++attempt) {
        char pattern[4097];
        snprintf(pattern, sizeof pattern, "%s%s", word, attempt ? "*" : "");
        char *expanded = pattern[0] == '~' ? tilde_expand(pattern) : NULL;
        if (matches) strvec_dispose(matches);
        matches = shell_glob_filename(expanded ? expanded : pattern, 0);
        free(expanded);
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
    int selected = enabled ? binit_ed_picker(ctx) : 0;
    rl_point = ctx->point;
    if (ctx->insert_all) {
        insert_files(start, end, matches, count);
    } else if (selected > 0) {
        insert_files(start, end, matches + selected - 1, 1);
    }
    return true;
}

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

static size_t option_pages(const struct binit_context *ctx, int start, char pages[3][96])
{
    struct binit_command_context words;
    if (!binit_analyze_command(ctx->line, strlen(ctx->line), (size_t)start,
                               binit_ed_alias_lookup, binit_ed_extra_precommands(), &words) ||
        !words.command[0]) return 0;
    size_t pages_found = 0;
    for (size_t i = 0; i < 2 && i < words.arg_count; ++i) {
        const char *first = words.first_args[i];
        bool plain = *first != '\0';
        for (const char *p = first; *p; ++p) plain &= (*p >= 'a' && *p <= 'z') || *p == '-';
        size_t head = strlen(words.command), tail = strlen(first);
        if (plain && head + tail + 2u <= sizeof pages[0]) {
            memcpy(pages[pages_found], words.command, head);
            pages[pages_found][head] = '-';
            memcpy(pages[pages_found] + head + 1u, first, tail + 1u);
            ++pages_found;
        }
    }
    snprintf(pages[pages_found++], sizeof pages[0], "%s", words.command);
    return pages_found;
}

static char *worker_reply(const char *const *fields, size_t count, size_t required)
{
    const char *manager = get_string_value("__binit_manager");
    if (!manager || manager[0] != '/') return NULL;
    char frame[2u + 16384u];
    size_t size = 2;
    for (size_t i = 0; i < count; ++i) {
        size_t length = strlen(fields[i]) + 1u;
        if (length > sizeof frame - size) {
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

static const char *command_options(const struct binit_context *ctx, int start)
{
    char pages[3][96];
    size_t count = option_pages(ctx, start, pages);
    if (!count) return NULL;
    const char *help_fb = get_string_value("BINIT_HELP_FALLBACK");
    bool use_help = help_fb && strcmp(help_fb, "1") == 0;
    char key[sizeof option_cache[0].key];
    snprintf(key, sizeof key, "%c|%.90s|%.90s|%.90s", use_help ? 'H' : 'O',
             pages[0], count > 1 ? pages[1] : "", count > 2 ? pages[2] : "");
    for (size_t i = 0; i < OPTION_CACHE; ++i)
        if (option_cache[i].list && !strcmp(option_cache[i].key, key)) return option_cache[i].list;
    const char *path = get_string_value("PATH"), *home = get_string_value("HOME");
    const char *fields[] = {use_help ? "H" : "O", path ? path : "", home ? home : "", pages[0], pages[1], pages[2]};
    char *reply = worker_reply(fields, 3u + count, 3u + count);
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

static const char *option_description(const char *list, const char *option, char *text, size_t size)
{
    return listed_text(list, option, strcspn(option, "=[ "), text, size);
}

static char *process_command(const char *pid)
{
    char path[64], text[256];
    snprintf(path, sizeof path, "/proc/%s/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t length = fd < 0 ? -1 : read(fd, text, sizeof text - 1u);
    if (fd >= 0) close(fd);
    if (length <= 0) {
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

static bool takes_processes(const char *command)
{
    static const char *const names[] = {
        "gdb", "htop", "ionice", "kill", "lldb", "lsof", "ltrace", "perf", "pgrep",
        "pmap", "prlimit", "ps", "pstree", "pwdx", "renice", "reptyr", "strace",
        "taskset", "top", "wait", "watch"
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (!strcmp(command, names[i])) return true;
    const char *extra = get_string_value("BINIT_PROCESS_COMMANDS");
    if (extra && *extra) {
        size_t cmd_len = strlen(command);
        for (const char *p = extra; *p;) {
            while (*p == ' ' || *p == '\t' || *p == ',') ++p;
            if (!*p) break;
            const char *end = p;
            while (*end && *end != ' ' && *end != '\t' && *end != ',') ++end;
            if ((size_t)(end - p) == cmd_len && memcmp(p, command, cmd_len) == 0) return true;
            p = end;
        }
    }
    return false;
}

static bool is_numeric_pid(const char *value)
{
    size_t len = strlen(value);
    return len > 0 && len <= 10 && strspn(value, "0123456789") == len;
}

static void describe_processes(struct binit_context *ctx)
{
    size_t pid_count = 0;
    for (size_t i = 0; i < ctx->menu.total; ++i)
        if (is_numeric_pid(ctx->menu.values[i])) ++pid_count;
    if (!pid_count) return;
    const char **descriptions = calloc(ctx->menu.total, sizeof *descriptions);
    if (!descriptions) return;
    size_t found = 0;
    for (size_t i = 0; i < ctx->menu.total; ++i) {
        if (is_numeric_pid(ctx->menu.values[i])) {
            descriptions[i] = process_command(ctx->menu.values[i]);
            if (descriptions[i]) ++found;
        }
    }
    if (!found) {
        free(descriptions);
        return;
    }
    ctx->descriptions = descriptions;
    ctx->description_count = ctx->menu.total;
    ctx->menu.notes = descriptions;
}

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

static void describe_summaries(struct binit_context *ctx, const char *command)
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
    size_t count = 3, room = 16384u - 2u - (path ? strlen(path) : 0) - 1u - (home ? strlen(home) : 0) - 1u;
    if (!fields || !names || room > 16384u) total = 0;
    for (size_t i = 0; i < total; ++i) {
        const char *value = ctx->menu.values[i];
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

static void describe_candidates(struct binit_context *ctx)
{
    int start = word_start(ctx->line, ctx->point);
    struct binit_command_context words;
    if (!ctx->menu.total || !binit_analyze_command(ctx->line, strlen(ctx->line), (size_t)start,
                                                   binit_ed_alias_lookup, binit_ed_extra_precommands(), &words)) return;
    if (ctx->line[start] != '-') {
        if (takes_processes(words.command)) describe_processes(ctx);
        else if (words.command_position) describe_summaries(ctx, NULL);
        else if (words.command[0] && !words.arg_count && !ctx->filenames) describe_summaries(ctx, words.command);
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

static bool options_menu(struct binit_context *ctx)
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
    int selected = enabled ? binit_ed_picker(ctx) : 0;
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

int binit_ed_native_complete(int count, int key)
{
restart:;
    const char *term = get_string_value("TERM");
    if (!enabled || binit_ed_active || rl_executing_macro || terminal_support < 0 || !term || strcmp(term, "dumb") == 0 ||
        !rl_instream || !rl_outstream || !isatty(fileno(rl_instream)) || !isatty(fileno(rl_outstream))) {
        return rl_complete(count, key);
    }
    struct binit_context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return rl_complete(count, key);
    ctx->line = strdup(rl_line_buffer ? rl_line_buffer : "");
    if (!ctx->line) {free(ctx); return rl_complete(count, key);}
    ctx->point = rl_point;
    ctx->mark = rl_mark;
    ctx->display = rl_completion_display_matches_hook;
    ctx->last = rl_last_func;
    ctx->event = rl_event_hook;
    ctx->query_items = rl_completion_query_items;
    ctx->show_all = binit_ed_rl_option("show-all-if-ambiguous");
    ctx->prefix_first = binit_ed_rl_option("menu-complete-display-prefix");
    binit_ed_active = ctx;
    begin_unwind_frame("binit-completion");
    add_unwind_protect(binit_ed_completion_cleanup, ctx);
    if (glob_menu(ctx)) {
        bool resume = ctx->bare_escape && !ctx->resized;
        bool drill = ctx->drill_down && !ctx->resized;
        binit_ed_replay_input(ctx, NULL, 0);
        run_unwind_frame("binit-completion");
        if (drill) {
            if (rl_point > 0 && rl_line_buffer[rl_point - 1] == ' ') {
                rl_delete_text(rl_point - 1, rl_point);
                --rl_point;
            }
            if (rl_point == 0 || rl_line_buffer[rl_point - 1] != '/') rl_insert_text("/");
            rl_redisplay();
            count = 1;
            key = '\t';
            goto restart;
        }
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
            binit_ed_replay_input(ctx, NULL, 0);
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
        binit_ed_restore_typed_line(ctx);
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
        int selected = enabled ? binit_ed_picker(ctx) : 0;
        rl_point = ctx->point;
        rl_mark = ctx->mark;
        if (selected <= 0) binit_ed_restore_typed_line(ctx);
        if (selected < 0) {
            binit_ed_replay_input(ctx, NULL, 0);
            run_unwind_frame("binit-completion");
            return rl_complete(count, key);
        }
        if (selected != 0) {
            rl_begin_undo_group();
            ctx->undo = true;
            rl_last_func = rl_menu_complete;
            rl_menu_complete(selected, key);
            if (ctx->drill_down) {
                if (rl_point > 0 && rl_line_buffer[rl_point - 1] == ' ') {
                    rl_delete_text(rl_point - 1, rl_point);
                    --rl_point;
                }
                if (rl_point == 0 || rl_line_buffer[rl_point - 1] != '/') rl_insert_text("/");
            }
            rl_end_undo_group();
            ctx->undo = false;
        }
    } else if (!retried && strcmp(ctx->line, rl_line_buffer) == 0) rl_do_undo();
    bool resume = ctx->bare_escape && !ctx->resized;
    bool drill = ctx->drill_down && !ctx->resized;
    binit_ed_replay_input(ctx, NULL, 0);
    run_unwind_frame("binit-completion");
    if (drill) {
        rl_redisplay();
        count = 1;
        key = '\t';
        goto restart;
    }
    if (resume) {
        rl_redisplay();
        if (resume_after_escape()) {count = 1; key = '\t'; goto restart;}
    }
    return 0;
}

void binit_ed_disable_menu(void)
{
    enabled = false;
    binit_ed_remove_wait_hook();
    for (size_t i = 0; i < 2; ++i) {
        struct binit_binding *binding = &bindings[i];
        struct binit_binding *htab = binit_ed_history_tab_binding(i);
        if (binding->owned && binding->map['\t'].type == ISFUNC && binding->map['\t'].function == binit_ed_native_complete) {
            rl_bind_key_in_map('\t', binding->previous, binding->map);
        } else if (binding->owned && htab->owned && htab->map == binding->map &&
                   htab->previous == binit_ed_native_complete) {
            htab->previous = binding->previous;
        }
        binding->owned = false;
    }
    if (function_entry) function_entry->function = rl_complete;
}

int binit_ed_enable_menu(void)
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
        struct binit_binding *htab = binit_ed_history_tab_binding(i);
        bool wrapped = previous == binit_ed_history_tab && htab->owned && htab->map == map;
        if (wrapped) previous = htab->previous;
        if (previous != rl_complete && previous != rl_menu_complete && previous != rl_backward_menu_complete &&
            previous != binit_ed_native_complete) continue;
        if (previous != binit_ed_native_complete) bindings[i] = (struct binit_binding){map, previous, true};
        if (wrapped) htab->previous = binit_ed_native_complete;
        else rl_bind_key_in_map('\t', binit_ed_native_complete, map);
        available = true;
    }
    if (!available) return EXECUTION_FAILURE;
    if (!function_entry) {
        for (size_t i = 0; funmap && funmap[i]; ++i) {
            if (strcmp(funmap[i]->name, "binit-complete") == 0) {function_entry = funmap[i]; break;}
        }
        if (!function_entry) {
            char *name = strdup("binit-complete");
            if (!name) {binit_ed_disable_menu(); return EXECUTION_FAILURE;}
            rl_add_funmap_entry(name, binit_ed_native_complete);
            for (size_t i = 0; funmap && funmap[i]; ++i) {
                if (funmap[i]->name == name) {function_entry = funmap[i]; break;}
            }
        }
    }
    if (function_entry) function_entry->function = binit_ed_native_complete;
    terminal_support = 0;
    enabled = true;
    return EXECUTION_SUCCESS;
}
